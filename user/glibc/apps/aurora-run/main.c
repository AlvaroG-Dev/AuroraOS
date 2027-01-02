// aurora-run — el lanzador de AuroraOS.
//
// Todo lo que se abre como programa (Dock, Aplicaciones, Archivos, la terminal
// con ./programa.exe a traves del kernel) pasa por aqui. aurora-run mira QUE es
// el fichero y elige con que ejecutarlo:
//
//   aurora   app nativa de Aurora (ELF con la nota .note.aurora, o registrada
//            en /usr/share/aurora/apps): se ejecuta tal cual.
//   linux    cualquier otro ELF o script #!: tal cual, con el entorno del
//            escritorio (Wayland/X, tema GTK) que esperan las apps Linux.
//   windows  PE (MZ...PE), .msi, .lnk, .bat/.cmd: aurora-wine (Wine 11).
//   vm       mini-VM para lo que Wine no puede (todavia no existe: se avisa).
//
// Reglas propias (primera coincidencia gana), en /etc/aurora/run.conf y luego
// ~/.config/aurora/run.conf:   <patron-glob> <aurora|linux|windows|vm>
// El patron se compara con la ruta completa y con el nombre del fichero.
//
// Uso: aurora-run [--que] [--terminal] [--con TIPO] PROGRAMA|FICHERO.desktop [args...]
//   --que       solo dice que es y con que se abriria (no ejecuta)
//   --terminal  dentro del Terminal de Aurora (terminal -e ...)
//   --con TIPO  fuerza el tipo (aurora, linux, windows, vm)
//   --binfmt    lo usa el kernel al ejecutar un .exe (execve de un PE)
#define _GNU_SOURCE /* FNM_CASEFOLD */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <stdint.h>
#include <pwd.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/wait.h>
#include <time.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define ASYS_THEME_GET (0x1000 + 0x70)
#define WINE_LAUNCHER "/usr/bin/aurora-wine"
#define VM_LAUNCHER "/usr/libexec/aurora/aurora-vm"
#define TERMINAL "/usr/bin/terminal"
#define MAX_ARGS 256

enum kind { K_NONE, K_AURORA, K_LINUX, K_WINDOWS, K_VM };
static const char *const kind_name[] = {"desconocido", "aurora", "linux", "windows", "vm"};
static const char *const kind_desc[] = {
    "no se reconoce el formato",
    "app de Aurora: se ejecuta tal cual",
    "aplicación: se ejecuta tal cual con el entorno del escritorio",
    "app Windows: se abre con Wine (aurora-wine)",
    "mini-VM: para apps que Wine no puede abrir",
};

static int g_verbose;

static enum kind kind_from_name(const char *s) {
  for (int k = K_AURORA; k <= K_VM; k++)
    if (!strcasecmp(s, kind_name[k]))
      return (enum kind)k;
  if (!strcasecmp(s, "wine"))
    return K_WINDOWS;
  return K_NONE;
}

static const char *base_name(const char *p) {
  const char *b = strrchr(p, '/');
  return b ? b + 1 : p;
}

static int has_ext(const char *p, const char *ext) {
  size_t n = strlen(p), e = strlen(ext);
  return n > e && !strcasecmp(p + n - e, ext);
}

static int is_file(const char *p) {
  struct stat st;
  return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

// Como execvp: nombre sin '/' se busca en PATH.
static int resolve(const char *name, char *out, size_t n) {
  if (strchr(name, '/')) {
    snprintf(out, n, "%s", name);
    return is_file(out);
  }
  const char *path = getenv("PATH");
  if (!path || !*path)
    path = "/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin:/usr/games";
  char buf[1024];
  snprintf(buf, sizeof(buf), "%s", path);
  for (char *save = NULL, *d = strtok_r(buf, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
    snprintf(out, n, "%s/%s", *d ? d : ".", name);
    if (is_file(out))
      return 1;
  }
  return 0;
}

// ---- Reconocer el formato ----

// ELF con la seccion .note.aurora (la ponen las apps nativas: user/glibc).
static int elf_has_aurora_note(int fd) {
  unsigned char eh[64];
  if (pread(fd, eh, sizeof(eh), 0) != (ssize_t)sizeof(eh) || eh[4] != 2 /* ELFCLASS64 */)
    return 0;
  uint64_t shoff;
  uint16_t shentsize, shnum, shstrndx;
  memcpy(&shoff, eh + 0x28, 8);
  memcpy(&shentsize, eh + 0x3A, 2);
  memcpy(&shnum, eh + 0x3C, 2);
  memcpy(&shstrndx, eh + 0x3E, 2);
  if (!shoff || shentsize < 64 || !shnum || shnum > 4096 || shstrndx >= shnum)
    return 0;
  unsigned char sh[64];
  if (pread(fd, sh, 64, (off_t)(shoff + (uint64_t)shstrndx * shentsize)) != 64)
    return 0;
  uint64_t stroff, strsz;
  memcpy(&stroff, sh + 0x18, 8);
  memcpy(&strsz, sh + 0x20, 8);
  if (strsz > 1 << 20)
    return 0;
  char *names = malloc(strsz + 1);
  if (!names || pread(fd, names, strsz, (off_t)stroff) != (ssize_t)strsz) {
    free(names);
    return 0;
  }
  names[strsz] = 0;
  int found = 0;
  for (unsigned i = 0; i < shnum && !found; i++) {
    if (pread(fd, sh, 64, (off_t)(shoff + (uint64_t)i * shentsize)) != 64)
      break;
    uint32_t nm, type;
    memcpy(&nm, sh, 4);
    memcpy(&type, sh + 4, 4);
    if (type == 7 /* SHT_NOTE */ && nm < strsz && !strcmp(names + nm, ".note.aurora"))
      found = 1;
  }
  free(names);
  return found;
}

// ¿Lo registra /usr/share/aurora/apps/*.desktop (Exec=) como app nativa?
static int registered_native(const char *path) {
  static const char *const dir = "/usr/share/aurora/apps";
  // Las nativas se registran como <nombre-del-binario>.desktop.
  char d[1100];
  snprintf(d, sizeof(d), "%s/%s.desktop", dir, base_name(path));
  FILE *f = fopen(d, "r");
  if (!f)
    return 0;
  char line[512];
  int ok = 0;
  while (fgets(line, sizeof(line), f)) {
    if (strncmp(line, "Exec=", 5))
      continue;
    char *e = line + 5, *sp = strpbrk(e, " \t\r\n");
    if (sp)
      *sp = 0;
    char rp[512];
    ok = resolve(e, rp, sizeof(rp)) && !strcmp(rp, path);
    break;
  }
  fclose(f);
  return ok;
}

static enum kind detect(const char *path) {
  if (has_ext(path, ".msi") || has_ext(path, ".lnk") || has_ext(path, ".bat") ||
      has_ext(path, ".cmd"))
    return K_WINDOWS;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return K_NONE;
  unsigned char h[64];
  ssize_t n = pread(fd, h, sizeof(h), 0);
  enum kind k = K_NONE;
  if (n >= 4 && h[0] == 0x7f && h[1] == 'E' && h[2] == 'L' && h[3] == 'F') {
    k = (elf_has_aurora_note(fd) || registered_native(path)) ? K_AURORA : K_LINUX;
  } else if (n >= 2 && h[0] == '#' && h[1] == '!') {
    k = K_LINUX; // script: su interprete decide
  } else if (n >= 64 && h[0] == 'M' && h[1] == 'Z') {
    uint32_t pe;
    memcpy(&pe, h + 0x3C, 4);
    unsigned char sig[4];
    // PE (Win32/Win64) o, si no, MZ de DOS/NE de 16 bits: Wine abre ambos.
    (void)(pe < (1u << 24) && pread(fd, sig, 4, pe) == 4 && !memcmp(sig, "PE\0\0", 4));
    k = K_WINDOWS;
  } else if (has_ext(path, ".exe") || has_ext(path, ".com")) {
    k = K_WINDOWS;
  }
  close(fd);
  return k;
}

// Reglas del usuario y del sistema: "<patron> <tipo>".
static enum kind rules_lookup_file(const char *conf, const char *path) {
  FILE *f = fopen(conf, "r");
  if (!f)
    return K_NONE;
  char line[512];
  enum kind k = K_NONE;
  while (k == K_NONE && fgets(line, sizeof(line), f)) {
    char *p = line;
    while (isspace((unsigned char)*p))
      p++;
    if (!*p || *p == '#')
      continue;
    char pat[384], typ[32];
    if (sscanf(p, "%383s %31s", pat, typ) != 2)
      continue;
    if (!fnmatch(pat, path, 0) || !fnmatch(pat, base_name(path), FNM_CASEFOLD))
      k = kind_from_name(typ);
  }
  fclose(f);
  return k;
}

static enum kind rules_lookup(const char *path) {
  char user[512];
  const char *home = getenv("HOME");
  if (home && *home) {
    snprintf(user, sizeof(user), "%s/.config/aurora/run.conf", home);
    enum kind k = rules_lookup_file(user, path);
    if (k != K_NONE)
      return k;
  }
  return rules_lookup_file("/etc/aurora/run.conf", path);
}

// ---- Entorno del escritorio (el que pone el Dock) ----
static void load_defaults(void);
static void desktop_env(void) {
  load_defaults();
  setenv("XDG_RUNTIME_DIR", "/run/user/0", 0);
  setenv("WAYLAND_DISPLAY", "wayland-0", 0);
  char bus[300];
  snprintf(bus, sizeof(bus), "unix:path=%s/bus", getenv("XDG_RUNTIME_DIR"));
  setenv("DBUS_SESSION_BUS_ADDRESS", bus, 0);
  setenv("DISPLAY", ":0", 0);
  // El Dock/Aplicaciones lanzan sin el entorno de init: sin esto Qt buscaria
  // el plugin xcb (que no existe) y abortaria. Mismos valores que user/glibc/apps/init.
  static const char *const tk[][2] = {
      {"LANG", "C.UTF-8"},
      {"XDG_DATA_DIRS", "/var/lib/flatpak/exports/share:/usr/local/share:/usr/share"},
      {"GTK_CSD", "0"}, {"GDK_BACKEND", "wayland"},
      {"QT_QPA_PLATFORM", "wayland"}, {"QT_WAYLAND_DISABLE_WINDOWDECORATION", "1"},
      {"QT_PLUGIN_PATH", "/usr/lib/x86_64-linux-gnu/qt5/plugins"},
      {"QT_QPA_PLATFORMTHEME", "xdgdesktopportal"}, {"SDL_VIDEODRIVER", "wayland"},
      {"SDL_VIDEO_WAYLAND_ALLOW_LIBDECOR", "0"}, {"MOZ_ENABLE_WAYLAND", "1"},
      // Aurora no tiene FUSE: los AppImage se descomprimen en /tmp y se ejecutan.
      {"APPIMAGE_EXTRACT_AND_RUN", "1"},
      {"ELECTRON_OZONE_PLATFORM_HINT", "wayland"}, {"DOTNET_EnableDiagnostics", "0"},
      {"GTK_MODULES", "aurora-theme"}, {"GDK_DEBUG", "portals"},
      {"GTK_PATH", "/usr/lib/aurora-gtk"}, {"TK_LIBRARY", "/usr/share/aurora/tk"}, {"GSETTINGS_BACKEND", "memory"},
      {"GSETTINGS_SCHEMA_DIR", "/usr/share/glib-2.0/schemas"},
      {"GDK_PIXBUF_MODULE_FILE", "/usr/lib/x86_64-linux-gnu/gdk-pixbuf-2.0/2.10.0/loaders.cache"},
      {"NO_AT_BRIDGE", "1"}, {"XENVIRONMENT", "/usr/share/aurora/xdg/Xresources"},
      {"XDG_CONFIG_HOME", "/tmp/.config"}, {"XDG_CONFIG_DIRS", "/usr/share/aurora/xdg"},
      {"XDG_CACHE_HOME", "/tmp/.cache"}, {"XDG_DATA_HOME", "/tmp/.local/share"},
  };
  // Un usuario guarda sus ajustes en su casa, no en /tmp.
  const char *home = getenv("HOME");
  if (getuid() != 0 && home && *home) {
    static const char *const xdg[][2] = {{"XDG_CONFIG_HOME", "/.config"},
                                         {"XDG_CACHE_HOME", "/.cache"},
                                         {"XDG_DATA_HOME", "/.local/share"}};
    for (int i = 0; i < 3; i++) {
      char b[512];
      snprintf(b, sizeof(b), "%s%s", home, xdg[i][1]);
      setenv(xdg[i][0], b, 0);
    }
    // Las apps de "flatpak --user" publican sus lanzadores en la casa.
    char dirs[768];
    snprintf(dirs, sizeof(dirs),
             "%s/.local/share/flatpak/exports/share:"
             "/var/lib/flatpak/exports/share:/usr/local/share:/usr/share",
             home);
    setenv("XDG_DATA_DIRS", dirs, 0);
  }
  for (size_t i = 0; i < sizeof(tk) / sizeof(tk[0]); i++)
    setenv(tk[i][0], tk[i][1], 0);
  long t = syscall(ASYS_THEME_GET, 0, 0, 0, 0, 0);
  int light = t >= 0 && (t & 1);
  if (!getenv("AURORA_THEME"))
    setenv("AURORA_THEME", light ? "light" : "dark", 1);
  if (!getenv("GTK_THEME"))
    setenv("GTK_THEME", !strcmp(getenv("AURORA_THEME"), "light") ? "Aurora-light" : "Aurora", 1);
}

// .desktop: Exec= (sin los %f/%u) y Terminal=.
static int read_desktop(const char *file, char *exec, size_t n, int *terminal) {
  FILE *f = fopen(file, "r");
  if (!f)
    return 0;
  char line[1024];
  int in_entry = 0;
  exec[0] = 0;
  while (fgets(line, sizeof(line), f)) {
    line[strcspn(line, "\r\n")] = 0;
    if (line[0] == '[') {
      in_entry = !strcmp(line, "[Desktop Entry]");
      continue;
    }
    if (!in_entry)
      continue;
    if (!strncmp(line, "Exec=", 5)) {
      size_t o = 0;
      for (const char *p = line + 5; *p && o + 1 < n; p++) {
        if (*p == '%' && p[1]) {
          p++;
          continue;
        }
        if (*p == '"')
          continue;
        exec[o++] = *p;
      }
      exec[o] = 0;
    } else if (!strncmp(line, "Terminal=", 9)) {
      *terminal = !strcasecmp(line + 9, "true");
    }
  }
  fclose(f);
  return exec[0] != 0;
}

static void die_msg(const char *path, const char *why) {
  fprintf(stderr, "aurora-run: %s: %s\n", path, why);
}

#define MAX_TRACK 1024
static struct { pid_t pid; char comm[20]; } g_track[MAX_TRACK];
static int g_ntrack;

static int read_comm(pid_t pid, char *out, size_t n) {
  char f[64];
  snprintf(f, sizeof(f), "/proc/%d/comm", (int)pid);
  FILE *fp = fopen(f, "r");
  if (!fp)
    return -1;
  if (!fgets(out, (int)n, fp)) {
    fclose(fp);
    return -1;
  }
  fclose(fp);
  out[strcspn(out, "\n")] = 0;
  return 0;
}

static int read_ppid(pid_t pid) {
  char f[64], line[256];
  snprintf(f, sizeof(f), "/proc/%d/status", (int)pid);
  FILE *fp = fopen(f, "r");
  if (!fp)
    return -1;
  int pp = -1;
  while (fgets(line, sizeof(line), fp))
    if (!strncmp(line, "PPid:", 5)) {
      pp = atoi(line + 5);
      break;
    }
  fclose(fp);
  return pp;
}

static int tracked_index(pid_t pid) {
  for (int i = 0; i < g_ntrack; i++)
    if (g_track[i].pid == pid)
      return i;
  return -1;
}

static int is_tracked(pid_t pid) {
  return tracked_index(pid) >= 0;
}

// Anade a g_track todo proceso cuyo ancestro sea `root` (varias pasadas: un
// hijo puede aparecer en /proc antes que su padre en el listado).
static void track_descendants(pid_t root) {
  for (int pass = 0; pass < 4; pass++) {
    int added = 0;
    DIR *d = opendir("/proc");
    if (!d)
      return;
    struct dirent *e;
    while ((e = readdir(d))) {
      pid_t pid = (pid_t)atoi(e->d_name);
      if (pid <= 1 || pid == getpid())
        continue;
      int tr = tracked_index(pid);
      if (tr < 0 && g_ntrack >= MAX_TRACK)
        continue;
      int pp = read_ppid(pid);
      if (tr >= 0) { // el nombre cambia con execve (sh -> code): se refresca
        if (pp == root || (pp > 1 && is_tracked(pp)))
          read_comm(pid, g_track[tr].comm, sizeof(g_track[0].comm));
        continue;
      }
      if (pp == root || (pp > 1 && is_tracked(pp))) {
        g_track[g_ntrack].pid = pid;
        if (read_comm(pid, g_track[g_ntrack].comm, sizeof(g_track[0].comm)) == 0)
          g_ntrack++;
        added = 1;
      }
    }
    closedir(d);
    if (!added)
      break;
  }
}

// Sigue siendo el mismo proceso (mismo nombre) y no un pid reutilizado.
static int tracked_alive(int i) {
  char c[20];
  return read_comm(g_track[i].pid, c, sizeof(c)) == 0 && !strcmp(c, g_track[i].comm);
}

static int any_tracked_alive(void) {
  for (int i = 0; i < g_ntrack; i++)
    if (tracked_alive(i))
      return 1;
  return 0;
}

static void kill_tracked(int sig) {
  for (int i = 0; i < g_ntrack; i++)
    if (tracked_alive(i))
      kill(g_track[i].pid, sig);
}

static volatile pid_t g_child_pg;
static void fwd_term(int sig) {
  if (g_child_pg > 0)
    kill(-g_child_pg, sig);
}

// Marca para el kernel: AURORA_RUN = carpeta del programa que se lanza. execve no
// vuelve a redirigir lo que este en esa carpeta (el propio programa, sus ayudantes),
// pero SI las apps de otras carpetas: la marca la heredan el terminal, los scripts, etc.
static void mark_launched(const char *prog) {
  char dir[1024];
  snprintf(dir, sizeof(dir), "%s", prog);
  char *sl = strrchr(dir, '/');
  if (sl)
    *sl = 0;
  setenv("AURORA_RUN", sl ? dir : ".", 1);
}

// ---- Parametros comunes (/etc/aurora/run-defaults.conf) ----
// "env NOMBRE=VALOR": variable para toda app grafica (sin pisar la que ya exista).
// "args chromium FLAG...": flags para Chromium/Electron (si el usuario no puso ya el
// mismo flag). Son muletas temporales: cuando haya GPU y sandbox para todos, se vacia.
#define RUN_DEFAULTS "/etc/aurora/run-defaults.conf"
#define MAX_DEF_ARGS 16
static char g_def_args[MAX_DEF_ARGS][96];
static int g_def_nargs;
static char g_def_root[MAX_DEF_ARGS][96]; // solo como root (Chromium se niega sin --no-sandbox)
static int g_def_nroot;
static void load_defaults(void) {
  static int done;
  if (done)
    return;
  done = 1;
  FILE *f = fopen(RUN_DEFAULTS, "r");
  if (!f) { // sin fichero: los valores de siempre
    snprintf(g_def_args[0], sizeof(g_def_args[0]), "--disable-gpu");
    g_def_nargs = 1;
    snprintf(g_def_root[0], sizeof(g_def_root[0]), "--no-sandbox");
    g_def_nroot = 1;
    return;
  }
  char line[256];
  while (fgets(line, sizeof(line), f)) {
    char *nlp = strchr(line, '\n');
    if (nlp)
      *nlp = 0;
    char *p = line;
    while (*p == ' ' || *p == '\t')
      p++;
    if (!strncmp(p, "env ", 4)) {
      p += 4;
      while (*p == ' ')
        p++;
      char *eq = strchr(p, '=');
      if (eq) {
        *eq = 0;
        setenv(p, eq + 1, 0);
      }
    } else if (!strncmp(p, "args chromium", 13)) {
      char *sv = NULL;
      strtok_r(p, " \t", &sv); // args
      char *fam = strtok_r(NULL, " \t", &sv); // chromium | chromium-root
      int root = fam && !strcmp(fam, "chromium-root");
      for (char *t = strtok_r(NULL, " \t", &sv); t; t = strtok_r(NULL, " \t", &sv)) {
        if (root && g_def_nroot < MAX_DEF_ARGS)
          snprintf(g_def_root[g_def_nroot++], sizeof(g_def_root[0]), "%s", t);
        else if (!root && g_def_nargs < MAX_DEF_ARGS)
          snprintf(g_def_args[g_def_nargs++], sizeof(g_def_args[0]), "%s", t);
      }
    }
  }
  fclose(f);
}

// ---- Java ----
// El agente que pone el selector de archivos de Aurora en Swing y AWT. Va como argumento de
// `java`; JAVA_TOOL_OPTIONS haría lo mismo, pero escribe un aviso en cada ejecución y hay
// programas que leen esa salida. Queda para las apps que llevan su propia máquina virtual.
#define JAVA_AGENT "/usr/share/aurora/java/aurora.jar"

// Java saca os.name de uname, que aquí no dice "Linux". Java 8 no arranca con un nombre que no
// conoce, y muchos programas eligen por él sus bibliotecas nativas (LWJGL, JNA, SQLite...).
#define JAVA_OS "-Dos.name=Linux"

// ¿`home` es una máquina virtual de Java con esta biblioteca? (las recortadas pueden no traer
// `instrument`, la de los agentes)
static int jvm_has(const char *home, const char *name) {
  static const char *const lib[] = {"lib", "lib/amd64", "jre/lib/amd64"};
  char p[1200];
  for (int i = 0; i < 3; i++) {
    snprintf(p, sizeof(p), "%s/%s/lib%s.so", home, lib[i], name);
    if (is_file(p))
      return 1;
  }
  return 0;
}

// Argumentos que van delante de los del programa: pone hasta 2 en `out` y devuelve cuántos.
// Para `java`, el nombre del sistema y el agente; para las herramientas del JDK (javac, jar...),
// el nombre. Si es una app con la máquina virtual dentro (jpackage, JetBrains...), deja puesta
// JAVA_TOOL_OPTIONS y devuelve 0.
static int java_args(const char *path, char **out) {
  static char real[4096];
  if (!realpath(path, real))
    return 0;
  const char *b = base_name(real);
  int launcher = !strcmp(b, "java");
  for (int up = 0; up < 2; up++) { // <raíz>/bin/java -> <raíz>
    char *sl = strrchr(real, '/');
    if (!sl || sl == real)
      return 0;
    *sl = 0;
  }
  if (jvm_has(real, "java")) {
    out[0] = launcher ? JAVA_OS : "-J" JAVA_OS;
    out[1] = "-javaagent:" JAVA_AGENT;
    return launcher && is_file(JAVA_AGENT) && jvm_has(real, "instrument") ? 2 : 1;
  }
  static const char *const in[] = {"lib/runtime", "jbr", "jre", "runtime"};
  for (int i = 0; i < 4; i++) {
    char h[1200];
    snprintf(h, sizeof(h), "%.1000s/%s", real, in[i]);
    if (jvm_has(h, "java")) {
      const char *o = getenv("JAVA_TOOL_OPTIONS");
      char v[4096];
      if (o && strstr(o, JAVA_OS))
        return 0;
      snprintf(v, sizeof(v), "%s%s" JAVA_OS "%s", o ? o : "", o && *o ? " " : "",
               is_file(JAVA_AGENT) && jvm_has(h, "instrument") ? " -javaagent:" JAVA_AGENT : "");
      setenv("JAVA_TOOL_OPTIONS", v, 1);
      return 0;
    }
  }
  return 0;
}

// Electron/Chromium: junto al binario hay resources.pak / icudtl.dat.
static int is_electron(const char *path) {
  char dir[1024], f[1100];
  snprintf(dir, sizeof(dir), "%s", path);
  char *sl = strrchr(dir, '/');
  if (!sl)
    return 0;
  *sl = 0;
  snprintf(f, sizeof(f), "%s/icudtl.dat", dir);
  if (is_file(f))
    return 1;
  snprintf(f, sizeof(f), "%s/resources.pak", dir);
  return is_file(f);
}

// ---- Identidad: AuroraOS, no "Linux" (installer/aurora-identidad) ----
// Firefox/Thunderbird (Gecko) y Chrome/Electron llevan "Linux" fijo de fabrica en el
// user agent. aurora-identidad lo cambia (prefs por omision en Gecko, la cadena del
// binario en Chromium). El envoltorio de dpkg lo hace al instalar; aqui se cubre lo que
// no pasa por dpkg (tarballs en el home, autoactualizaciones) antes de abrirlo.
#ifndef IDENT_TOOL
#define IDENT_TOOL "/usr/bin/aurora-identidad"
#endif
#define IDENT_STAMP ".aurora-identidad"
enum ident_kind { ID_NONE, ID_GECKO, ID_CHROMIUM };

static int path_in(const char *dir, const char *name, struct stat *st) {
  char f[4400];
  struct stat tmp;
  snprintf(f, sizeof(f), "%s/%s", dir, name);
  return stat(f, st ? st : &tmp) == 0;
}

static enum ident_kind ident_kind_of(const char *dir) {
  if (path_in(dir, "application.ini", NULL) && path_in(dir, "omni.ja", NULL))
    return ID_GECKO;
  if (path_in(dir, "icudtl.dat", NULL) &&
      (path_in(dir, "v8_context_snapshot.bin", NULL) || path_in(dir, "snapshot_blob.bin", NULL)))
    return ID_CHROMIUM;
  return ID_NONE;
}

// Hace falta (re)aplicar? Gecko: las prefs son mas viejas que application.ini.
// Chromium: algun binario grande se escribio despues del estado (ctime: el rename del
// parche lo pone antes de escribir el estado; una actualizacion, despues).
static int ident_stale(const char *dir, enum ident_kind k) {
  struct stat a, b;
  if (k == ID_GECKO) {
    if (!path_in(dir, "defaults/pref/aurora-identidad.js", &a) || !path_in(dir, "application.ini", &b))
      return 1;
    return a.st_mtime < b.st_mtime;
  }
  if (!path_in(dir, IDENT_STAMP, &a))
    return 1;
  DIR *d = opendir(dir);
  if (!d)
    return 0;
  struct dirent *e;
  int stale = 0;
  while (!stale && (e = readdir(d))) {
    if (strstr(e->d_name, ".so") || e->d_name[0] == '.')
      continue;
    char f[4400];
    snprintf(f, sizeof(f), "%s/%s", dir, e->d_name);
    if (lstat(f, &b) == 0 && S_ISREG(b.st_mode) && (b.st_mode & 0111) && b.st_size >= (20 << 20) &&
        b.st_ctime > a.st_mtime)
      stale = 1;
  }
  closedir(d);
  return stale;
}

static void ident_fix(const char *dir) {
  if (access(IDENT_TOOL, X_OK) != 0 || access(dir, W_OK) != 0)
    return;
  pid_t c = fork();
  if (c == 0) {
    int nul = open("/dev/null", O_WRONLY);
    if (nul >= 0)
      dup2(nul, STDOUT_FILENO);
    execl(IDENT_TOOL, IDENT_TOOL, "arreglar", dir, (char *)NULL);
    _exit(127);
  }
  if (c > 0)
    while (waitpid(c, NULL, 0) < 0 && errno == EINTR) {
    }
}

// Navegador Chromium: user agent completo guardado por aurora-identidad ("ua=...").
static int ident_browser_ua(const char *dir, char *ua, size_t n) {
  if (path_in(dir, "resources/app.asar", NULL) || path_in(dir, "resources/app", NULL))
    return 0; // Electron (VS Code...): basta con el binario, sin flags de navegador
  char f[4400];
  snprintf(f, sizeof(f), "%s/%s", dir, IDENT_STAMP);
  FILE *fp = fopen(f, "r");
  if (!fp)
    return 0;
  char line[1024];
  int ok = 0;
  while (fgets(line, sizeof(line), fp)) {
    if (!strncmp(line, "ua=", 3)) {
      line[strcspn(line, "\n")] = 0;
      snprintf(ua, n, "%s", line + 3);
      ok = ua[0] != 0;
    }
  }
  fclose(fp);
  return ok;
}

// Quien prefiera el de serie: AURORA_UA=linux o ~/.config/aurora/ua-linux.
static int ident_optout(void) {
  const char *e = getenv("AURORA_UA");
  if (e && !strcmp(e, "linux"))
    return 1;
  const char *h = getenv("HOME");
  char f[1024];
  snprintf(f, sizeof(f), "%s/.config/aurora/ua-linux", h ? h : "/root");
  return access(f, F_OK) == 0;
}

// ---- GPU por app ----
// /usr/share/aurora/gpu-apps: una app por linea (nombre del ejecutable). "nombre"
// = con GPU, "!nombre" = forzar software. AURORA_GPU=1/0 manda sobre la lista.
// Sin entrada, como siempre (las apps GL eligen solas; Electron sin GPU).
#define GPU_LIST "/usr/share/aurora/gpu-apps"
#define GPU_LOG "/data/aurora-gpu.log"
static int gpu_pref(const char *path) {
  const char *e = getenv("AURORA_GPU");
  if (e && *e)
    return atoi(e) ? 1 : 0;
  FILE *f = fopen(GPU_LIST, "r");
  if (!f)
    return -1;
  const char *b = base_name(path);
  char l[256];
  int r = -1;
  while (fgets(l, sizeof(l), f)) {
    char *p = l;
    while (*p == ' ' || *p == '\t')
      p++;
    p[strcspn(p, " \t\r\n#")] = 0;
    if (!*p)
      continue;
    if (*p == '!' && !strcmp(p + 1, b))
      r = 0;
    else if (!strcmp(p, b))
      r = 1;
  }
  fclose(f);
  return r;
}
static int gpu_hw_present(void) {
  FILE *f = fopen("/sys/class/drm/card0/device/uevent", "r");
  char l[128];
  int ok = 0;
  while (f && fgets(l, sizeof(l), f))
    if (!strncmp(l, "DRIVER=", 7))
      ok = strstr(l, "i915") || strstr(l, "xe") || strstr(l, "amdgpu") || strstr(l, "radeon") ||
           strstr(l, "nouveau") || strstr(l, "nvidia");
  if (f)
    fclose(f);
  return ok;
}
static void gpu_env(int on) {
  if (on) {
    unsetenv("LIBGL_ALWAYS_SOFTWARE");
    unsetenv("GSK_RENDERER");
    unsetenv("MESA_LOADER_DRIVER_OVERRIDE");
    unsetenv("QT_QUICK_BACKEND");
    setenv("AURORA_FIREFOX_GPU", "1", 1);
  } else {
    setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
    setenv("GSK_RENDERER", "cairo", 1);
    setenv("QT_QUICK_BACKEND", "software", 1);
    setenv("AURORA_FIREFOX_GPU", "0", 1);
  }
}
static void gpu_log(const char *path, int st, long secs) {
  FILE *f = fopen(GPU_LOG, "a");
  if (!f)
    return;
  time_t now = time(NULL);
  char ts[32];
  strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", localtime(&now));
  if (WIFSIGNALED(st))
    fprintf(f, "%s %s: murio con GPU (senal %d, %ld s); relanzada por software\n", ts, path,
            WTERMSIG(st), secs);
  else
    fprintf(f, "%s %s: salio con GPU (codigo %d, %ld s); relanzada por software\n", ts, path,
            WEXITSTATUS(st), secs);
  fclose(f);
}

// --sesion PROG [args]: el Dock (kernel) lanza como root y sin entorno. Baja al
// usuario de la sesion grafica (/run/aurora-session, lo escribe init) y ejecuta.
static void enter_session(void) {
  if (getuid() != 0)
    return; // ya es un usuario
  char name[64] = "";
  FILE *f = fopen("/run/aurora-session", "r");
  if (f) {
    if (fscanf(f, "%63s", name) != 1)
      name[0] = 0;
    fclose(f);
  }
  if (!strcmp(name, "root"))
    return; // sesion root explicita (init la anota)
  struct passwd *pw = name[0] ? getpwnam(name) : NULL;
  if (!pw || pw->pw_uid == 0 || initgroups(pw->pw_name, pw->pw_gid) || setgid(pw->pw_gid) ||
      setuid(pw->pw_uid)) {
    FILE *k = fopen("/dev/kmsg", "w");
    if (k) {
      fprintf(k, "aurora-run: no puedo entrar en la sesion '%s'; no lo abro como root\n", name);
      fclose(k);
    }
    _exit(126);
  }
  char b[512];
  setenv("HOME", pw->pw_dir, 1);
  setenv("USER", pw->pw_name, 1);
  setenv("LOGNAME", pw->pw_name, 1);
  snprintf(b, sizeof(b), "/run/user/%u", pw->pw_uid);
  setenv("XDG_RUNTIME_DIR", b, 1);
  snprintf(b, sizeof(b), "unix:path=/run/user/%u/bus", pw->pw_uid);
  setenv("DBUS_SESSION_BUS_ADDRESS", b, 1);
  snprintf(b, sizeof(b), "%s/.config", pw->pw_dir);
  setenv("XDG_CONFIG_HOME", b, 1);
  snprintf(b, sizeof(b), "%s/.cache", pw->pw_dir);
  setenv("XDG_CACHE_HOME", b, 1);
  snprintf(b, sizeof(b), "%s/.local/share", pw->pw_dir);
  setenv("XDG_DATA_HOME", b, 1);
  if (chdir(pw->pw_dir))
    (void)chdir("/");
}

int main(int argc, char **argv) {
  if (argc > 2 && !strcmp(argv[1], "--sesion")) {
    enter_session();
    desktop_env();
    execv(argv[2], argv + 2);
    perror(argv[2]);
    return 127;
  }
  int que = 0, terminal = 0, binfmt = 0, directo = 0;
  enum kind force = K_NONE;
  int i = 1;
  for (; i < argc && argv[i][0] == '-' && argv[i][1] == '-'; i++) {
    if (!strcmp(argv[i], "--que") || !strcmp(argv[i], "--what"))
      que = 1;
    else if (!strcmp(argv[i], "--terminal"))
      terminal = 1;
    else if (!strcmp(argv[i], "--binfmt"))
      binfmt = 1;
    else if (!strcmp(argv[i], "--directo")) // ya viene de la Tienda: no volver a ella
      directo = 1;
    else if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--verbose"))
      g_verbose = 1;
    else if (!strcmp(argv[i], "--con") && i + 1 < argc)
      force = kind_from_name(argv[++i]);
    else if (!strcmp(argv[i], "--")) {
      i++;
      break;
    } else if (!strcmp(argv[i], "--help")) {
      printf("Uso: aurora-run [--que] [--terminal] [--con aurora|linux|windows|vm] "
             "PROGRAMA [args...]\n");
      return 0;
    }
  }
  if (i >= argc) {
    fprintf(stderr, "Uso: aurora-run [--que] [--terminal] [--con TIPO] PROGRAMA [args...]\n");
    return 2;
  }
  if (getenv("AURORA_RUN_VERBOSE"))
    g_verbose = 1;

  // Un .desktop: se lanza su Exec= (y sus argumentos van detras).
  char dexec[1024];
  if (has_ext(argv[i], ".desktop") && is_file(argv[i])) {
    if (!read_desktop(argv[i], dexec, sizeof(dexec), &terminal)) {
      die_msg(argv[i], "el .desktop no tiene Exec=");
      return 127;
    }
    static char *nargv[MAX_ARGS + 8];
    int nc = 0;
    nargv[nc++] = argv[0];
    if (que)
      nargv[nc++] = "--que";
    if (terminal)
      nargv[nc++] = "--terminal";
    nargv[nc++] = "--";
    for (char *s = NULL, *t = strtok_r(dexec, " \t", &s); t && nc < MAX_ARGS; t = strtok_r(NULL, " \t", &s))
      nargv[nc++] = t;
    for (int j = i + 1; j < argc && nc < MAX_ARGS + 6; j++)
      nargv[nc++] = argv[j];
    nargv[nc] = NULL;
    execv("/proc/self/exe", nargv);
    execv("/usr/bin/aurora-run", nargv);
    return 127;
  }

  char path[1024];
  if (!resolve(argv[i], path, sizeof(path))) {
    // "notepad", "winecfg": programas de Wine que no estan en PATH.
    if (force == K_WINDOWS) {
      snprintf(path, sizeof(path), "%s", argv[i]);
    } else {
      die_msg(argv[i], "no se encuentra");
      return 127;
    }
  }

  // Paquetes: .deb se instala con la Tienda (ventana con el avance) y las
  // .AppImage se abren con una ventana de "Abriendo...".
  if (force == K_NONE && !que && !terminal && !directo && is_file("/usr/bin/tienda")) {
    const char *mode = has_ext(path, ".deb") ? "--paquete"
                       : has_ext(path, ".appimage") ? "--ejecutar" : NULL;
    if (mode) {
      execl("/usr/bin/tienda", "tienda", mode, path, (char *)NULL);
    }
  }

  enum kind k = force;
  const char *why = "--con";
  if (k == K_NONE) {
    k = rules_lookup(path);
    why = "regla de run.conf";
  }
  if (k == K_NONE) {
    k = detect(path);
    why = "formato del fichero";
  }
  // Un PE que una regla manda a "aurora"/"linux" volveria aqui por el kernel.
  if (binfmt && (k == K_AURORA || k == K_LINUX))
    k = K_WINDOWS;

  if (que || g_verbose) {
    printf("%s: %s (%s; %s)\n", path, kind_name[k], kind_desc[k], why);
    fflush(stdout);
    if (que)
      return k == K_NONE ? 1 : 0;
  }

  // GPU por app (lista blanca). Con GPU y sin terminal se vigila el arranque: si la app
  // cae en los primeros 10 s, se anota y se relanza por software.
  int gpu = (k == K_LINUX) ? gpu_pref(path) : -1;
  if (gpu == 1 && !gpu_hw_present())
    gpu = -1;
  if (gpu == 1 && !terminal) {
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    gpu_env(1);
    pid_t c = fork();
    if (c > 0) {
      int st = 0;
      while (waitpid(c, &st, 0) < 0 && errno == EINTR) {
      }
      clock_gettime(CLOCK_MONOTONIC, &b);
      long secs = (long)(b.tv_sec - a.tv_sec);
      int bad = WIFSIGNALED(st) || (WIFEXITED(st) && WEXITSTATUS(st) != 0);
      if (!bad || secs >= 10)
        return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
      gpu_log(path, st, secs);
      gpu = 0;
    }
  }
  if (gpu >= 0)
    gpu_env(gpu);

  static char *nargv[MAX_ARGS + 8];
  int nc = 0;
  if (terminal) {
    nargv[nc++] = TERMINAL;
    nargv[nc++] = "-e";
  }
  const char *prog;
  switch (k) {
  case K_AURORA:
  case K_LINUX:
    if (k == K_LINUX)
      desktop_env();
    prog = path;
    nargv[nc++] = path;
    break;
  case K_WINDOWS:
    desktop_env();
    if (!is_file(WINE_LAUNCHER)) {
      die_msg(path, "es una app Windows y esta ISO no trae Wine (WITH_WINE=1)");
      return 126;
    }
    prog = WINE_LAUNCHER;
    nargv[nc++] = WINE_LAUNCHER;
    nargv[nc++] = path;
    break;
  case K_VM:
    if (!is_file(VM_LAUNCHER)) {
      die_msg(path, "la mini-VM de Aurora todavia no esta disponible");
      return 126;
    }
    desktop_env();
    prog = VM_LAUNCHER;
    nargv[nc++] = VM_LAUNCHER;
    nargv[nc++] = path;
    break;
  default:
    die_msg(path, "no es un programa que Aurora sepa abrir");
    return 126;
  }
  // Apps Electron/Chromium (VS Code...): como root sin --no-sandbox abortan con
  // int3 ("Running as root without --no-sandbox is not supported"), que es lo
  // que pasaba al reabrir VS Code desde el lanzador. Aurora corre todo como
  // root y no tiene sandbox de usuario: se anaden los flags que necesita.
  if (k == K_LINUX && is_electron(path)) { // root y usuarios: el sandbox de Chromium no funciona aun (sin userns/seccomp completos)
    int has_ud = 0;
    load_defaults();
    for (int d = 0; d < g_def_nargs + (getuid() == 0 ? g_def_nroot : 0); d++) {
      const char *fl_s = d < g_def_nargs ? g_def_args[d] : g_def_root[d - g_def_nargs];
      size_t fl = strcspn(fl_s, "=");
      int has = 0;
      for (int j = i + 1; j < argc; j++)
        if (!strncmp(argv[j], fl_s, fl))
          has = 1;
      if (!strcmp(fl_s, "--disable-gpu") && gpu == 1)
        has = 1; // app con GPU (lista gpu-apps)
      if (!has && nc < MAX_ARGS + 4)
        nargv[nc++] = (char *)fl_s;
    }
    // Perfil de Chrome/Chromium: XDG_CONFIG_HOME=/tmp/.config lo comparten root y el
    // usuario, y lo que crea uno (ej. sudo google-chrome) el otro no puede escribirlo:
    // Chrome moria con int3 al no poder crear su carpeta. Cada uno usa la suya, y el
    // usuario la de su casa (persistente: el perfil sobrevive al reinicio).
    {
      const char *xc = getenv("XDG_CONFIG_HOME");
      if (!xc || !*xc || !strcmp(xc, "/tmp/.config")) {
        char cfg[512];
        const char *hm = getenv("HOME");
        if (getuid() == 0)
          snprintf(cfg, sizeof(cfg), "%s", access("/data", W_OK) == 0 ? "/data/.config-root" : "/tmp/.config-root");
        else if (hm && *hm && strncmp(hm, "/tmp", 4) && access(hm, W_OK) == 0)
          snprintf(cfg, sizeof(cfg), "%s/.config", hm);
        else
          snprintf(cfg, sizeof(cfg), "/tmp/.config-u%u", (unsigned)getuid());
        mkdir(cfg, 0700);
        setenv("XDG_CONFIG_HOME", cfg, 1);
      }
    }
    for (int j = i + 1; j < argc; j++)
      if (!strncmp(argv[j], "--user-data-dir", 15))
        has_ud = 1;
    if (!has_ud && nc < MAX_ARGS + 4 && getuid() == 0 && access("/data", W_OK) == 0 &&
        strstr(path, "/code")) // VS Code: mismo perfil que al lanzarlo a mano
      nargv[nc++] = "--user-data-dir=/data/vsc";
  }
  int java = k == K_LINUX && nc < MAX_ARGS + 4 ? java_args(path, nargv + nc) : 0;
  nc += java;
  if (k == K_LINUX) {
    static char real[4096]; // realpath exige PATH_MAX
    if (realpath(path, real)) {
      char *sl = strrchr(real, '/');
      if (sl && sl != real) {
        *sl = 0;
        enum ident_kind ik = ident_kind_of(real);
        char *up = strrchr(real, '/');
        if (ik == ID_NONE && up && up != real && !strcmp(up, "/bin")) { // VS Code: <app>/bin/code
          *up = 0;
          ik = ident_kind_of(real);
          if (ik == ID_NONE)
            *up = '/';
        }
        if (ik != ID_NONE && ident_stale(real, ik))
          ident_fix(real);
        static char ua_arg[1100];
        char ua[1024];
        int has_ua = 0;
        for (int j = i + 1; j < argc; j++)
          if (!strncmp(argv[j], "--user-agent", 12) || !strncmp(argv[j], "--enable-features", 17))
            has_ua = 1;
        if (ik == ID_CHROMIUM && !has_ua && !ident_optout() && ident_browser_ua(real, ua, sizeof(ua)) &&
            nc < MAX_ARGS + 3) {
          // El user agent ya va sin "Linux" (binario); las client hints (Sec-CH-UA-Platform)
          // solo se pueden dejar en blanco, y Chromium lo permite con un user agent propio.
          snprintf(ua_arg, sizeof(ua_arg), "--user-agent=%s", ua);
          nargv[nc++] = ua_arg;
          nargv[nc++] = "--enable-features=UACHOverrideBlank";
        }
      }
    }
  }
  for (int j = i + 1; j < argc && nc < MAX_ARGS + 6; j++)
    nargv[nc++] = argv[j];
  nargv[nc] = NULL;
  if (terminal)
    prog = TERMINAL;
  // Electron/Chromium lanzado desde el escritorio (sin terminal): al cerrar la
  // ventana el proceso principal sale, pero los hijos (GPU, red, extensiones,
  // zygote...) se quedaban vivos como huerfanos con cientos de MB. aurora-run
  // los vigila: arranca la app en su propio grupo y, cuando sale el principal,
  // da unos segundos de cortesia y termina lo que quede del grupo.
  if (k == K_LINUX && !terminal && !isatty(STDIN_FILENO) && is_electron(path)) {
    mark_launched(prog);
    pid_t child = fork();
    if (child == 0) {
      setpgid(0, 0);
      execv(prog, nargv);
      _exit(errno == ENOENT ? 127 : 126);
    }
    if (child > 0) {
      setpgid(child, child);
      signal(SIGTERM, fwd_term);
      signal(SIGINT, fwd_term);
      g_child_pg = child;
      int st = 0;
      // Mientras vive el principal se anotan sus descendientes: algunos hijos
      // (resolutor del entorno del shell, terminales) cambian de sesion con
      // setsid y no caerian con el grupo.
      for (;;) {
        pid_t w = waitpid(child, &st, WNOHANG);
        if (w == child)
          break;
        if (w < 0 && errno != EINTR)
          break;
        track_descendants(child);
        usleep(500000);
      }
      track_descendants(child);
      for (int t = 0; t < 30; t++) { // ~3 s para que salgan solos
        if (kill(-child, 0) < 0 && !any_tracked_alive())
          break;
        usleep(100000);
      }
      kill_tracked(SIGTERM);
      if (kill(-child, SIGTERM) == 0 || any_tracked_alive()) {
        usleep(1500000);
        kill_tracked(SIGKILL);
        kill(-child, SIGKILL);
      }
      return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    }
  }
  // Ese argumento ya le dice al kernel que `java` pasó por aquí; con la marca, los programas Java
  // que lance otro con la misma máquina virtual se quedarían sin él.
  if (java)
    unsetenv("AURORA_RUN");
  else
    mark_launched(prog);
  execv(prog, nargv);
  fprintf(stderr, "aurora-run: %s: %s\n", prog, strerror(errno));
  return errno == ENOENT ? 127 : 126;
}
