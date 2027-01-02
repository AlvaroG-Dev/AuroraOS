#define _GNU_SOURCE
// user/glibc/apps/init/main.c
//
// init (PID 1) de Aurora OS.
//
// Responsabilidades:
//   1. Lanzar el terminal gráfico (/apps/terminal) como primer hijo.
//   2. Reapear huérfanos reparentados a PID 1 por el kernel cuando su
//      padre muere (Bloque D en kernel/process.c).
//   3. Relanzar el terminal si muere por crash. Si el usuario lo cierra
//      limpiamente (exit 0), NO respawnear — init se queda como reaper.
//
// NO hace (todavía):
//   - mount(/proc)      -> el kernel ya lo monta.
//   - Leer /etc/inittab -> no existe.
//   - Login / getty     -> el terminal arranca directamente sh.
//   - Doble fork de daemons -> no hay daemons clásicos.
//   - Relanzar el terminal tras un cierre limpio -> hace falta un
//     launcher (taskbar, Ctrl+Alt+T, ...). Pendiente Fase 4.

#include <dirent.h>
#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TERMINAL_PATH "/usr/bin/terminal"
#define WAYLAND_PATH "/usr/bin/aurora-wayland"
#define RESPAWN_DELAY_SEC 1

static char *default_envp[] = {
    "PATH=/usr/bin:/usr/sbin:/usr/local/bin:/bin:/sbin",
    "TERM=linux",
    "HOME=/data",
    "USER=root",
    "LOGNAME=root",
    "SHELL=/bin/sh",
    "PWD=/",
    "TMPDIR=/tmp",
    // Sin FUSE: los AppImage se descomprimen y se ejecutan (tambien en terminal).
    "APPIMAGE_EXTRACT_AND_RUN=1",
    // Apps Wayland: las ventanas las gestiona aurora-wayland (ver abajo).
    "XDG_RUNTIME_DIR=/run/user/0",
    // Como en Linux: sin la variable, Flatpak no da el bus de sesion a las apps.
    "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/0/bus",
    "WAYLAND_DISPLAY=wayland-0",
    "LANG=C.UTF-8",
    "XDG_DATA_DIRS=/var/lib/flatpak/exports/share:/usr/local/share:/usr/share",
    // Que ningun toolkit dibuje su propia barra de titulo: la unica es la de
    // Aurora (los que no lo respetan se recortan en aurora-wayland, ver
    // /usr/share/aurora/csd-rules.conf).
    "GTK_CSD=0",
    "QT_QPA_PLATFORM=wayland",
    "QT_WAYLAND_DISABLE_WINDOWDECORATION=1",
    "SDL_VIDEODRIVER=wayland",
    "SDL_VIDEO_WAYLAND_ALLOW_LIBDECOR=0",
    "MOZ_ENABLE_WAYLAND=1",
    "ELECTRON_OZONE_PLATFORM_HINT=wayland",
    // vsce-sign (.NET, verifica firmas de extensiones de VS Code) muere con su
    // servidor de diagnostico (socket + FIFOs en /tmp): sin esto no se instalan extensiones.
    "DOTNET_EnableDiagnostics=0",
    // OpenGL/EGL: por software (Mesa llvmpipe sobre wl_shm) salvo que haya
    // una GPU con driver de Linux (ver gpu_env_setup(): quita la linea).
    "EGL_PLATFORM=wayland",
    "LIBGL_ALWAYS_SOFTWARE=1",
    "MESA_SHADER_CACHE_DISABLE=true",
    // GLX de las apps X11 (Xwayland+glamor) por la GPU NVIDIA: libglvnd elegiria
    // Mesa/llvmpipe. gpu_env_setup() quita esta linea si card0 no es NVIDIA.
    "__GLX_VENDOR_LIBRARY_NAME=nvidia",
    // GTK3 / Qt5: sin dconf ni bus de accesibilidad, datos en /usr/share y
    // configuracion de GTK en /usr/share/aurora/xdg (ver settings.ini).
    // Apps X11: Xwayland (lo arranca aurora-wayland) escucha en :0.
    "DISPLAY=:0",
    // Recursos de las apps Xt (xterm...): fuente del sistema y colores.
    "XENVIRONMENT=/usr/share/aurora/xdg/Xresources",
    "GDK_BACKEND=wayland",
    "GTK_THEME=Aurora",
    // GTK4 pide los diálogos y los ajustes al escritorio (aurora-portal).
    "GDK_DEBUG=portals",
    // Modulo que cambia el tema GTK3 en vivo con el modo claro/oscuro.
    // (Flatpak no debe heredarlo: ver flatpak_env_override().)
    "GTK_MODULES=aurora-theme",
    "GTK_PATH=/usr/lib/aurora-gtk",
    "TK_LIBRARY=/usr/share/aurora/tk",
    "GSETTINGS_BACKEND=memory",
    "GSETTINGS_SCHEMA_DIR=/usr/share/glib-2.0/schemas",
    "GDK_PIXBUF_MODULE_FILE=/usr/lib/x86_64-linux-gnu/gdk-pixbuf-2.0/2.10.0/loaders.cache",
    "NO_AT_BRIDGE=1",
    "QT_PLUGIN_PATH=/usr/lib/x86_64-linux-gnu/qt5/plugins",
    // Diálogos del escritorio para toda Qt (5, 6 o la que traiga un AppImage). En la Qt5
    // del sistema responde además el tema de Aurora (user/aurora-qt-theme).
    "QT_QPA_PLATFORMTHEME=xdgdesktopportal",
    "XDG_CONFIG_HOME=/tmp/.config",
    "XDG_CONFIG_DIRS=/usr/share/aurora/xdg",
    "XDG_CACHE_HOME=/tmp/.cache",
    "XDG_DATA_HOME=/tmp/.local/share",
    NULL,
};

// ¿Hay una GPU con 3D por hardware? Lo dice el driver de Linux que ha
// atado a card0 (DRIVER= en su uevent). Con bochs/simpledrm/virtio o el
// backend nativo no hay y Mesa sigue en llvmpipe; con i915/amdgpu/nouveau
// Mesa elige solo crocus/iris/radeonsi/nouveau segun el PCI id, como en
// Linux, sin pedirle nada al usuario.
static int gpu_has_hw_3d(void) {
  static const char *const hw[] = {"i915", "amdgpu", "radeon", "nouveau", NULL};
  char buf[512];
  int fd = open("/sys/class/drm/card0/device/uevent", O_RDONLY);
  if (fd < 0)
    return 0;
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0)
    return 0;
  buf[n] = '\0';
  char *d = strstr(buf, "DRIVER=");
  if (!d)
    return 0;
  d += 7;
  for (int i = 0; hw[i]; i++) {
    size_t l = strlen(hw[i]);
    if (!strncmp(d, hw[i], l) && (d[l] == '\n' || d[l] == '\0'))
      return 1;
  }
  return 0;
}

// ¿card0 es una GPU NVIDIA (vendor PCI 0x10de)?
static int gpu_is_nvidia(void) {
  char buf[32];
  int fd = open("/sys/class/drm/card0/device/vendor", O_RDONLY);
  if (fd < 0)
    return 0;
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0)
    return 0;
  buf[n] = '\0';
  return strtoul(buf, NULL, 16) == 0x10de;
}

static void gpu_env_setup(void) {
  if (!gpu_is_nvidia()) {
    for (int i = 0; default_envp[i]; i++) {
      if (!strncmp(default_envp[i], "__GLX_VENDOR_LIBRARY_NAME=", 26)) {
        for (int j = i; default_envp[j]; j++)
          default_envp[j] = default_envp[j + 1];
        break;
      }
    }
  } else {
    printf("init: GPU NVIDIA, GLX por libGLX_nvidia\n");
  }
  if (!gpu_has_hw_3d())
    return;
  for (int i = 0; default_envp[i]; i++) {
    if (!strncmp(default_envp[i], "LIBGL_ALWAYS_SOFTWARE=", 22)) {
      for (int j = i; default_envp[j]; j++)
        default_envp[j] = default_envp[j + 1];
      printf("init: GPU con 3D por hardware, Mesa elige su driver\n");
      return;
    }
  }
}

// [U5b] aur.session=user:<nombre>: el compositor y sus apps corren como ese
// usuario (instalado). Sin el parametro, todo sigue como root (live).
static struct passwd g_sess_pw;
static char g_sess_buf[512];
static int g_sess_ok;
static int g_sess_bad; // usuario de sesion no valido
static char g_sess_env[10][256];
static char *g_sess_envp[104];

static void write_session_file(const char *name) {
  int fd = open("/run/aurora-session", O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd >= 0) {
    if (write(fd, name, strlen(name)) < 0) {}
    close(fd);
  }
}

// Usuario de sesion pedido en la linea de comandos (aur.session=user:<n>).
static int session_from_cmdline(char *name, size_t cap) {
  char cl[1024];
  int fd = open("/proc/cmdline", O_RDONLY);
  ssize_t n = fd >= 0 ? read(fd, cl, sizeof(cl) - 1) : -1;
  if (fd >= 0)
    close(fd);
  if (n <= 0)
    return 0;
  cl[n] = '\0';
  char *p = strstr(cl, "aur.session=user:");
  if (!p)
    return 0;
  p += 17;
  size_t l = strcspn(p, " \t\r\n");
  if (l == 0 || l >= cap)
    return 0;
  memcpy(name, p, l);
  name[l] = '\0';
  return 1;
}

// Live (ISO): sin aur.session ni pruebas ni instalador, la sesion corre como el
// usuario "aurora" (sin contrasena, en wheel con sudo sin clave) para que las
// apps que se niegan a correr como root (Chromium, Electron...) funcionen.
// aur.session=root en la linea del kernel vuelve a root.
static int live_default_session(char *name, size_t cap) {
  char cl[2048] = "";
  int fd = open("/proc/cmdline", O_RDONLY);
  if (fd >= 0) {
    ssize_t n = read(fd, cl, sizeof(cl) - 1);
    close(fd);
    cl[n > 0 ? n : 0] = 0;
  }
  if (strstr(cl, "aur.session=") || strstr(cl, "aur.mode=installer") ||
      access("/system/boot-tests", F_OK) == 0)
    return 0;
  struct passwd *pw = getpwnam("aurora");
  if (!pw || pw->pw_uid == 0 || strlen(pw->pw_name) >= cap)
    return 0;
  strcpy(name, pw->pw_name);
  return 1;
}

// Antes las apps del escritorio corrian como root: lo que crearon en la casa
// no lo puede tocar su duenio. Se corrige una vez. Sin seguir enlaces, sin
// cruzar montajes y sin tocar ficheros con varios nombres (un enlace duro a
// /etc/shadow no puede acabar siendo del usuario).
// Todo por descriptor (fstat + fchown del mismo fichero abierto): cambiar algo
// por un enlace a mitad del recorrido no sirve. Consume dfd.
static void fix_tree(int dfd, dev_t dev, uid_t uid, gid_t gid, int depth) {
  DIR *d = fdopendir(dfd);
  if (!d) {
    close(dfd);
    return;
  }
  struct dirent *e;
  while ((e = readdir(d))) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
      continue;
    int fd = openat(dirfd(d), e->d_name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (fd < 0)
      continue; // enlaces simbolicos incluidos
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_dev != dev ||
        !(S_ISDIR(st.st_mode) || (S_ISREG(st.st_mode) && st.st_nlink == 1))) {
      close(fd);
      continue;
    }
    if (st.st_uid == 0)
      (void)fchown(fd, uid, gid);
    if (S_ISDIR(st.st_mode) && depth < 32)
      fix_tree(fd, dev, uid, gid, depth + 1);
    else
      close(fd);
  }
  closedir(d);
}
static void fix_home_owner(const struct passwd *pw) {
  if (strncmp(pw->pw_dir, "/home/", 6) && strncmp(pw->pw_dir, "/data/home/", 11))
    return;
  // La marca va fuera de la casa: el usuario no puede hacer que se repita.
  char mark[64];
  snprintf(mark, sizeof(mark), "/data/.aurora-owner2-%u", (unsigned)pw->pw_uid);
  if (access(mark, F_OK) == 0 || access("/data", W_OK) != 0)
    return; // hecho, o sin donde anotarlo (no repetir en cada arranque)
  int fd = open(pw->pw_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  struct stat st;
  if (fd < 0 || fstat(fd, &st) != 0) {
    if (fd >= 0)
      close(fd);
    return;
  }
  if (st.st_uid == 0)
    (void)fchown(fd, pw->pw_uid, pw->pw_gid);
  fix_tree(fd, st.st_dev, pw->pw_uid, pw->pw_gid, 0);
  // Se anota al terminar: un apagado a mitad repite el recorrido.
  int mfd = open(mark, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
  if (mfd >= 0)
    close(mfd);
}

// Las jaulas de Flatpak heredan el entorno, pero el modulo GTK de Aurora vive en otra
// ruta dentro: /opt/aurora/caja, que se les deja ver (selector de archivos y tema). Sin
// ella, que no lo hereden ("Failed to load module"). Hace falta en las dos
// instalaciones: las apps de --user no leen los ajustes del sistema, y los de usuario
// mandan sobre estos. Lo mismo escribe installer/dbus/aurora-dbus. No se tocan unos
// ajustes que ya existan. `base` = directorio de una instalacion.
static void write_flatpak_override(const char *base) {
  char p[320];
  int n = snprintf(p, sizeof(p), "%s/overrides/global", base);
  if (n <= 0 || n >= (int)sizeof(p))
    return;
  for (char *c = p + 1; *c; c++) // mkdir -p
    if (*c == '/') {
      *c = 0;
      (void)mkdir(p, 0755);
      *c = '/';
    }
  int fd = open(p, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
  if (fd < 0)
    return;
#define CAJA "/opt/aurora/caja"
  const char *txt = access(CAJA, F_OK) == 0
                        ? "[Context]\nfilesystems=" CAJA ":ro;\n\n[Environment]\n"
                          "GTK_MODULES=aurora-theme\nGTK_PATH=" CAJA "/gtk\n"
                          "TK_LIBRARY=" CAJA "/tk\nAURORA_PORTAL=" CAJA "/bin/aurora-portal\n"
                        : "[Context]\nunset-environment=GTK_MODULES;GTK_PATH;TK_LIBRARY;\n";
#undef CAJA
  if (write(fd, txt, strlen(txt)) < 0)
    (void)unlink(p);
  close(fd);
}

// Instalacion del sistema y, sin privilegios, la de "flatpak --user".
static void flatpak_env_override(void) {
  write_flatpak_override("/var/lib/flatpak");
  if (!g_sess_ok)
    return;
  pid_t pid = fork();
  if (pid == 0) {
    char base[256];
    if (setgid(g_sess_pw.pw_gid) == 0 && setuid(g_sess_pw.pw_uid) == 0 &&
        snprintf(base, sizeof(base), "%s/.local/share/flatpak",
                 g_sess_pw.pw_dir) < (int)sizeof(base))
      write_flatpak_override(base);
    _exit(0);
  }
  if (pid > 0)
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
      ;
}

static void session_init(const char *name) {
  g_sess_ok = 0;
  g_sess_bad = 0;
  if (!name || !*name || !strcmp(name, "root")) {
    write_session_file("root");
    return;
  }
  struct passwd *res = NULL;
  if (getpwnam_r(name, &g_sess_pw, g_sess_buf, sizeof(g_sess_buf), &res) != 0 ||
      !res || res->pw_uid == 0) {
    // No es una sesion root elegida: se anota el nombre tal cual (aurora-run no
    // abrira nada como root) y no se lanza la terminal. Se elige otro usuario
    // en la pantalla de acceso.
    fprintf(stderr, "init: sesion '%s': usuario no valido, no abro nada como root\n", name);
    g_sess_bad = 1;
    write_session_file(name);
    return;
  }
  g_sess_ok = 1;
  // Entorno de la sesion: igual que default_envp con HOME/USER/XDG propios.
  snprintf(g_sess_env[0], 160, "XDG_RUNTIME_DIR=/run/user/%u", res->pw_uid);
  snprintf(g_sess_env[1], 160, "HOME=%s", res->pw_dir);
  snprintf(g_sess_env[2], 160, "USER=%s", res->pw_name);
  snprintf(g_sess_env[3], 160, "LOGNAME=%s", res->pw_name);
  // XDG_DATA_HOME va en tmpfs: las apps de "flatpak --user" en la casa, para que duren.
  snprintf(g_sess_env[4], 160, "FLATPAK_USER_DIR=%s/.local/share/flatpak", res->pw_dir);
  int j = 0;
  for (int i = 0; default_envp[i] && j < 89; i++) {
    const char *e = default_envp[i];
    if (!strncmp(e, "XDG_RUNTIME_DIR=", 16) || !strncmp(e, "HOME=", 5) ||
        !strncmp(e, "USER=", 5) || !strncmp(e, "LOGNAME=", 8) ||
        !strncmp(e, "XDG_CONFIG_HOME=", 16) || !strncmp(e, "XDG_DATA_HOME=", 14) ||
        !strncmp(e, "XDG_CACHE_HOME=", 15) ||
        !strncmp(e, "DBUS_SESSION_BUS_ADDRESS=", 25) ||
        !strncmp(e, "XDG_DATA_DIRS=", 14))
      continue;
    g_sess_envp[j++] = default_envp[i];
  }
  // Ajustes y datos de las apps en la casa del usuario (duran tras reiniciar).
  snprintf(g_sess_env[5], 160, "XDG_CONFIG_HOME=%s/.config", res->pw_dir);
  snprintf(g_sess_env[6], 160, "XDG_DATA_HOME=%s/.local/share", res->pw_dir);
  snprintf(g_sess_env[7], 160, "XDG_CACHE_HOME=%s/.cache", res->pw_dir);
  snprintf(g_sess_env[8], 160, "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/%u/bus",
           res->pw_uid);
  // Las apps de "flatpak --user" publican sus lanzadores e iconos en la casa.
  snprintf(g_sess_env[9], sizeof(g_sess_env[9]),
           "XDG_DATA_DIRS=%s/.local/share/flatpak/exports/share:"
           "/var/lib/flatpak/exports/share:/usr/local/share:/usr/share",
           res->pw_dir);
  for (int i = 0; i < 10; i++)
    g_sess_envp[j++] = g_sess_env[i];
  g_sess_envp[j] = NULL;

  // Directorios de la sesion (los crea root antes de bajar privilegios).
  char rt[64];
  snprintf(rt, sizeof(rt), "/run/user/%u", res->pw_uid);
  mkdir(rt, 0700);
  chown(rt, res->pw_uid, res->pw_gid);
  static const char *const own[] = {"/tmp/.config", "/tmp/.config/gtk-4.0",
                                    "/tmp/.cache", "/tmp/.local",
                                    "/tmp/.local/share", NULL};
  for (int i = 0; own[i]; i++) {
    mkdir(own[i], 0755);
    chown(own[i], res->pw_uid, res->pw_gid);
  }
  // Carpetas del usuario (Descargas, Documentos...): GTK, Firefox y Wine leen
  // $XDG_CONFIG_HOME (/tmp/.config) /user-dirs.dirs; apunta al de la casa.
  {
    char uf[300];
    snprintf(uf, sizeof(uf), "%s/.config/user-dirs.dirs", res->pw_dir);
    unlink("/tmp/.config/user-dirs.dirs");
    if (access(uf, R_OK) == 0)
      (void)symlink(uf, "/tmp/.config/user-dirs.dirs");
  }
  if (!strncmp(res->pw_dir, "/tmp/", 5)) { // HOME del live: en tmpfs
    mkdir(res->pw_dir, 0700);
    chown(res->pw_dir, res->pw_uid, res->pw_gid);
  }
  write_session_file(res->pw_name);
  printf("init: sesion de usuario %s (uid %u)\n", res->pw_name, res->pw_uid);
}

static char **session_envp(void) { return g_sess_ok ? g_sess_envp : default_envp; }

// aur.mode=installer (ISO instaladora): en lugar del terminal se lanza la app
// grafica del instalador a pantalla completa y no se arranca el servidor Wayland.
static const char *g_term_path = TERMINAL_PATH;
static int g_installer_mode;

static void detect_installer_mode(void) {
  char cl[2048] = "";
  int fd = open("/proc/cmdline", O_RDONLY);
  if (fd >= 0) {
    ssize_t n = read(fd, cl, sizeof(cl) - 1);
    close(fd);
    cl[n > 0 ? n : 0] = 0;
  }
  if (strstr(cl, "aur.mode=installer") && access("/usr/bin/aurora-installer", X_OK) == 0) {
    g_installer_mode = 1;
    g_term_path = "/usr/bin/aurora-installer";
  }
}

// Paquetes pendientes del instalador (/usr/lib/aurora-apt/firstboot-packages):
// se instalan con APT en cuanto haya red, reintentando en segundo plano.
static void run_firstboot_packages(void) {
  if (access("/usr/lib/aurora-apt/firstboot-packages", R_OK) != 0 ||
      access("/usr/bin/aurora-pkg", X_OK) != 0)
    return;
  pid_t pid = fork();
  if (pid == 0) {
    char *argv[] = {"bash", "-c",
                    "f=0; for i in $(seq 1 60); do "
                    "if aurora-pkg check >/dev/null 2>&1; then "
                    "aurora-pkg install $(cat /usr/lib/aurora-apt/firstboot-packages) "
                    "&& rm -f /usr/lib/aurora-apt/firstboot-packages && exit 0; "
                    "f=$((f+1)); [ $f -ge 3 ] && exit 1; fi; "  /* con red pero apt falla: no es cuestion de esperar */
                    "sleep 20; done",
                    NULL};
    int fd = open("/dev/kmsg", O_WRONLY);
    if (fd >= 0) {
      dup2(fd, 1);
      dup2(fd, 2);
    }
    execve("/bin/bash", argv, default_envp);
    _exit(127);
  }
}

static pid_t spawn_terminal(void) {
  pid_t pid = fork();
  if (pid < 0) {
    perror("init: fork");
    return -1;
  }
  if (pid == 0) {
    char *argv[] = {(char *)g_term_path, NULL};
    if (g_sess_bad && !g_installer_mode)
      _exit(0); // salida limpia: init no la relanza
    if (g_sess_ok && !g_installer_mode &&
        (initgroups(g_sess_pw.pw_name, g_sess_pw.pw_gid) != 0 ||
         setgid(g_sess_pw.pw_gid) != 0 || setuid(g_sess_pw.pw_uid) != 0))
      _exit(127);
    execve(g_term_path, argv, session_envp());
    perror("init: execve terminal");
    _exit(127);
  }
  return pid;
}

// Pantalla de bloqueo / inicio de sesion (root, siempre al arrancar). No bloquea
// nada: el escritorio se sigue cargando por detras mientras se ve. aur.lock=0
// la desactiva.
#define LOCK_PATH "/usr/bin/bloqueo"
static int lock_wanted(void) {
  char cl[2048] = "";
  int fd = open("/proc/cmdline", O_RDONLY);
  if (fd >= 0) {
    ssize_t n = read(fd, cl, sizeof(cl) - 1);
    close(fd);
    cl[n > 0 ? n : 0] = 0;
  }
  return !strstr(cl, "aur.lock=0") && access(LOCK_PATH, X_OK) == 0;
}

// Precarga: mientras se ve el bloqueo se leen las apps y bibliotecas del
// escritorio para que la cache de bloques las tenga (el medio puede ser una ISO
// fria: cada fallo de pagina costaba decenas de ms). Hijo con prioridad minima;
// aur.preload=0 lo desactiva. Tope de 384 MiB en total.
static long long g_preload_max = 12 << 20; // tamano maximo por fichero

static void preload_file(const char *path, long long *budget) {
  static char buf[1 << 20];
  struct stat st;
  if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > g_preload_max ||
      st.st_size > *budget)
    return;
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return;
  while (read(fd, buf, sizeof(buf)) > 0)
    ;
  close(fd);
  *budget -= st.st_size;
}

static void preload_dir(const char *dir, long long *budget) {
  DIR *d = opendir(dir);
  if (!d)
    return;
  struct dirent *e;
  while ((e = readdir(d)) && *budget > 0) {
    if (!strstr(e->d_name, ".so"))
      continue;
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
    preload_file(p, budget);
  }
  closedir(d);
}

static void spawn_preload(void) {
  char cl[2048] = "";
  int fd = open("/proc/cmdline", O_RDONLY);
  if (fd >= 0) {
    ssize_t n = read(fd, cl, sizeof(cl) - 1);
    close(fd);
    cl[n > 0 ? n : 0] = 0;
  }
  if (strstr(cl, "aur.preload=0"))
    return;
  if (fork() != 0)
    return;
  nice(19);
  // Solo con el disco libre (IOPRIO_CLASS_IDLE): en un disco duro la precarga le
  // quitaba el sitio a lo que el usuario abria en los primeros 45 s.
  syscall(SYS_ioprio_set, 1, 0, 3 << 13);
  // La cache de bloques es un cuarto de la RAM, hasta 512 MiB (bc_autosize). Pasar
  // de ahi seria echar lo primero que se leyo: como mucho, tres cuartos.
  long long budget = 384LL << 20;
  struct sysinfo si;
  if (sysinfo(&si) == 0) {
    long long lim = (long long)si.totalram * si.mem_unit / 4 * 3 / 4;
    if (lim < budget)
      budget = lim;
  }
  static const char *bins[] = {
      "/usr/bin/aurora-wayland", "/usr/bin/Xwayland", "/usr/bin/xkbcomp",
      "/usr/bin/terminal", "/usr/bin/bash", "/bin/sh", "/usr/bin/ls",
      "/usr/bin/aplicaciones", "/usr/bin/archivos", "/usr/bin/notas",
      "/usr/bin/configuracion", "/usr/bin/calculadora", "/usr/bin/imagenes",
      "/usr/bin/monitor", NULL};
  for (int i = 0; bins[i]; i++)
    preload_file(bins[i], &budget);
  // Firefox: libxul (~190 MB) y omni.ja; sin esto el primer arranque lee todo del
  // disco por fallos de pagina (10-15 s en el sistema instalado). Antes que Wine y
  // el resto de bibliotecas: es lo que mas tarda en abrirse.
  if (access("/usr/lib/firefox/libxul.so", R_OK) == 0) {
    g_preload_max = 256 << 20;
    static const char *ff[] = {
        "/usr/lib/firefox/libxul.so", "/usr/lib/firefox/firefox-bin",
        "/usr/lib/firefox/omni.ja", "/usr/lib/firefox/browser/omni.ja",
        "/usr/lib/firefox/libmozsandbox.so", "/usr/lib/firefox/libmozgtk.so",
        "/usr/lib/firefox/libnss3.so", "/usr/lib/firefox/libmozsqlite3.so",
        "/usr/lib/firefox/libnspr4.so", "/usr/lib/firefox/liblgpllibs.so", NULL};
    for (int i = 0; ff[i]; i++)
      preload_file(ff[i], &budget);
    g_preload_max = 12 << 20;
  }
  // Wine: lo que cargan su escritorio (explorer) y una app sencilla. Desde un
  // pendrive cada fallo de pagina cuesta ~20 ms y abrir la primera app de
  // Wine tardaba minutos (Portege, 2026-12-03). Mesa por software (Wine va
  // por llvmpipe salvo con glamor) entra con un tope mayor.
  if (access("/usr/bin/wineserver", X_OK) == 0) {
    static const char *wine_unix[] = {
        "/usr/bin/wine", "/usr/bin/wineserver", "/usr/bin/aurora-wine",
        "/usr/lib/wine/x86_64-unix/wine-preloader", "/usr/lib/wine/x86_64-unix/wine",
        "/usr/lib/wine/x86_64-unix/ntdll.so", "/usr/lib/wine/x86_64-unix/win32u.so",
        "/usr/lib/wine/x86_64-unix/winex11.so", "/usr/lib/wine/x86_64-unix/ws2_32.so",
        "/usr/lib/wine/x86_64-unix/dnsapi.so", "/usr/lib/wine/x86_64-unix/nsiproxy.so",
        "/usr/lib/wine/x86_64-unix/winevulkan.so", "/usr/lib/wine/x86_64-unix/opengl32.so",
        "/usr/lib/wine/x86_64-unix/crypt32.so", "/usr/lib/wine/x86_64-unix/dwrite.so",
        "/usr/lib/wine/x86_64-unix/mountmgr.so", "/usr/lib/wine/x86_64-unix/winebus.so",
        "/usr/lib/wine/x86_64-unix/wineusb.so", "/usr/lib/wine/x86_64-unix/winebth.so",
        "/usr/lib/wine/x86_64-unix/secur32.so",
        NULL};
    static const char *wine_win[] = {
        "ntdll.dll", "kernel32.dll", "kernelbase.dll", "ucrtbase.dll", "msvcrt.dll",
        "user32.dll", "win32u.dll", "gdi32.dll", "advapi32.dll", "sechost.dll",
        "rpcrt4.dll", "cryptbase.dll", "combase.dll", "ole32.dll", "oleaut32.dll",
        "shell32.dll", "shlwapi.dll", "shcore.dll", "comctl32.dll", "comdlg32.dll",
        "uxtheme.dll", "imm32.dll", "explorer.exe", "start.exe", "services.exe",
        "winedevice.exe", "plugplay.exe", "rpcss.exe", "svchost.exe", "conhost.exe",
        "wineboot.exe", "rundll32.exe", "notepad.exe", "winex11.drv", "setupapi.dll",
        "cfgmgr32.dll", "ws2_32.dll", "iphlpapi.dll", "nsi.dll", "dnsapi.dll",
        "nsiproxy.sys", "ntoskrnl.exe", "userenv.dll", "version.dll", "mpr.dll",
        "wininet.dll", "msctf.dll", "dwmapi.dll", "opengl32.dll", "winevulkan.dll",
        "coml2.dll", "bcrypt.dll", "crypt32.dll", "dwrite.dll", "propsys.dll",
        "windowscodecs.dll", "netapi32.dll", "wevtsvc.dll", NULL};
    for (int i = 0; wine_unix[i]; i++)
      preload_file(wine_unix[i], &budget);
    for (int i = 0; wine_win[i]; i++) {
      char p[256];
      snprintf(p, sizeof(p), "/usr/lib/wine/x86_64-windows/%s", wine_win[i]);
      preload_file(p, &budget);
    }
    g_preload_max = 64 << 20;
    DIR *d = opendir("/usr/lib/x86_64-linux-gnu");
    struct dirent *e;
    while (d && (e = readdir(d)))
      if (!strncmp(e->d_name, "libgallium", 10)) {
        char p[512];
        snprintf(p, sizeof(p), "/usr/lib/x86_64-linux-gnu/%s", e->d_name);
        preload_file(p, &budget);
      }
    if (d)
      closedir(d);
    g_preload_max = 12 << 20;
  }
  preload_dir("/lib/x86_64-linux-gnu", &budget);
  preload_dir("/usr/lib/x86_64-linux-gnu", &budget);
  _exit(0);
}

static pid_t spawn_lock(void) {
  pid_t pid = fork();
  if (pid < 0)
    return -1;
  if (pid == 0) {
    int fd = open("/dev/kmsg", O_WRONLY);
    if (fd >= 0) {
      dup2(fd, 1);
      dup2(fd, 2);
    }
    char *argv[] = {LOCK_PATH, NULL};
    execve(LOCK_PATH, argv, default_envp);
    _exit(127);
  }
  return pid;
}

// Servidor Wayland nativo: cada ventana Wayland es una ventana de Aurora.
static pid_t spawn_wayland(void) {
  // Usuario de sesion no valido: como root abriria como root lo anclado al Dock.
  // Sin proceso hijo, init tampoco lo relanza.
  if (g_sess_bad && !g_installer_mode)
    return -1;
  pid_t pid = fork();
  if (pid < 0) {
    perror("init: fork");
    return -1;
  }
  if (pid == 0) {
    if (access(WAYLAND_PATH, X_OK) != 0)
      _exit(127);
    // Su salida es solo diagnostico: a /dev/kmsg (serie), no a una tty.
    int fd = open("/dev/kmsg", O_WRONLY);
    if (fd >= 0) {
      dup2(fd, 1);
      dup2(fd, 2);
      if (fd > 2)
        close(fd);
    }
    char *argv[] = {(char *)WAYLAND_PATH, NULL};
    if (g_sess_ok) {
      // [U5b] compositor sin root; los nodos /dev dan acceso por grupo.
      if (initgroups(g_sess_pw.pw_name, g_sess_pw.pw_gid) != 0 ||
          setgid(g_sess_pw.pw_gid) != 0 || setuid(g_sess_pw.pw_uid) != 0) {
        fprintf(stderr, "init: no pude bajar privilegios del compositor\n");
        _exit(127);
      }
    }
    execve(WAYLAND_PATH, argv, session_envp());
    _exit(127);
  }
  return pid;
}

// Si existe /etc/fstab con entradas, monta lo que falte (mount -a). El /data
// de arranque lo monta el kernel; mount -a salta lo ya montado. Sin fstab o con
// error no pasa nada: solo se deja constancia en /dev/kmsg.
static void run_fstab(void) {
  if (access("/etc/fstab", R_OK) != 0 || access("/usr/bin/mount", X_OK) != 0)
    return;
  // Los discos aparecen despues (los drivers de usuario arrancan en paralelo):
  // se reintenta en segundo plano hasta ~60 s. mount -a salta lo ya montado.
  pid_t pid = fork();
  if (pid == 0) {
    char *argv[] = {"sh", "-c",
                    "for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 "
                    "21 22 23 24 25 26 27 28 29 30; do "
                    "/usr/bin/mount -a > /dev/null 2>&1 && exit 0; sleep 2; done; "
                    "/usr/bin/mount -a > /dev/kmsg 2>&1",
                    NULL};
    execve("/bin/bash", argv, default_envp);
    _exit(127);
  }
}

// Paso a disco de la raiz viva: si /data es escribible, los cambios de la raiz (que
// viven en RAM) se expulsan a un fichero de /data al agotarse la memoria libre.
static void run_cowspill(void) {
  if (access("/proc/sys/vm/cow_spill", W_OK) != 0 || access("/data", W_OK) != 0)
    return;
  int fd = open("/proc/sys/vm/cow_spill", O_WRONLY);
  if (fd < 0)
    return;
  static const char path[] = "/data/.aurora-cow-spill";
  if (write(fd, path, sizeof(path) - 1) < 0) {
    // sin /data util (ro, sin sitio...): la raiz sigue solo en RAM
  }
  close(fd);
}

// ---------------------------------------------------------------------------
// Supervisor de servicios: arranca demonios de fondo y los relanza si mueren
// (con espera creciente y tope), en vez de lanzarlos una vez y olvidarlos.
// ---------------------------------------------------------------------------
struct svc {
  const char *bin;     // ejecutable que debe existir
  const char *cmd;     // linea para sh -c
  pid_t pid;           // 0 = parado
  int fails;           // salidas seguidas sin aguantar 60 s
  time_t started;
  time_t retry_at;     // 0 = sin reintento pendiente
  const char *need;    // paquete opcional: se arranca cuando aparezca este fichero
  int started_once;
  int session;         // corre como el usuario de la sesion y con su entorno
};
static struct svc g_svcs[] = {
    // Servicio Bluetooth: espera a /dev/hci0 y reconecta teclados/ratones emparejados.
    {"/usr/bin/aurora-bt", "exec /usr/bin/aurora-bt daemon > /dev/kmsg 2>&1", 0, 0, 0, 0},
    // Servicio Wi-Fi: reconecta a las redes guardadas (/data/aurora-wifi/known).
    {"/usr/bin/aurora-wifi", "exec /usr/bin/aurora-wifi daemon > /dev/kmsg 2>&1", 0, 0, 0, 0},
    // Iconos del escritorio (~/Escritorio): capa bajo las ventanas.
    {"/usr/bin/escritorio", "exec /usr/bin/escritorio > /dev/kmsg 2>&1", 0, 0, 0, 0},
    // Bus de sistema D-Bus (Flatpak, polkit...). Puede instalarse con apt sin reiniciar.
    {"/usr/sbin/aurora-dbus",
     "exec /usr/sbin/aurora-dbus > /dev/kmsg 2>&1",
     0, 0, 0, 0,
     "/usr/bin/dbus-daemon", 0},
    // Bus de sesion (no hay systemd --user): apps de GNOME, Flatpak y portales
    // lo buscan en $XDG_RUNTIME_DIR/bus. Lo que el active hereda la sesion.
    {"/usr/bin/dbus-daemon",
     "exec /usr/bin/dbus-daemon --session --address=unix:path=$XDG_RUNTIME_DIR/bus"
     " --nofork --nopidfile",
     0, 0, 0, 0, "/usr/bin/dbus-daemon", 0, 1},
};
#define SVC_N ((int)(sizeof(g_svcs) / sizeof(g_svcs[0])))

static void svc_start(struct svc *v) {
  v->retry_at = 0;
  if (access(v->bin, X_OK) != 0 || (v->need && access(v->need, X_OK) != 0))
    return;
  v->started_once = 1;
  if (v->session) {
    char dir[64], sock[80];
    unsigned uid = g_sess_ok ? (unsigned)g_sess_pw.pw_uid : 0;
    snprintf(dir, sizeof(dir), "/run/user/%u", uid);
    snprintf(sock, sizeof(sock), "%s/bus", dir);
    mkdir(dir, 0700);
    unlink(sock); // el de un bus muerto
  }
  pid_t pid = fork();
  if (pid == 0) {
    char *argv[] = {"sh", "-c", (char *)v->cmd, NULL};
    if (v->session) {
      int k = open("/dev/kmsg", O_WRONLY); // antes de perder privilegios
      if (k >= 0) {
        dup2(k, 1);
        dup2(k, 2);
        if (k > 2)
          close(k);
      }
      setsid();
      if (g_sess_ok &&
          (initgroups(g_sess_pw.pw_name, g_sess_pw.pw_gid) != 0 ||
           setgid(g_sess_pw.pw_gid) != 0 || setuid(g_sess_pw.pw_uid) != 0))
        _exit(127);
    }
    execve("/bin/bash", argv, v->session ? session_envp() : default_envp);
    _exit(127);
  }
  if (pid > 0) {
    v->pid = pid;
    v->started = time(NULL);
  }
}

// [SEC S6] Carga las reglas del cortafuegos (guardadas o recomendadas).
static void run_firewall(void) {
  if (access("/usr/bin/aurora-fw", X_OK) != 0)
    return;
  pid_t pid = fork();
  if (pid == 0) {
    char *argv[] = {"sh", "-c", "exec /usr/bin/aurora-fw apply > /dev/kmsg 2>&1", NULL};
    execve("/bin/bash", argv, default_envp);
    _exit(127);
  }
}

// Llamar tras reapear `pid`: si era un servicio, programa su relanzamiento.
static int svc_reaped(pid_t pid) {
  for (int i = 0; i < SVC_N; i++) {
    struct svc *v = &g_svcs[i];
    if (v->pid != pid || pid <= 0)
      continue;
    time_t now = time(NULL);
    v->pid = 0;
    v->fails = (now - v->started >= 60) ? 1 : v->fails + 1;
    if (v->fails > 12) {
      fprintf(stderr, "init: %s cae una y otra vez; no se relanza mas\n", v->bin);
      return 1;
    }
    int wait_s = v->fails * 2;
    if (wait_s > 30)
      wait_s = 30;
    v->retry_at = now + wait_s;
    fprintf(stderr, "init: %s termino; se relanza en %d s\n", v->bin, wait_s);
    return 1;
  }
  return 0;
}

static void svc_tick(void) {
  time_t now = time(NULL);
  static time_t looked;
  for (int i = 0; i < SVC_N; i++) {
    struct svc *v = &g_svcs[i];
    if (v->pid == 0 && v->retry_at && now >= v->retry_at)
      svc_start(v);
    else if (v->need && !v->started_once && now >= looked + 3)
      svc_start(v); // recien instalado
  }
  if (now >= looked + 3)
    looked = now;
}

static void run_bluetooth(void) { svc_start(&g_svcs[0]); }
static void run_wifi(void) { svc_start(&g_svcs[1]); }
static void run_escritorio(void) { svc_start(&g_svcs[2]); }
static void run_dbus(void) { svc_start(&g_svcs[3]); }
// Al arrancar y en cada cambio de usuario: el bus es de la sesion actual.
static void run_session_bus(void) {
  struct svc *v = &g_svcs[4];
  if (v->pid > 0) {
    kill(v->pid, SIGTERM);
    waitpid(v->pid, NULL, 0);
  }
  v->pid = 0;
  v->fails = 0;
  v->retry_at = 0;
  v->started_once = 0;
  svc_start(v);
}

// aurora-update U1/U3: daemon = boot-check + comprobacion periodica. Tras un arranque de prueba confirma el slot (o, si el cargador
// volvio al slot anterior, restaura la raiz). Va en segundo plano y espera por dentro.
static void run_update_bootcheck(void) {
  if (access("/usr/sbin/aurora-update", X_OK) != 0)
    return;
  pid_t pid = fork();
  if (pid == 0) {
    setsid();
    char *argv[] = {"sh", "-c", "exec /usr/sbin/aurora-update daemon > /dev/kmsg 2>&1", NULL};
    execve("/bin/bash", argv, default_envp);
    _exit(127);
  }
}

// E7.4: repara AURORADATA si el kernel la monto en solo lectura por estar sucia.
static void run_autofsck(void) {
  if (access("/usr/sbin/aurora-fsck", X_OK) != 0)
    return;
  pid_t pid = fork();
  if (pid == 0) {
    char *argv[] = {"sh", "-c",
                    "for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do "
                    "ls /dev/sd? /dev/nvme?n? /dev/vd? > /dev/null 2>&1 && break; "
                    "sleep 2; done; sleep 5; "
                    "/usr/sbin/aurora-fsck > /dev/kmsg 2>&1",
                    NULL};
    execve("/bin/bash", argv, default_envp);
    _exit(127);
  }
}

// Si existe /system/boot-tests, ejecuta cada linea con sh y manda su salida a
// /dev/kmsg (serie). Sirve para tests automaticos en QEMU sin teclado.
static void run_boot_tests(void) {
  FILE *f = fopen("/system/boot-tests", "r");
  if (!f)
    return;
  char line[256];
  while (fgets(line, sizeof(line), f)) {
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
      line[--n] = 0;
    if (!n || line[0] == '#')
      continue;
    char cmd[320];
    snprintf(cmd, sizeof(cmd), "{ %s; } > /dev/kmsg 2>&1", line);
    pid_t pid = fork();
    if (pid == 0) {
      char *argv[] = {"bash", "-c", cmd, NULL};
      execve("/bin/bash", argv, default_envp);
      _exit(127);
    }
    if (pid > 0) {
      // Una senal (p. ej. SIGCHLD de run_fstab) no debe solapar las lineas.
      while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
        ;
    }
  }
  fclose(f);
}

// libadwaita ignora GTK_THEME y solo lee $XDG_CONFIG_HOME/gtk-4.0/gtk.css (que
// vive en tmpfs): se enlaza el gtk.css de Aurora para que las apps GTK4 se vean
// con su paleta.
static void setup_gtk4_config(void) {
  mkdir("/tmp/.config", 0755);
  mkdir("/tmp/.config/gtk-4.0", 0755);
  if (symlink("/usr/share/aurora/xdg/gtk-4.0/gtk.css",
              "/tmp/.config/gtk-4.0/gtk.css") < 0 &&
      errno != EEXIST)
    perror("init: gtk-4.0/gtk.css");
}

// ---- [U7.4] cambio de usuario: reinicio de sesion --------------------------
static volatile sig_atomic_t g_switch;

static int pid_ppid_uid(int pid, int *ppid, long *uid) {
  char path[48], buf[1024];
  snprintf(path, sizeof(path), "/proc/%d/status", pid);
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return -1;
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0)
    return -1;
  buf[n] = '\0';
  char *pp = strstr(buf, "PPid:");
  char *up = strstr(buf, "Uid:");
  if (!pp || !up)
    return -1;
  *ppid = atoi(pp + 5);
  *uid = atol(up + 4);
  return 0;
}

// Mata la sesion actual: descendientes del terminal y del compositor y, si la
// sesion no es root, todo lo que corra con ese uid (nunca los .aur de root).
static void kill_session(pid_t term, pid_t wl) {
  static int pids[1024], ppids[1024];
  static long uids[1024];
  int cnt = 0;
  for (int round = 0; round < 2; round++) {
    cnt = 0;
    DIR *d = opendir("/proc");
    struct dirent *de;
    while (d && (de = readdir(d)) && cnt < 1024) {
      int pid = atoi(de->d_name);
      if (pid <= 1)
        continue;
      int pp;
      long u;
      if (pid_ppid_uid(pid, &pp, &u) == 0) {
        pids[cnt] = pid;
        ppids[cnt] = pp;
        uids[cnt] = u;
        cnt++;
      }
    }
    if (d)
      closedir(d);
    // marcar descendientes de term/wl
    static char mark[1024];
    memset(mark, 0, sizeof(mark));
    for (int i = 0; i < cnt; i++)
      if (pids[i] == term || pids[i] == wl)
        mark[i] = 1;
    for (int pass = 0; pass < 8; pass++)
      for (int i = 0; i < cnt; i++)
        if (!mark[i])
          for (int j = 0; j < cnt; j++)
            if (mark[j] && ppids[i] == pids[j]) {
              mark[i] = 1;
              break;
            }
    for (int i = 0; i < cnt; i++) {
      int hit = mark[i] || (g_sess_ok && uids[i] == (long)g_sess_pw.pw_uid);
      if (hit)
        kill(pids[i], round == 0 ? SIGTERM : SIGKILL);
    }
    if (round == 0) {
      for (int w = 0; w < 20; w++) {
        usleep(100000);
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
      }
    }
  }
  while (waitpid(-1, NULL, WNOHANG) > 0) {}
}

static void read_switch_request(char *name, size_t cap) {
  name[0] = '\0';
  int fd = open("/run/aurora-session-request", O_RDONLY);
  if (fd < 0)
    return;
  ssize_t n = read(fd, name, cap - 1);
  close(fd);
  if (n <= 0) { // peticion a medio escribir: se reintenta en la proxima vuelta
    name[0] = '\0';
    return;
  }
  unlink("/run/aurora-session-request");
  name[n] = '\0';
  name[strcspn(name, "\r\n ")] = '\0';
}

int main(void) {
  // fusermount (Flatpak, AppImage), mount y df leen /etc/mtab. La raiz real no
  // lo trae y aurora-update no lo pondria en un sistema ya instalado.
  (void)symlink("/proc/self/mounts", "/etc/mtab");
  // fontconfig lee /etc/fonts/fonts.conf. Puesto ahi y no con FONTCONFIG_FILE:
  // la variable se heredaba dentro de Flatpak, donde esa ruta no existe.
  (void)mkdir("/etc/fonts", 0755);
  (void)symlink("/usr/share/fontconfig/fonts.conf", "/etc/fonts/fonts.conf");
  setup_gtk4_config();
  gpu_env_setup();
  {
    char sname[64];
    session_init((session_from_cmdline(sname, sizeof(sname)) ||
                  live_default_session(sname, sizeof(sname))) ? sname : NULL);
  }
  // En modo de pruebas (boot-tests) cada test arranca su propio servidor.
  detect_installer_mode();
  int testing = access("/system/boot-tests", F_OK) == 0 && !g_sess_ok;
  if (g_installer_mode)
    testing = 1; // sin Wayland ni pruebas: solo el instalador
  // El bloqueo va el primero: el kernel tiene el escritorio tapado (cortina) hasta
  // que su ventana existe, y fsck/fstab tardan; si no hay bloqueo se baja la cortina.
  pid_t lck = (!testing && lock_wanted()) ? spawn_lock() : -1;
  int lck_restarts = 0;
  if (lck < 0)
    syscall(0x1000 + 0x7B); // ASYS_LOCK_RELEASE
  else {
    // Lo pesado (fstab, servicios, precarga, Wayland, terminal) espera a que el
    // bloqueo pinte su primer fotograma (hasta 6 s): antes todo arrancaba a la
    // vez, el disco no daba abasto y la pantalla se quedaba en el fondo vacio
    // varios segundos (Portege, 2026-12-26).
    for (int i = 0; i < 120 && access("/run/aurora-lock-ready", F_OK) != 0; i++)
      usleep(50000);
  }
  // Recorre toda la casa (solo la primera vez): con el bloqueo ya en pantalla.
  if (g_sess_ok)
    fix_home_owner(&g_sess_pw);
  flatpak_env_override();
  run_fstab();
  run_cowspill();
  if (!testing)
    run_firewall();
  run_bluetooth();
  run_wifi();
  run_escritorio();
  run_dbus();
  run_session_bus();
  if (!testing)
    run_firstboot_packages();
  if (!testing)
    run_autofsck();
  if (!testing)
    run_update_bootcheck();
  run_boot_tests();
  if (!testing)
    spawn_preload();
  pid_t term = spawn_terminal();
  pid_t wl = testing ? -1 : spawn_wayland();
  int wl_restarts = 0;

  for (;;) {
    int status = 0;
    svc_tick();
    // Sondeo (no bloqueante): ademas de reapear hijos, vigila la peticion de
    // cambio de sesion que deja aurora-switch en /run (una senal a PID 1 no es
    // fiable aqui: el kernel la trata con la accion por defecto).
    pid_t pid = waitpid(-1, &status, WNOHANG);
    {
      static struct timespec last;
      struct timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      long gap = (now.tv_sec - last.tv_sec) * 1000 + (now.tv_nsec - last.tv_nsec) / 1000000;
      if (last.tv_sec && gap > 2000)
        fprintf(stderr, "init: bucle detenido %ld ms\n", gap);
      last = now;
    }
    if (pid == 0) {
      if (access("/run/aurora-session-request", F_OK) == 0)
        g_switch = 1;
      else {
        usleep(200000);
        continue;
      }
      pid = -1;
      errno = EINTR;
    }

    if (g_switch) {
      g_switch = 0;
      char want[64];
      read_switch_request(want, sizeof(want));
      if (want[0]) {
        fprintf(stderr, "init: cambio de sesion a '%s'\n", want);
        kill_session(term, wl);
        term = -1;
        wl = -1;
        session_init(want);
        if (g_sess_ok)
          fix_home_owner(&g_sess_pw);
        run_session_bus();
        wl_restarts = 0;
        term = spawn_terminal();
        wl = testing ? -1 : spawn_wayland();
      }
      if (pid < 0)
        continue;
    }
    if (pid < 0) {
      if (errno == EINTR)
        continue;
      if (errno == ECHILD) {
        sleep(1);
        continue;
      }
      perror("init: waitpid");
      sleep(1);
      continue;
    }

    if (pid == lck) {
      lck = -1;
      if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0) && lck_restarts++ < 3)
        lck = spawn_lock();
      if (lck < 0)
        syscall(0x1000 + 0x7B); // sin bloqueo: que no quede la cortina
    } else if (pid == wl) {
      // El servidor Wayland nunca debe morir; si cae, se relanza (con tope).
      fprintf(stderr, "init: aurora-wayland termino (status=0x%x)\n", status);
      wl = -1;
      if (wl_restarts++ < 5) {
        sleep(RESPAWN_DELAY_SEC);
        wl = spawn_wayland();
      }
    } else if (pid == term) {
      // Decidir si respawnear:
      //
      //   Salida limpia (exit 0): el usuario cerró la ventana.
      //     No respawnear. El sistema sigue vivo, idle.
      //
      //   Salida con código != 0: crash del terminal.
      //     Respawnear, para que el usuario recupere el shell.
      //
      //   Muerto por señal: algo lo mató desde fuera (kill -9
      //   desde otra app, OOM, etc.). Tratamos como crash.
      if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        fprintf(stderr,
                "init: terminal closed cleanly, staying alive as reaper\n");
        term = -1;
      } else {
        fprintf(stderr,
                "init: terminal died abnormally (status=0x%x), respawning\n",
                status);
        sleep(RESPAWN_DELAY_SEC);
        term = spawn_terminal();
      }
    }
    else
      svc_reaped(pid);
    // huérfanos reapeados por el kernel: nada más que hacer.
  }
}