// user/glibc/apps/tienda/main.c
//
// Tienda de Aurora: descarga e instala apps con un clic, y es la ventana que se
// ve al hacer doble clic en un paquete.
//
//   tienda                      la tienda (catálogo, búsqueda, instalar/quitar)
//   tienda --paquete FICHERO    paquete .deb: muestra cuál es y lo instala solo
//   tienda --ejecutar FICHERO   .AppImage u otro ejecutable: lo abre con ventana
//   tienda --instalar PAQUETE   instala un paquete del repositorio y sale
//
// La instalación la hace `aurora-pkg` (apt de Ubuntu 24.04); la tienda lee su
// salida para mostrar el avance.

#define syscall aurora_syscall
#define puts aurora_puts_userlib
#define printf aurora_printf_userlib

#include "../../../lib/env.h"
#include "../../../lib/file.h"
#include "../../../lib/font_system.h"
#include "../../../lib/malloc.h"
#include "../../../lib/process.h"
#include "../../../lib/string.h"
#include "../../../syscall.h"
#include <stdlib.h>

#undef puts
#undef printf
#include <stdio.h>
#include <time.h>
#include <errno.h>
extern unsigned int getuid(void);

#include "../../../lib/font_system.c"
#include "../../../lib/aurora_ui.h"
#include "../../../lib/aurora_dialogs.h"
#include "../../../lib/image_dec.h"

// Las cabeceras de userlib definen su propio open/read/...: de glibc solo se
// declara lo que no tienen.
typedef int pid_t_;
#define pid_t pid_t_
#define POLLIN 1
#define WNOHANG 1
#define WIFEXITED(s) (((s) & 0x7f) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 0xff)
extern int fork(void);
extern int pipe(int[2]);
extern int dup2(int, int);
extern int execv(const char *, char *const[]);
extern int execvp(const char *, char *const[]);
extern int execl(const char *, const char *, ...);
extern int c_waitpid(int pid, int *status, int options) __asm__("waitpid");
#define waitpid c_waitpid
extern int chmod(const char *, unsigned);
extern void _exit(int) __attribute__((noreturn));
extern char *strtok_r(char *, const char *, char **);
extern char *strstr(const char *, const char *);
extern char *strrchr(const char *, int);
extern char *strncat(char *, const char *, unsigned long);

#define ACCENT 0xFF2E7CF6u // azul de la Tienda

// ---------------------------------------------------------------------------
// Catálogo (paquetes de Ubuntu 24.04 que funcionan sin servicios del sistema)
// ---------------------------------------------------------------------------
typedef struct {
  const char *pkg, *name, *desc, *cat;
} cat_t;

static const cat_t CATALOG[] = {
    {"vlc", "VLC", "Reproduce casi cualquier audio y vídeo", "Multimedia"},
    {"mpv", "mpv", "Reproductor de vídeo ligero y rápido", "Multimedia"},
    {"audacity", "Audacity", "Edita y graba audio", "Multimedia"},
    {"kdenlive", "Kdenlive", "Editor de vídeo", "Multimedia"},
    {"obs-studio", "OBS Studio", "Graba y emite pantalla y vídeo", "Multimedia"},
    {"ffmpeg", "FFmpeg", "Convierte audio y vídeo desde la terminal", "Multimedia"},
    {"gimp", "GIMP", "Editor de imágenes avanzado", "Gráficos"},
    {"inkscape", "Inkscape", "Dibujo vectorial", "Gráficos"},
    {"krita", "Krita", "Pintura digital", "Gráficos"},
    {"blender", "Blender", "Modelado y animación 3D", "Gráficos"},
    {"libreoffice", "LibreOffice", "Documentos, hojas de cálculo y presentaciones", "Oficina"},
    {"evince", "Evince", "Visor de documentos PDF", "Oficina"},
    {"gnumeric", "Gnumeric", "Hoja de cálculo ligera", "Oficina"},
    {"abiword", "AbiWord", "Procesador de textos ligero", "Oficina"},
    {"keepassxc", "KeePassXC", "Gestor de contraseñas", "Oficina"},
    {"falkon", "Falkon", "Navegador web ligero (Qt)", "Internet"},
    {"filezilla", "FileZilla", "Cliente FTP y SFTP", "Internet"},
    {"transmission-gtk", "Transmission", "Cliente de descargas BitTorrent", "Internet"},
    {"qbittorrent", "qBittorrent", "Cliente BitTorrent completo", "Internet"},
    {"geany", "Geany", "Editor de código rápido", "Desarrollo"},
    {"vim", "Vim", "Editor de texto modal", "Desarrollo"},
    {"emacs", "Emacs", "Editor extensible", "Desarrollo"},
    {"git", "Git", "Control de versiones", "Desarrollo"},
    {"cmake", "CMake", "Sistema de compilación", "Desarrollo"},
    {"build-essential", "Herramientas de compilación", "gcc, g++ y make", "Desarrollo"},
    {"nodejs", "Node.js", "JavaScript fuera del navegador", "Desarrollo"},
    {"meld", "Meld", "Compara y mezcla ficheros", "Desarrollo"},
    {"htop", "htop", "Monitor de procesos en la terminal", "Sistema"},
    {"neofetch", "Neofetch", "Información del sistema en la terminal", "Sistema"},
    {"p7zip-full", "7-Zip", "Comprime y descomprime 7z, zip, rar...", "Sistema"},
    {"gnome-mines", "Buscaminas", "El clásico de las minas", "Juegos"},
    {"supertuxkart", "SuperTuxKart", "Carreras de karts en 3D", "Juegos"},
    {"extremetuxracer", "Extreme Tux Racer", "Desciende montañas con Tux", "Juegos"},
    {"wesnoth", "Battle for Wesnoth", "Estrategia por turnos", "Juegos"},
};
#define N_CAT ((int)(sizeof(CATALOG) / sizeof(CATALOG[0])))

typedef struct {
  char pkg[72], name[72], desc[160], cat[24];
  int inst;
  int icon_tried;
  uint32_t *icon; // con alfa, o NULL (se dibuja el de su categoría)
} item_t;
#define MAX_ITEMS 80
static item_t g_item[MAX_ITEMS];
static int g_nitem;
static int g_searching; // 1 = resultados de búsqueda, 0 = catálogo

// ---------------------------------------------------------------------------
// Procesos: ejecutar una orden y leer su salida sin bloquear la ventana
// ---------------------------------------------------------------------------
static int spawn_pipe(char *const argv[], pid_t *pid) {
  int p[2];
  if (pipe(p) < 0)
    return -1;
  pid_t c = fork();
  if (c < 0) {
    close(p[0]);
    close(p[1]);
    return -1;
  }
  if (c == 0) {
    dup2(p[1], 1);
    dup2(p[1], 2);
    close(p[0]);
    close(p[1]);
    int nul = open("/dev/null", O_RDONLY);
    if (nul >= 0)
      dup2(nul, 0);
    execvp(argv[0], argv);
    _exit(127);
  }
  close(p[1]);
  *pid = c;
  return p[0];
}

// Ejecuta y devuelve toda la salida (hasta cap-1 bytes). -1 si no arranca.
static int run_capture(char *const argv[], char *out, int cap) {
  pid_t pid;
  int fd = spawn_pipe(argv, &pid);
  if (fd < 0)
    return -1;
  int n = 0;
  for (;;) {
    ssize_t r = read(fd, out + n, (size_t)(cap - 1 - n));
    if (r <= 0)
      break;
    n += (int)r;
    if (n >= cap - 1)
      break;
  }
  out[n] = 0;
  close(fd);
  int st = 0;
  waitpid(pid, &st, 0);
  return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// ---------------------------------------------------------------------------
// Estado de una operación (instalar / quitar) con avance
// ---------------------------------------------------------------------------
static struct {
  int active, fd;
  pid_t pid;
  char verb[24];       // "Instalando", "Quitando"
  char what[80];       // nombre visible
  char line[200];      // última línea de apt
  char acc[512];       // línea en curso
  char err[200];       // última línea de error de apt / aurora-pkg
  int acc_len;
  int total;           // paquetes nuevos según apt (0 = aún no se sabe)
  int steps;           // pasos hechos (descargas + desempaquetados + configurados)
  int base;            // desplazamiento por fases iniciales (0..100)
  int done, status;    // done=1 al terminar; status = código de salida
  uint64_t t0;
} g_op;

static int op_percent(void) {
  if (!g_op.active && g_op.done)
    return 100;
  if (g_op.total <= 0)
    return g_op.base; // preparando: lista de paquetes...
  int p = 8 + (g_op.steps * 92) / (g_op.total * 3);
  return p > 99 ? 99 : p;
}

static const char *op_stage(void) {
  if (g_op.done)
    return g_op.status == 0 ? "Listo" : "No se pudo completar";
  if (strstr(g_op.line, "Get:") == g_op.line || strstr(g_op.line, "Fetched"))
    return "Descargando";
  if (strstr(g_op.line, "Unpacking") || strstr(g_op.line, "Preparing to unpack") ||
      strstr(g_op.line, "Selecting previously"))
    return "Desempaquetando";
  if (strstr(g_op.line, "Setting up") || strstr(g_op.line, "Processing triggers"))
    return "Configurando";
  if (strstr(g_op.line, "Removing"))
    return "Quitando";
  return "Preparando";
}

// Registro de lo que dijo aurora-pkg (para saber por qué falló una instalación).
static void tienda_log(const char *l) {
  static const char *const files[] = {"/data/aurora-tienda.log", "/tmp/aurora-tienda.log"};
  for (unsigned i = 0; i < 2; i++) {
    FILE *f = fopen(files[i], "a");
    if (f) {
      fprintf(f, "%s\n", l);
      fclose(f);
      return;
    }
  }
}

static int is_err_line(const char *l) {
  return !strncmp(l, "E:", 2) || !strncmp(l, "Err:", 4) || !strncmp(l, "W: Failed", 9) ||
         !strncmp(l, "curl:", 5) || !strncmp(l, "aurora-pkg", 10) || strstr(l, "sudo:") ||
         strstr(l, "Permission denied") || strstr(l, "Read-only") || strstr(l, "No space");
}

static void op_feed_line(char *l) {
  if (!l[0])
    return;
  tienda_log(l);
  if (is_err_line(l))
    snprintf(g_op.err, sizeof(g_op.err), "%s", l);
  snprintf(g_op.line, sizeof(g_op.line), "%s", l);
  if (g_op.base < 8)
    g_op.base++;
  if (!strncmp(l, "Get:", 4) || !strncmp(l, "Unpacking ", 10) || !strncmp(l, "Setting up ", 11) ||
      !strncmp(l, "Removing ", 9))
    g_op.steps++;
  // "N upgraded, M newly installed, ..." (y "M to remove")
  int up, nw;
  if (sscanf(l, "%d upgraded, %d newly installed", &up, &nw) == 2) {
    g_op.total = up + nw;
    if (g_op.total < 1)
      g_op.total = 1;
  }
  int rm;
  if (sscanf(l, "0 upgraded, 0 newly installed, %d to remove", &rm) == 1 && rm > 0)
    g_op.total = rm, g_op.steps = 0;
}

static void op_start(const char *verb, const char *what, char *const argv[]) {
  memset(&g_op, 0, sizeof(g_op));
  snprintf(g_op.verb, sizeof(g_op.verb), "%s", verb);
  snprintf(g_op.what, sizeof(g_op.what), "%s", what);
  g_op.fd = spawn_pipe(argv, &g_op.pid);
  g_op.t0 = aui__now_ms();
  if (g_op.fd < 0) {
    g_op.done = 1;
    g_op.status = 127;
    snprintf(g_op.line, sizeof(g_op.line), "No se pudo lanzar aurora-pkg");
    return;
  }
  g_op.active = 1;
}

// Lee lo que haya; devuelve 1 si hubo algún cambio que dibujar.
static int op_pump(void) {
  if (!g_op.active)
    return 0;
  int changed = 0;
  struct pollfd pf = {g_op.fd, POLLIN, 0};
  while (poll(&pf, 1, 0) > 0) {
    char buf[256];
    ssize_t r = read(g_op.fd, buf, sizeof(buf));
    if (r <= 0) {
      close(g_op.fd);
      int st = 0;
      waitpid(g_op.pid, &st, 0);
      g_op.status = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
      g_op.active = 0;
      g_op.done = 1;
      return 1;
    }
    for (ssize_t i = 0; i < r; i++) {
      if (buf[i] == '\n' || buf[i] == '\r') {
        g_op.acc[g_op.acc_len] = 0;
        op_feed_line(g_op.acc);
        g_op.acc_len = 0;
      } else if (g_op.acc_len < (int)sizeof(g_op.acc) - 1) {
        g_op.acc[g_op.acc_len++] = buf[i];
      }
    }
    changed = 1;
    pf.revents = 0;
  }
  return changed;
}

// ---------------------------------------------------------------------------
// Consultas a dpkg / apt
// ---------------------------------------------------------------------------
static void refresh_installed(void) {
  if (g_nitem == 0)
    return;
  static char out[16384];
  char *argv[MAX_ITEMS + 8];
  int n = 0;
  argv[n++] = "dpkg-query";
  argv[n++] = "-W";
  argv[n++] = "-f=${Package}|${Status}\n";
  for (int i = 0; i < g_nitem && n < MAX_ITEMS + 6; i++)
    argv[n++] = g_item[i].pkg;
  argv[n] = NULL;
  for (int i = 0; i < g_nitem; i++)
    g_item[i].inst = 0;
  if (run_capture(argv, out, sizeof(out)) < 0)
    return;
  for (char *s = NULL, *l = strtok_r(out, "\n", &s); l; l = strtok_r(NULL, "\n", &s)) {
    char *bar = strchr(l, '|');
    if (!bar)
      continue;
    *bar = 0;
    int len = (int)strlen(bar + 1);
    if (len >= 14 && !strcmp(bar + 1 + len - 14, "ok installed")) {
      // Status = "install ok installed" / "hold ok installed"
    }
    if (strstr(bar + 1, "ok installed") && !strstr(bar + 1, "not-installed"))
      for (int i = 0; i < g_nitem; i++)
        if (!strcmp(g_item[i].pkg, l))
          g_item[i].inst = 1;
  }
}

static void load_catalog(void) {
  g_nitem = 0;
  g_searching = 0;
  for (int i = 0; i < N_CAT && g_nitem < MAX_ITEMS; i++) {
    item_t *it = &g_item[g_nitem++];
    free(it->icon);
    it->icon = NULL;
    it->icon_tried = 0;
    snprintf(it->pkg, sizeof(it->pkg), "%s", CATALOG[i].pkg);
    snprintf(it->name, sizeof(it->name), "%s", CATALOG[i].name);
    snprintf(it->desc, sizeof(it->desc), "%s", CATALOG[i].desc);
    snprintf(it->cat, sizeof(it->cat), "%s", CATALOG[i].cat);
  }
  refresh_installed();
}

// Busca en todo el repositorio de Ubuntu con apt-cache.
static void do_search(const char *q) {
  static char out[24576];
  char *argv[] = {"apt-cache", "search", "--names-only", (char *)q, NULL};
  int rc = run_capture(argv, out, sizeof(out));
  g_nitem = 0;
  g_searching = 1;
  if (rc != 0)
    return;
  for (char *s = NULL, *l = strtok_r(out, "\n", &s); l && g_nitem < MAX_ITEMS;
       l = strtok_r(NULL, "\n", &s)) {
    char *sep = strstr(l, " - ");
    if (!sep)
      continue;
    *sep = 0;
    item_t *it = &g_item[g_nitem++];
    free(it->icon);
    it->icon = NULL;
    it->icon_tried = 0;
    snprintf(it->pkg, sizeof(it->pkg), "%s", l);
    snprintf(it->name, sizeof(it->name), "%s", l);
    snprintf(it->desc, sizeof(it->desc), "%s", sep + 3);
    it->cat[0] = 0;
  }
  refresh_installed();
}

// .desktop que instala un paquete (para "Abrir").
static int find_desktop(const char *pkg, char *out, int cap) {
  static char buf[32768];
  char *argv[] = {"dpkg", "-L", (char *)pkg, NULL};
  if (run_capture(argv, buf, sizeof(buf)) != 0)
    return 0;
  for (char *s = NULL, *l = strtok_r(buf, "\n", &s); l; l = strtok_r(NULL, "\n", &s)) {
    int n = (int)strlen(l);
    if (n > 8 && !strcmp(l + n - 8, ".desktop") && strstr(l, "/applications/")) {
      snprintf(out, (size_t)cap, "%s", l);
      return 1;
    }
  }
  return 0;
}

static void open_desktop(const char *path) {
  char *argv[] = {"/usr/bin/aurora-run", "--", (char *)path, NULL};
  spawn_args("/usr/bin/aurora-run", argv, 3);
}

// ---------------------------------------------------------------------------
// Dibujo común
// ---------------------------------------------------------------------------
static const font_aa_t *g_fr, *g_fb;
static aui_canvas_t g_cv;
static const aui_pal_t *g_P;

static void text_fit(int x, int y, const char *s, int w, uint32_t col, int bold) {
  aui_text_fit(&g_cv, x, y, w, s, col, bold ? g_fb : g_fr);
}

static void draw_progress(int x, int y, int w, int pct, int indeterminate, uint64_t now) {
  aui_fill_round(&g_cv, x, y, w, 10, 5, g_P->field);
  if (indeterminate) {
    int seg = w / 4, pos = (int)((now / 6) % (uint64_t)(w + seg)) - seg;
    int x0 = pos < 0 ? 0 : pos, x1 = pos + seg > w ? w : pos + seg;
    if (x1 > x0)
      aui_fill_round(&g_cv, x + x0, y, x1 - x0, 10, 5, ACCENT);
  } else if (pct > 0) {
    int fw = w * pct / 100;
    if (fw < 10)
      fw = 10;
    aui_fill_round(&g_cv, x, y, fw, 10, 5, ACCENT);
  }
}

// Icono de paquete.
static void draw_pkg_icon(int x, int y, int s) { aic_draw(&g_cv, "package", x, y, s, 0); }

static inline int inside(int px, int py, int x, int y, int w, int h) {
  return px >= x && px < x + w && py >= y && py < y + h;
}

// ---------------------------------------------------------------------------
// Tienda
// ---------------------------------------------------------------------------

// ---- Icono real del paquete (si esta instalado y trae uno en el tema) ----
#define TICON 52
static int file_exists(const char *p) {
  FILE *f = fopen(p, "rb");
  if (!f)
    return 0;
  fclose(f);
  return 1;
}
static uint32_t *tienda_load_icon(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f)
    return NULL;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n <= 0 || n > (8 << 20)) {
    fclose(f);
    return NULL;
  }
  uint8_t *d = malloc((size_t)n);
  if (!d || fread(d, 1, (size_t)n, f) != (size_t)n) {
    free(d);
    fclose(f);
    return NULL;
  }
  fclose(f);
  int w = 0, h = 0;
  uint32_t *px = img_decode(d, (size_t)n, &w, &h);
  free(d);
  if (!px)
    return NULL;
  uint32_t *o = (uint32_t *)calloc(TICON * TICON, 4);
  if (!o) {
    free(px);
    return NULL;
  }
  int dw = TICON, dh = TICON;
  if (w > h)
    dh = TICON * h / w;
  else if (h > w)
    dw = TICON * w / h;
  if (dw < 1) dw = 1;
  if (dh < 1) dh = 1;
  int ox = (TICON - dw) / 2, oy = (TICON - dh) / 2;
  for (int y = 0; y < dh; y++)
    for (int x = 0; x < dw; x++) {
      int x0 = x * w / dw, x1 = (x + 1) * w / dw, y0 = y * h / dh, y1 = (y + 1) * h / dh;
      if (x1 <= x0) x1 = x0 + 1;
      if (y1 <= y0) y1 = y0 + 1;
      uint64_t r = 0, g = 0, b = 0, al = 0, cnt = 0;
      for (int yy = y0; yy < y1 && yy < h; yy++)
        for (int xx = x0; xx < x1 && xx < w; xx++) {
          uint32_t c = px[(size_t)yy * w + xx], a = c >> 24;
          r += ((c >> 16) & 0xFF) * a;
          g += ((c >> 8) & 0xFF) * a;
          b += (c & 0xFF) * a;
          al += a;
          cnt++;
        }
      uint32_t A = cnt ? (uint32_t)(al / cnt) : 0;
      uint32_t R = al ? (uint32_t)(r / al) : 0, G = al ? (uint32_t)(g / al) : 0,
               B = al ? (uint32_t)(b / al) : 0;
      o[(oy + y) * TICON + ox + x] = (A << 24) | (R << 16) | (G << 8) | B;
    }
  free(px);
  return o;
}

// Iconos bajados por aurora-store-icons (<paquete>_<icono>.png): indice de nombres.
struct t_dirent64 {
  uint64_t d_ino;
  int64_t d_off;
  unsigned short d_reclen;
  unsigned char d_type;
  char d_name[];
};
static int g_dirty;
static char *g_sicons;  // nombres separados por '\n'
static size_t g_sicons_len;
static char g_sdir[64];
static int g_sicons_ready;      // 1 = existe el marcador .listo
static uint64_t g_sicons_check; // ms del ultimo vistazo
static int g_sicons_started;

static void sicons_load_index(void) {
  free(g_sicons);
  g_sicons = NULL;
  g_sicons_len = 0;
  int fd = (int)syscall(SYS_OPENAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)g_sdir,
                        (uint64_t)(O_RDONLY | 0x10000), 0, 0);
  if (fd < 0)
    return;
  size_t cap = 1 << 16;
  g_sicons = (char *)malloc(cap);
  static char buf[16384];
  for (;;) {
    long n = syscall(SYS_GETDENTS64, (uint64_t)fd, (uint64_t)buf, sizeof(buf), 0, 0);
    if (n <= 0)
      break;
    for (long off = 0; off < n;) {
      struct t_dirent64 *d = (struct t_dirent64 *)(buf + off);
      off += d->d_reclen;
      size_t l = strlen(d->d_name);
      if (l < 5 || strcmp(d->d_name + l - 4, ".png"))
        continue;
      if (g_sicons_len + l + 2 > cap) {
        cap *= 2;
        char *nb = (char *)realloc(g_sicons, cap);
        if (!nb)
          break;
        g_sicons = nb;
      }
      memcpy(g_sicons + g_sicons_len, d->d_name, l);
      g_sicons_len += l;
      g_sicons[g_sicons_len++] = '\n';
    }
  }
  close(fd);
}

// Arranca la descarga una vez y vigila cuando termina para releer el indice.
static void sicons_tick(void) {
  uint64_t now = aui__now_ms();
  if (!g_sdir[0]) {
    snprintf(g_sdir, sizeof(g_sdir), "%s",
             file_exists("/data/aurora-store-icons/.listo") || file_exists("/data") ? "/data/aurora-store-icons"
                                                                                     : "/tmp/aurora-store-icons");
    char m[96];
    snprintf(m, sizeof(m), "%s/.listo", g_sdir);
    g_sicons_ready = file_exists(m);
    sicons_load_index();
  }
  if (g_sicons_ready || now - g_sicons_check < 4000)
    return;
  g_sicons_check = now;
  char m[96];
  snprintf(m, sizeof(m), "%s/.listo", g_sdir);
  if (file_exists(m)) {
    g_sicons_ready = 1;
    sicons_load_index();
    for (int i = 0; i < g_nitem; i++)
      if (!g_item[i].icon) // reintentar los que no tenian icono
        g_item[i].icon_tried = 0;
    g_dirty = 1;
    return;
  }
  if (!g_sicons_started && file_exists("/usr/bin/aurora-store-icons")) {
    g_sicons_started = 1;
    char *argv[] = {"/bin/sh", "-c", "exec /usr/bin/aurora-store-icons >/dev/null 2>&1", NULL};
    spawn_args("/bin/sh", argv, 3);
  }
}

static uint32_t *sicons_find(const char *pkg) {
  if (!g_sicons)
    return NULL;
  size_t pl = strlen(pkg);
  for (char *p = g_sicons; p < g_sicons + g_sicons_len;) {
    char *e = memchr(p, '\n', (size_t)(g_sicons + g_sicons_len - p));
    if (!e)
      break;
    if ((size_t)(e - p) > pl && !strncmp(p, pkg, pl) && p[pl] == '_') {
      char name[200], path[300];
      size_t l = (size_t)(e - p);
      if (l >= sizeof(name))
        l = sizeof(name) - 1;
      memcpy(name, p, l);
      name[l] = 0;
      snprintf(path, sizeof(path), "%s/%s", g_sdir, name);
      return tienda_load_icon(path);
    }
    p = e + 1;
  }
  return NULL;
}

static void tienda_find_icon(item_t *it) {
  it->icon_tried = 1;
  if (!it->inst) {
    it->icon = sicons_find(it->pkg);
    return;
  }
  char p[300];
  snprintf(p, sizeof(p), "/tmp/aurora-icons/app-%s.bmp", it->pkg);
  if (file_exists(p) && (it->icon = tienda_load_icon(p)))
    return;
  static const char *const themes[] = {"hicolor", "Adwaita", "Humanity"};
  static const char *const sizes[] = {"64x64", "48x48", "128x128", "256x256", "32x32"};
  for (unsigned t = 0; t < 3; t++)
    for (unsigned z = 0; z < 5; z++) {
      snprintf(p, sizeof(p), "/usr/share/icons/%s/%s/apps/%s.png", themes[t], sizes[z], it->pkg);
      if (file_exists(p) && (it->icon = tienda_load_icon(p)))
        return;
    }
  snprintf(p, sizeof(p), "/usr/share/pixmaps/%s.png", it->pkg);
  if (file_exists(p))
    it->icon = tienda_load_icon(p);
  if (!it->icon)
    it->icon = sicons_find(it->pkg);
}

static void tienda_draw_icon(int x, int y, const uint32_t *ic) {
  for (int j = 0; j < TICON; j++)
    for (int i = 0; i < TICON; i++) {
      uint32_t c = ic[j * TICON + i];
      if (c >> 24)
        aui_blend(&g_cv, x + i, y + j, c & 0xFFFFFF, c >> 24);
    }
}

#define SW g_cv.w
#define SH g_cv.h
#define SIDE (SW >= 700 ? 200 : 0)
#define HEAD 72
#define CARD_H 136
#define GAP 14

static int g_win;
static int g_scroll, g_hover = -1, g_focus_search = 1; // desplazamiento en píxeles
static char g_q[96];
static aui_field_t g_qf = {g_q, sizeof(g_q), 0, 0};
static char g_msg[160];
static int g_dirty = 1;
static uint32_t g_theme_seen;
static char g_cur_pkg[72]; // paquete de la operación en curso (para refrescar)

static const struct {
  const char *name, *icon;
  uint32_t col;
} CATS[] = {{"Todas", "sim-view-grid", ACCENT},
            {"Instaladas", "sim-object-select", 0xFF2DA66B},
            {"Multimedia", "sim-applications-multimedia", 0xFFE5533A},
            {"Gráficos", "sim-applications-graphics", 0xFFEC4899},
            {"Oficina", "sim-x-office-document", 0xFFE59A12},
            {"Internet", "sim-web-browser", 0xFF2E7CF6},
            {"Desarrollo", "sim-applications-engineering", 0xFF8B5CF6},
            {"Sistema", "sim-applications-utilities", 0xFF64748B},
            {"Juegos", "sim-applications-games", 0xFF17A3A8}};
#define NCATS ((int)(sizeof(CATS) / sizeof(CATS[0])))
static int g_cat;
static int g_view[MAX_ITEMS], g_nview; // lo que se enseña (índices de g_item)

static int cat_of(const item_t *it) {
  for (int i = 2; i < NCATS; i++)
    if (!strcmp(CATS[i].name, it->cat))
      return i;
  return 7;
}

// ¿`hay` contiene `q`? Sin distinguir mayúsculas.
static int has_text(const char *hay, const char *q) {
  for (; *hay; hay++) {
    int k = 0;
    while (q[k] && ((unsigned char)hay[k] | 0x20) == ((unsigned char)q[k] | 0x20))
      k++;
    if (!q[k])
      return 1;
  }
  return !*q;
}

static void refilter(void) {
  g_nview = 0;
  for (int i = 0; i < g_nitem; i++) {
    item_t *it = &g_item[i];
    if (!g_searching && ((g_cat == 1 && !it->inst) || (g_cat > 1 && strcmp(it->cat, CATS[g_cat].name))))
      continue;
    if (!g_searching && g_q[0] && !has_text(it->name, g_q) && !has_text(it->desc, g_q) && !has_text(it->pkg, g_q))
      continue;
    g_view[g_nview++] = i;
  }
}

static int cols(void) {
  int c = (SW - SIDE - 40 + GAP) / (290 + GAP);
  return c < 1 ? 1 : c;
}
static int foot_h(void) { return g_op.active ? 64 : g_msg[0] ? 48 : 0; }
static int list_top(void) { return HEAD + 48; }
static int max_scroll(void) {
  int rows = (g_nview + cols() - 1) / cols();
  int m = rows * (CARD_H + GAP) + 8 - (SH - foot_h() - list_top());
  return m < 0 ? 0 : m;
}
static void clamp_scroll(void) {
  int m = max_scroll();
  g_scroll = g_scroll > m ? m : g_scroll < 0 ? 0 : g_scroll;
}
static void card_rect(int v, int *x, int *y, int *w) {
  int c = cols();
  *w = (SW - SIDE - 40 - GAP * (c - 1)) / c;
  *x = SIDE + 20 + v % c * (*w + GAP);
  *y = list_top() + v / c * (CARD_H + GAP) - g_scroll;
}
// Botón 0 = principal (Instalar / Abrir), 1 = Quitar.
static void btn_rect(int v, int which, int *x, int *y, int *w) {
  int cx, cy, cw;
  card_rect(v, &cx, &cy, &cw);
  *w = 88;
  *x = cx + cw - 14 - 88 - (which ? 96 : 0);
  *y = cy + CARD_H - 14 - 32;
}

static void draw_store(void) {
  g_P = (g_theme_seen & 1) ? &AUI_PAL_LIGHT : &AUI_PAL_DARK;
  const aui_pal_t *P = g_P;
  const font_aa_t *fs = font_system_ui_small();
  refilter();
  clamp_scroll();
  aui_fill(&g_cv, 0, 0, SW, SH, P->bg);
  // Tarjetas (debajo de la cabecera, que se pinta después).
  for (int v = 0; v < g_nview; v++) {
    item_t *it = &g_item[g_view[v]];
    int x, y, w;
    card_rect(v, &x, &y, &w);
    if (y + CARD_H < list_top() || y >= SH)
      continue;
    aui_fill_round(&g_cv, x, y, w, CARD_H, 14, P->panel);
    if (!it->icon_tried)
      tienda_find_icon(it);
    int c = cat_of(it);
    if (it->icon) {
      tienda_draw_icon(x + 14, y + 14, it->icon);
    } else {
      aui_fill_round(&g_cv, x + 14, y + 14, TICON, TICON, 13, CATS[c].col);
      aic_draw(&g_cv, g_searching ? "sim-application-x-executable" : CATS[c].icon, x + 14 + (TICON - 26) / 2,
               y + 14 + (TICON - 26) / 2, 26, 0xFFFFFFFF);
    }
    int tx = x + 14 + TICON + 14, tw = x + w - 14 - tx;
    aui_text_box(&g_cv, tx, y + 12, tw, 22, it->name, P->text, g_fb, 0);
    const char *ls[3];
    int ll[3], n = aui_wrap(g_fr, it->desc, tw, ls, ll, 3);
    for (int k = 0; k < n && k < 2; k++) {
      char t[170];
      snprintf(t, sizeof(t), "%.*s", k == 1 ? (int)strlen(ls[k]) : ll[k], ls[k]);
      aui_text_box(&g_cv, tx, y + 34 + k * 19, tw, 20, t, P->dim, g_fr, 0);
    }
    int bx, by, bw, busy = g_op.active && !strcmp(g_cur_pkg, it->pkg);
    btn_rect(v, 0, &bx, &by, &bw);
    if (busy) {
      char pct[40];
      snprintf(pct, sizeof(pct), "%s, %d %%", op_stage(), op_percent());
      aui_text_box(&g_cv, x + 14, by - 4, w - 28, 18, pct, P->dim, fs, 0);
      aui_meter(&g_cv, x + 14, by + 20, w - 28, 6, op_percent(), P->field, ACCENT);
      continue;
    }
    aui_text_box(&g_cv, x + 14, by, w - 28 - (it->inst ? 190 : 96), 32,
                 it->inst ? "Instalada" : it->cat, it->inst ? CATS[1].col : P->dim, fs, 0);
    aui_cmd(&g_cv, bx, by, bw, 32, NULL, it->inst ? "Abrir" : "Instalar",
            g_op.active && !it->inst ? AUI_BTN_OFF : it->inst ? AUI_BTN_NORMAL : AUI_BTN_PRIMARY, g_hover == v * 2,
            ACCENT);
    if (it->inst) {
      btn_rect(v, 1, &bx, &by, &bw);
      aui_cmd(&g_cv, bx, by, bw, 32, NULL, "Quitar", g_op.active ? AUI_BTN_OFF : AUI_BTN_NORMAL, g_hover == v * 2 + 1,
              ACCENT);
    }
  }
  if (!g_nview) {
    int inst = !g_searching && g_cat == 1 && !g_q[0];
    aui_empty(&g_cv, SIDE, list_top(), SW - SIDE, SH - list_top() - foot_h(),
              inst ? "sim-folder-download" : "sim-edit-find",
              inst ? "Aún no has instalado nada" : "No está en el catálogo",
              inst          ? "Lo que instales desde aquí aparecerá en esta lista."
              : g_searching ? "Ubuntu tampoco tiene ningún paquete con ese nombre."
                            : "Pulsa Intro para buscarla entre todos los programas de Ubuntu.");
  }
  // Cabecera: buscador y título de la sección.
  aui_fill(&g_cv, SIDE, 0, SW - SIDE, list_top() - 6, P->bg);
  int fx = SIDE + 20, fw = SW - SIDE - 40;
  if (g_focus_search)
    aui_fill_round(&g_cv, fx - 1, 17, fw + 2, 40, 12, ACCENT);
  aui_fill_round(&g_cv, fx, 18, fw, 38, 11, P->field);
  aic_draw(&g_cv, "sim-edit-find", fx + 13, 29, 16, P->dim);
  aui_text_box(&g_cv, fx + 40, 18, fw - 80, 38, g_q[0] ? g_q : "Busca una app: vídeo, dibujo, juegos...",
               g_q[0] ? P->text : P->dim, g_fr, 0);
  if (g_q[0])
    aic_draw(&g_cv, "sim-window-close", fx + fw - 28, 30, 14, g_hover == 1001 ? P->text : P->dim);
  if (g_focus_search && ((aui__now_ms() / 500) & 1)) {
    int tw = g_q[0] ? ui_text_width(g_fr, g_q) : 0;
    aui_fill(&g_cv, fx + 41 + (tw > fw - 80 ? fw - 80 : tw), 28, 1, 18, P->text);
  }
  char h[160], n[32];
  snprintf(h, sizeof(h), "%s", g_searching ? "En todo Ubuntu" : g_q[0] ? "Resultados" : g_cat ? CATS[g_cat].name : "Todas las apps");
  snprintf(n, sizeof(n), "%d app%s", g_nview, g_nview == 1 ? "" : "s");
  aui_text_box(&g_cv, fx, HEAD, fw - 90, 36, h, P->text, font_system_ui_title(), 0);
  aui_text_box(&g_cv, fx + fw - 90, HEAD, 90, 36, n, P->dim, fs, 1);
  // Categorías.
  if (SIDE) {
    aui_fill(&g_cv, 0, 0, SIDE, SH, P->panel);
    aui_fill(&g_cv, SIDE - 1, 0, 1, SH, P->line);
    for (int i = 0; i < NCATS; i++) {
      int y = 18 + i * 40 + (i > 1 ? 14 : 0), on = i == g_cat && !g_searching;
      if (on || g_hover == 1100 + i)
        aui_fill_round(&g_cv, 10, y, SIDE - 20, 36, 9, on ? aui_mix(P->panel, ACCENT, 60) : P->hover);
      aic_draw(&g_cv, CATS[i].icon, 22, y + 10, 16, on ? ACCENT : P->dim);
      aui_text_box(&g_cv, 50, y, SIDE - 70, 36, CATS[i].name, P->text, on ? g_fb : g_fr, 0);
    }
    aui_fill(&g_cv, 20, 18 + 2 * 40 + 5, SIDE - 40, 1, P->line);
  }
  int fh = foot_h();
  aui_scrollbar(&g_cv, SW - 10, list_top(), SH - list_top() - fh - 6, max_scroll() + SH - list_top() - fh,
                SH - list_top() - fh, g_scroll, aui_mix(P->line, P->dim, 90));
  // Operación en curso o aviso.
  if (fh) {
    int y = SH - fh;
    aui_fill(&g_cv, SIDE, y, SW - SIDE, fh, P->panel);
    aui_fill(&g_cv, SIDE, y, SW - SIDE, 1, P->line);
    if (g_op.active) {
      char t[200];
      snprintf(t, sizeof(t), "%s %s", g_op.verb, g_op.what);
      aui_text_box(&g_cv, fx, y + 10, fw - 160, 24, t, P->text, g_fb, 0);
      aui_text_box(&g_cv, fx + fw - 160, y + 10, 160, 24, op_stage(), P->dim, g_fr, 1);
      draw_progress(fx, y + 40, fw, op_percent(), g_op.total <= 0, aui__now_ms());
    } else {
      aic_draw(&g_cv, "sim-object-select", fx, y + 16, 16, CATS[1].col);
      aui_text_box(&g_cv, fx + 28, y, fw - 28, fh, g_msg, P->text, g_fr, 0);
    }
  }
  sys_win_blit(g_win, 0, 0, SW, SH, 0, 0, SW, g_cv.px);
}

static void start_install(item_t *it) {
  if (g_op.active)
    return;
  g_msg[0] = 0;
  snprintf(g_cur_pkg, sizeof(g_cur_pkg), "%s", it->pkg);
  char *argv[] = {"aurora-pkg", "install", it->pkg, NULL};
  op_start("Instalando", it->name, argv);
}

static void start_remove(item_t *it) {
  if (g_op.active)
    return;
  g_msg[0] = 0;
  snprintf(g_cur_pkg, sizeof(g_cur_pkg), "%s", it->pkg);
  char *argv[] = {"aurora-pkg", "remove", it->pkg, NULL};
  op_start("Quitando", it->name, argv);
}

// Motivo legible de un fallo: solo se habla de internet si apt lo dice.
static void fail_reason(char *out, size_t n, const char *what) {
  const char *e = g_op.err[0] ? g_op.err : g_op.line;
  if (strstr(e, "resolve") || strstr(e, "Temporary failure") || strstr(e, "Unable to connect") ||
      strstr(e, "Connection") || strstr(e, "Could not connect") || strstr(e, "Network is unreachable") ||
      strstr(e, "Failed to fetch") || strstr(e, "Timeout"))
    snprintf(out, n, "%sno hay conexión con el servidor de programas. Comprueba la red y vuelve a intentarlo.", what);
  else if (strstr(e, "Permission denied") || strstr(e, "sudo:") || strstr(e, "Read-only") ||
           strstr(e, "necesita root"))
    snprintf(out, n, "%stu usuario no tiene permiso para instalar programas.", what);
  else if (e[0])
    snprintf(out, n, "%s%s", what, e);
  else
    snprintf(out, n, "%serror %d. Los detalles están en /data/aurora-tienda.log", what,
             g_op.status);
}

static void finish_op_msg(void) {
  refresh_installed();
  int ok = g_op.status == 0, rem = g_op.verb[0] == 'Q';
  char why[300] = "", head[160];
  if (ok)
    snprintf(g_msg, sizeof(g_msg), rem ? "%s se ha quitado" : "%s ya está instalada", g_op.what);
  else {
    snprintf(head, sizeof(head), rem ? "No se pudo quitar %s" : "No se pudo instalar %s", g_op.what);
    fail_reason(why, sizeof(why), "Motivo: ");
  }
  memset(&g_op, 0, sizeof(g_op)); // libera la barra
  draw_store();
  if (!ok)
    aui_error(head, why);
}

static void do_search_or_catalog(void) {
  g_scroll = 0;
  g_msg[0] = 0;
  if (g_q[0]) {
    do_search(g_q);
  } else {
    load_catalog();
  }
  g_dirty = 1;
}

static int hit_store(int mx, int my) {
  if (SIDE && mx < SIDE) {
    for (int i = 0; i < NCATS; i++)
      if (inside(mx, my, 10, 18 + i * 40 + (i > 1 ? 14 : 0), SIDE - 20, 36))
        return 1100 + i;
    return -1;
  }
  if (my < list_top())
    return inside(mx, my, SW - 60, 18, 40, 38) && g_q[0] ? 1001 : inside(mx, my, SIDE + 20, 18, SW - SIDE - 40, 38) ? 1000 : -1;
  if (my >= SH - foot_h())
    return -1;
  for (int v = 0; v < g_nview; v++) {
    int x, y, w;
    btn_rect(v, 0, &x, &y, &w);
    if (inside(mx, my, x, y, w, 32))
      return v * 2;
    btn_rect(v, 1, &x, &y, &w);
    if (g_item[g_view[v]].inst && inside(mx, my, x, y, w, 32))
      return v * 2 + 1;
  }
  return -1;
}

static void store_click(int mx, int my) {
  int h = hit_store(mx, my);
  g_focus_search = h == 1000 || h == 1001;
  if (!g_op.active)
    g_msg[0] = 0;
  if (h == 1001 || h >= 1100) {
    g_q[0] = 0;
    g_qf.len = 0;
    if (h >= 1100)
      g_cat = h - 1100;
    g_scroll = 0;
    if (g_searching)
      load_catalog();
    return;
  }
  if (h < 0 || h >= 1000)
    return;
  item_t *it = &g_item[g_view[h / 2]];
  if (g_op.active && !strcmp(g_cur_pkg, it->pkg))
    return;
  if (h & 1) {
    char t[160];
    snprintf(t, sizeof(t), "¿Quitar %s?", it->name);
    if (!g_op.active && aui_confirm(t, "Se desinstala el programa. Tus documentos no se tocan.", "Cancelar", "Quitar"))
      start_remove(it);
  } else if (it->inst) {
    char d[300];
    if (find_desktop(it->pkg, d, sizeof(d)))
      open_desktop(d);
    else
      snprintf(g_msg, sizeof(g_msg), "%s no tiene ventana: escribe %s en la Terminal", it->name, it->pkg);
  } else {
    start_install(it);
  }
}

static int run_store(void) {
  uint32_t ss = sys_screen_size();
  int sw = (int)(ss >> 16), sh = (int)(ss & 0xFFFF);
  sw = sw <= 0 ? 1280 : sw;
  sh = sh <= 0 ? 800 : sh;
  if (!aui_canvas_resize(&g_cv, sw < 1100 ? sw - 40 : 1060, sh < 820 ? sh - 140 : 680))
    return 1;
  g_win = sys_win_create((sw - SW) / 2, (sh - SH - AUI_TITLEBAR_H) / 2, SW, SH + AUI_TITLEBAR_H, "Tienda");
  if (g_win < 0)
    return 1;
  sys_win_set_icon(g_win, "/system/icons/app-tienda.bmp");
  g_theme_seen = sys_theme_get();
  aui_dlg_accent = ACCENT;
  load_catalog();
  for (;;) {
    winsrv_event_t ev;
    while (sys_win_poll_event(g_win, &ev, 0) > 0) {
      if (ev.type == WINSRV_EV_CLOSE) {
        if (g_op.active) {
          if (!aui_confirm("Hay una instalación en curso",
                           "Si cierras la Tienda ahora, la instalación seguirá en segundo plano.",
                           "Quedarse", "Cerrar"))
            continue;
        }
        sys_win_destroy(g_win);
        _exit(0);
      } else if (ev.type == WINSRV_EV_TTY_INPUT && g_focus_search) {
        int c = (int)(ev.x & 0xFF);
        if (c == '\r' || c == '\n')
          do_search_or_catalog();
        else if (c == 0x1B) {
          g_q[0] = 0;
          g_qf.len = 0;
          do_search_or_catalog();
        } else if (c != '\t') {
          aui_field_key(&g_qf, (int)ev.x);
          g_scroll = 0;
          g_cat = 0;
          if (g_searching)
            load_catalog(); // al escribir se filtra el catálogo; Intro busca en todo
        }
        g_dirty = 1;
      } else if (ev.type == WINSRV_EV_MOUSE) {
        int btn = (int)(ev.data & 0xFF), rel = (ev.data >> 8) & 1, mo = (ev.data >> 9) & 1;
        if (btn == 64 || btn == 65) {
          g_scroll += btn == 64 ? -60 : 60;
          clamp_scroll();
          g_dirty = 1;
        } else if (btn == 0 && !rel && !mo) {
          store_click(ev.x, ev.y);
          g_dirty = 1;
        }
        int h = hit_store(ev.x, ev.y);
        if (h != g_hover) {
          g_hover = h;
          g_dirty = 1;
        }
      } else if (ev.type == WINSRV_EV_RESIZE) {
        aui_canvas_resize(&g_cv, ev.x, ev.y);
        g_dirty = 1;
      } else if (ev.type == WINSRV_EV_FOCUS || ev.type == WINSRV_EV_BLUR) {
        g_dirty = 1;
      }
    }
    if (g_op.active) {
      if (op_pump())
        g_dirty = 1;
      g_dirty = 1; // la barra sin porcentaje se anima
    }
    if (g_op.done && !g_op.active) {
      finish_op_msg();
      g_dirty = 1;
    }
    uint32_t th = sys_theme_get();
    if (th != g_theme_seen) {
      g_theme_seen = th;
      g_dirty = 1;
    }
    sicons_tick();
    if (g_focus_search)
      g_dirty = 1;
    if (g_dirty) {
      draw_store();
      g_dirty = 0;
    }
    struct pollfd pfd = {-1, 0, 0};
    poll(&pfd, 1, g_op.active ? 60 : 120);
  }
}

// ---------------------------------------------------------------------------
// Ventana de paquete: .deb con doble clic (muestra cuál es y lo instala solo)
// ---------------------------------------------------------------------------
#define PW 560
#define PH 330

// Lee los campos de control del .deb con una sola orden. Un campo ocupa su
// línea ("Campo: valor"); las líneas de continuación empiezan por espacio.
static void deb_fields(const char *deb, const char *names[], char *outs[], int caps[], int n) {
  static char buf[8192];
  char *argv[] = {"dpkg-deb", "-f", (char *)deb, NULL};
  for (int i = 0; i < n; i++)
    outs[i][0] = 0;
  if (run_capture(argv, buf, sizeof(buf)) != 0)
    return;
  for (char *s = NULL, *l = strtok_r(buf, "\n", &s); l; l = strtok_r(NULL, "\n", &s))
    for (int i = 0; i < n; i++) {
      int k = (int)strlen(names[i]);
      if (!strncmp(l, names[i], (size_t)k) && l[k] == ':') {
        const char *v = l + k + 1;
        while (*v == ' ')
          v++;
        snprintf(outs[i], (size_t)caps[i], "%s", v);
      }
    }
}

static void fmt_size(long kb, char *out, int cap) {
  if (kb >= 1024)
    snprintf(out, (size_t)cap, "%ld,%ld MB", kb / 1024, (kb % 1024) * 10 / 1024);
  else
    snprintf(out, (size_t)cap, "%ld KB", kb);
}

static int run_package(const char *file) {
  char pkg[96], ver[64], desc[200], arch[24], isz[24], maint[120];
  const char *names[] = {"Package", "Version", "Description", "Architecture", "Installed-Size", "Maintainer"};
  char *outs[] = {pkg, ver, desc, arch, isz, maint};
  int caps[] = {sizeof(pkg), sizeof(ver), sizeof(desc), sizeof(arch), sizeof(isz), sizeof(maint)};
  deb_fields(file, names, outs, caps, 6);

  g_win = aui__create_fixed_window(PW, PH + AUI_TITLEBAR_H, "Instalar paquete");
  if (g_win < 0)
    return 1;
  sys_win_set_icon(g_win, "/system/icons/app-tienda.bmp");
  g_cv.px = (uint32_t *)malloc((size_t)PW * PH * 4);
  g_cv.w = PW;
  g_cv.h = PH;
  if (!g_cv.px)
    return 1;
  aui_dlg_accent = ACCENT;
  g_theme_seen = sys_theme_get();

  const char *base = strrchr(file, '/');
  base = base ? base + 1 : file;
  int valid = pkg[0] != 0;
  char sizebuf[32] = "";
  if (isz[0])
    fmt_size(atol(isz), sizebuf, sizeof(sizebuf));

  if (valid) {
    char *argv[] = {"aurora-pkg", "install", (char *)file, NULL};
    // apt necesita "./" o ruta absoluta para tratarlo como fichero.
    static char abs[1100];
    if (file[0] != '/') {
      snprintf(abs, sizeof(abs), "./%s", file);
      argv[2] = abs;
    }
    op_start("Instalando", pkg, argv);
  } else {
    g_op.done = 1;
    g_op.status = 1;
    snprintf(g_op.line, sizeof(g_op.line), "No es un paquete .deb válido");
  }

  char desktop[300] = "";
  int checked = 0, hover = -1;
  for (;;) {
    winsrv_event_t ev;
    while (sys_win_poll_event(g_win, &ev, 0) > 0) {
      if (ev.type == WINSRV_EV_CLOSE ||
          (ev.type == WINSRV_EV_TTY_INPUT && (ev.x & 0xFF) == 0x1B && !g_op.active)) {
        if (g_op.active)
          continue; // no se cierra a mitad de una instalación
        sys_win_destroy(g_win);
        _exit(g_op.status == 0 ? 0 : 1);
      } else if (ev.type == WINSRV_EV_MOUSE) {
        int btn = (int)(ev.data & 0xFF), rel = (ev.data >> 8) & 1, mo = (ev.data >> 9) & 1;
        int bx = PW - 24 - 120, by = PH - 20 - 36;
        int on_open = inside(ev.x, ev.y, bx, by, 120, 36);
        int on_close = inside(ev.x, ev.y, bx - 130, by, 120, 36);
        hover = on_open ? 0 : on_close ? 1 : -1;
        if (btn == 0 && !rel && !mo && !g_op.active) {
          if (on_open && g_op.status == 0 && desktop[0]) {
            open_desktop(desktop);
            sys_win_destroy(g_win);
            _exit(0);
          } else if ((on_close) || (on_open && !(g_op.status == 0 && desktop[0]))) {
            sys_win_destroy(g_win);
            _exit(g_op.status == 0 ? 0 : 1);
          }
        }
      }
    }
    op_pump();
    if (g_op.done && !g_op.active && !checked) {
      checked = 1;
      if (g_op.status == 0 && valid)
        find_desktop(pkg, desktop, sizeof(desktop));
    }
    uint32_t th = sys_theme_get();
    g_theme_seen = th;
    g_P = (th & 1) ? &AUI_PAL_LIGHT : &AUI_PAL_DARK;
    const aui_pal_t *P = g_P;
    aui_fill(&g_cv, 0, 0, PW, PH, P->bg);
    draw_pkg_icon(28, 28, 72);
    int tx = 120, tw = PW - tx - 28;
    text_fit(tx, 28, valid ? pkg : base, tw, P->text, 1);
    char l2[200];
    snprintf(l2, sizeof(l2), "Versión %s%s%s", ver[0] ? ver : "?", arch[0] ? "  ·  " : "", arch);
    if (valid)
      text_fit(tx, 28 + g_fb->height + 4, l2, tw, P->dim, 0);
    if (valid && sizebuf[0]) {
      char l3[100];
      snprintf(l3, sizeof(l3), "Ocupa %s en disco", sizebuf);
      text_fit(tx, 28 + g_fb->height + 4 + g_fr->height + 2, l3, tw, P->dim, 0);
    }
    if (valid && desc[0])
      text_fit(28, 118, desc, PW - 56, P->text, 0);
    text_fit(28, 118 + g_fr->height + 6, base, PW - 56, P->dim, 0);
    if (valid && maint[0]) {
      char m[160];
      snprintf(m, sizeof(m), "Mantenedor: %s", maint);
      text_fit(28, 118 + 2 * (g_fr->height + 6), m, PW - 56, P->dim, 0);
    }
    // Estado
    aui_fill_round(&g_cv, 20, 196, PW - 40, 66, 12, P->panel);
    char st[240];
    if (g_op.active)
      snprintf(st, sizeof(st), "%s, %d %%", op_stage(), op_percent());
    else if (g_op.status == 0)
      snprintf(st, sizeof(st), "%s se ha instalado correctamente", pkg);
    else if (!valid)
      snprintf(st, sizeof(st), "Este fichero no es un paquete válido");
    else
      snprintf(st, sizeof(st), "No se pudo instalar");
    text_fit(36, 206, st, PW - 72, g_op.done && g_op.status != 0 ? 0xFFE5533A : P->text, 1);
    if (g_op.active)
      draw_progress(36, 238, PW - 72, op_percent(), g_op.total <= 0, aui__now_ms());
    else if (g_op.status != 0 && valid) {
      char why[300];
      fail_reason(why, sizeof(why), "Motivo: ");
      text_fit(36, 234, why, PW - 72, P->dim, 0);
    } else
      text_fit(36, 234, valid ? "La encontrarás en Aplicaciones." : "Puede estar incompleto. Descárgalo otra vez.", PW - 72,
               P->dim, 0);
    // Botones
    int bx = PW - 24 - 120, by = PH - 20 - 36;
    if (!g_op.active) {
      int can_open = g_op.status == 0 && desktop[0];
      aui_button(&g_cv, P, bx, by, 120, 36, can_open ? "Abrir" : "Cerrar", 1, hover == 0, 0, g_fr);
      if (can_open)
        aui_button(&g_cv, P, bx - 130, by, 120, 36, "Cerrar", 0, hover == 1, 0, g_fr);
    }
    sys_win_blit(g_win, 0, 0, PW, PH, 0, 0, PW, g_cv.px);
    struct pollfd pfd = {-1, 0, 0};
    poll(&pfd, 1, g_op.active ? 60 : 120);
  }
}

// ---------------------------------------------------------------------------
// Ventana de ejecución: .AppImage y otros ejecutables sueltos
// ---------------------------------------------------------------------------
// ¿Es un AppImage (ELF con la marca "AI" + tipo en el byte 8)?
static int is_appimage(const char *file) {
  unsigned char h[11] = {0};
  FILE *f = fopen(file, "r");
  if (!f)
    return 0;
  size_t n = fread(h, 1, sizeof(h), f);
  fclose(f);
  return n == sizeof(h) && h[0] == 0x7f && h[1] == 'E' && h[8] == 'A' && h[9] == 'I';
}

// ¿Tiene ya algún hijo? El arranque de un AppImage se descomprime y luego lanza
// el programa como hijo: hasta entonces no hay nada que ver en pantalla.
static int has_child(int pid) {
  // Los hijos tienen un pid mayor: basta con mirar los siguientes.
  for (int c = pid + 1; c < pid + 200; c++) {
    char p[32], buf[256];
    snprintf(p, sizeof(p), "/proc/%d/stat", c);
    FILE *f = fopen(p, "r");
    if (!f)
      continue;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    char *par = strrchr(buf, ')'); // "pid (comm) estado ppid ..."
    if (par && strlen(par) > 4 && atoi(par + 4) == pid)
      return 1;
  }
  return 0;
}

// Lo que escribe el programa al arrancar, para saber por qué falla.
static char g_run_log[64];
static FILE *open_run_log(void) {
  snprintf(g_run_log, sizeof(g_run_log), "/data/aurora-appimage.log");
  FILE *f = fopen(g_run_log, "w");
  if (!f) {
    snprintf(g_run_log, sizeof(g_run_log), "/tmp/aurora-appimage-%u.log", getuid());
    f = fopen(g_run_log, "w");
  }
  return f;
}

// ---------------------------------------------------------------------------
// Bibliotecas que le faltan a un AppImage: buscarlas, instalarlas y reabrir
// ---------------------------------------------------------------------------
static int g_retry; // ya se instaló algo para este fichero: no volver a ofrecer

// ¿El fallo del registro puede ser de bibliotecas?
static int log_wants_deps(void) {
  static char buf[8192];
  FILE *f = fopen(g_run_log, "r");
  if (!f)
    return 0;
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = 0;
  return strstr(buf, "shared librar") || strstr(buf, "shared object") || strstr(buf, "version `") ||
         strstr(buf, "platform plugin");
}

static void wait_window(const char *base, const char *what, int pct, int indeterminate) {
  winsrv_event_t ev;
  while (sys_win_poll_event(g_win, &ev, 0) > 0) {
  }
  uint64_t now = aui__now_ms();
  const aui_pal_t *P = (sys_theme_get() & 1) ? &AUI_PAL_LIGHT : &AUI_PAL_DARK;
  g_P = P;
  aui_fill(&g_cv, 0, 0, PW, 200, P->bg);
  draw_pkg_icon(28, 28, 64);
  text_fit(112, 30, base, PW - 140, P->text, 1);
  text_fit(112, 30 + g_fb->height + 4, what, PW - 140, P->dim, 0);
  draw_progress(28, 130, PW - 56, pct, indeterminate, now);
  sys_win_blit(g_win, 0, 0, PW, 200, 0, 0, PW, g_cv.px);
  struct pollfd pfd = {-1, 0, 0};
  poll(&pfd, 1, 30);
}

static int sudo_with_password(const char *pass) {
  int p[2];
  if (pipe(p) < 0)
    return 0;
  int c = fork();
  if (c == 0) {
    dup2(p[0], 0);
    close(p[0]);
    close(p[1]);
    execl("/usr/bin/sudo", "sudo", "-S", "-v", (char *)NULL);
    _exit(127);
  }
  close(p[0]);
  if (write(p[1], pass, strlen(pass)) >= 0 && write(p[1], "\n", 1) < 0) {
  }
  close(p[1]);
  int st = 0;
  if (c < 0 || waitpid(c, &st, 0) != c)
    return 0;
  return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

// Deja sudo listo para aurora-pkg. 0 = el usuario canceló o no puede.
static int get_root(void) {
  if (getuid() == 0)
    return 1;
  static char out[256];
  char *argv[] = {"sudo", "-n", "true", NULL};
  if (run_capture(argv, out, sizeof(out)) == 0)
    return 1;
  const char *label = "Escribe tu contraseña para instalarlas";
  for (int i = 0; i < 3; i++) {
    char pass[128] = "";
    aui_prompt_secret = 1;
    int ok = aui_prompt("Contraseña", label, "", "Instalar", pass, sizeof(pass));
    aui_prompt_secret = 0;
    if (!ok)
      return 0;
    ok = sudo_with_password(pass);
    memset(pass, 0, sizeof(pass));
    if (ok)
      return 1;
    label = "Contraseña incorrecta, prueba otra vez";
  }
  return 0;
}

#define MAX_DEPS 16
// Mira qué le falta a la aplicación y lo resuelve. 0 = no era cosa de bibliotecas.
static int fix_deps(const char *file, const char *base) {
  static char out[8192], pkg[MAX_DEPS][80];
  char old_need[96] = "", old_have[96] = "", nopkg[96] = "", newer[64] = "";
  int npkg = 0, len = 0;
  g_win = aui__create_fixed_window(PW, 200 + AUI_TITLEBAR_H, "Revisando la aplicación");
  if (g_win < 0)
    return 0;
  sys_win_set_icon(g_win, "/system/icons/app-tienda.bmp");
  char *argv[] = {"/usr/bin/aurora-appimage-deps", "--maquina", (char *)file, NULL};
  int pid = 0;
  int fd = spawn_pipe(argv, &pid);
  char what[96] = "Buscando qué le falta...";
  while (fd >= 0) {
    struct pollfd pf = {fd, POLLIN, 0};
    if (poll(&pf, 1, 0) > 0) {
      ssize_t r = read(fd, out + len, (size_t)(sizeof(out) - 1 - len));
      if (r <= 0)
        break;
      len += (int)r;
      out[len] = 0;
      char *m = NULL;
      for (char *q = out; (q = strstr(q, "MSG ")) != NULL; q += 4)
        m = q + 4;
      if (m)
        snprintf(what, sizeof(what), "%.*s", (int)strcspn(m, "\n"), m);
    }
    wait_window(base, what, 0, 1);
  }
  if (fd >= 0) {
    close(fd);
    int st = 0;
    waitpid(pid, &st, 0);
  }
  sys_win_destroy(g_win);
  out[len] = 0;
  for (char *s = NULL, *l = strtok_r(out, "\n", &s); l; l = strtok_r(NULL, "\n", &s)) {
    char *a = strchr(l, ' ');
    if (!a)
      continue;
    *a++ = 0;
    char *b = strchr(a, ' ');
    if (b)
      *b++ = 0;
    if (!strcmp(l, "PKG") && npkg < MAX_DEPS) {
      int dup = 0;
      for (int i = 0; i < npkg; i++)
        dup |= !strcmp(pkg[i], a);
      if (!dup)
        snprintf(pkg[npkg++], sizeof(pkg[0]), "%s", a);
    } else if (!strcmp(l, "OLD") && b) {
      snprintf(old_need, sizeof(old_need), "%s", a);
      snprintf(old_have, sizeof(old_have), "%s", b);
    } else if (!strcmp(l, "NOPKG")) {
      snprintf(nopkg, sizeof(nopkg), "%s", a);
    } else if (!strcmp(l, "SYS")) {
      snprintf(newer, sizeof(newer), "%s", a);
    }
  }

  char h[160], body[420];
  snprintf(h, sizeof(h), "No se pudo abrir %s", base);
  if (newer[0] || old_need[0] || nopkg[0]) {
    if (newer[0])
      snprintf(body, sizeof(body),
               "Pide %s: es para un sistema más nuevo. Aurora usa la base de Ubuntu 24.04; "
               "descarga una versión de la aplicación para 24.04.",
               newer);
    else if (old_need[0])
      snprintf(body, sizeof(body),
               "La versión no coincide: pide %s y en Ubuntu 24.04 solo existe %s. "
               "Descarga la versión de la aplicación para Ubuntu 24.04.",
               old_need, old_have);
    else
      snprintf(body, sizeof(body), "Le falta %s y ningún paquete de Ubuntu 24.04 la trae.", nopkg);
    aui_error(h, body);
    return 1;
  }
  if (!npkg)
    return 0;

  int n = snprintf(body, sizeof(body), "Le faltan bibliotecas del sistema: ");
  for (int i = 0; i < npkg && n < (int)sizeof(body) - 90; i++)
    n += snprintf(body + n, sizeof(body) - n, "%s%s", i ? ", " : "", pkg[i]);
  if (g_retry) { // ya se instaló y sigue faltando: no insistir
    aui_error(h, body);
    return 1;
  }
  snprintf(body + n, sizeof(body) - n, ". ¿Instalarlas y abrir la aplicación?");
  if (!aui_confirm("Faltan bibliotecas", body, "Cancelar", "Instalar") || !get_root())
    return 1;

  g_win = aui__create_fixed_window(PW, 200 + AUI_TITLEBAR_H, "Instalando bibliotecas");
  if (g_win < 0)
    return 1;
  sys_win_set_icon(g_win, "/system/icons/app-tienda.bmp");
  static char *iargv[MAX_DEPS + 3];
  iargv[0] = "aurora-pkg";
  iargv[1] = "install";
  for (int i = 0; i < npkg; i++)
    iargv[2 + i] = pkg[i];
  iargv[2 + npkg] = NULL;
  op_start("Instalando", base, iargv);
  while (g_op.active) {
    op_pump();
    char st[128];
    snprintf(st, sizeof(st), "%s...  %d %%", op_stage(), op_percent());
    wait_window(base, st, op_percent(), g_op.total <= 0);
  }
  sys_win_destroy(g_win);
  if (g_op.status != 0) {
    fail_reason(body, sizeof(body), "No se pudieron instalar");
    aui_error(h, body);
    return 1;
  }
  execl("/usr/bin/tienda", "tienda", "--ejecutar", file, "--reintento", (char *)NULL);
  return 1;
}

// La línea del registro que explica el fallo. Los avisos de GLib/GTK
// (CRITICAL, WARNING) salen aunque todo vaya bien y no dicen nada.
static const char *cause_line(char *tail) {
  static const char *const keys[] = {"rror", "ailed", "BadDrawable", "BadMatch", "BadValue",
                                     "Segmentation", "Aborted", "annot ", "terminate called"};
  const char *found = NULL;
  for (char *s = NULL, *l = strtok_r(tail, "\n", &s); l; l = strtok_r(NULL, "\n", &s)) {
    if (strstr(l, "CRITICAL") || strstr(l, "WARNING"))
      continue;
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
      if (strstr(l, keys[i])) {
        found = l;
        break;
      }
  }
  return found;
}

// Cómo terminó ("señal 11" o "código 1"), para el aviso y para el registro.
static char g_how[32];
static void note_exit(int st) {
  if (WIFEXITED(st))
    snprintf(g_how, sizeof(g_how), "código %d", WEXITSTATUS(st));
  else
    snprintf(g_how, sizeof(g_how), "señal %d", st & 0x7f);
  FILE *f = fopen(g_run_log, "a");
  if (f) {
    fprintf(f, "\n[aurora] el programa terminó con %s\n", g_how);
    fclose(f);
  }
}

static void run_failed(const char *file, const char *base) {
  if (is_appimage(file) && log_wants_deps() && fix_deps(file, base))
    return;
  // Del registro: la biblioteca que falta o, si no, la línea que explica el fallo.
  static char tail[4096];
  char why[220];
  snprintf(why, sizeof(why), "El programa terminó al arrancar (%s).\nRegistro: %s", g_how, g_run_log);
  FILE *f = fopen(g_run_log, "r");
  if (f) {
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, len > (long)sizeof(tail) - 1 ? len - (long)(sizeof(tail) - 1) : 0, SEEK_SET);
    size_t n = fread(tail, 1, sizeof(tail) - 1, f);
    fclose(f);
    tail[n] = 0;
    char *lib = strstr(tail, "error while loading shared libraries: ");
    const char *cause;
    if (lib) {
      lib += strlen("error while loading shared libraries: ");
      char *end = strchr(lib, ':');
      if (end)
        *end = 0;
      snprintf(why, sizeof(why), "Falta la biblioteca %s.\nRegistro: %s", lib, g_run_log);
    } else if ((cause = cause_line(tail)) != NULL) {
      snprintf(why, sizeof(why), "Terminó con %s: %.100s\nRegistro: %s", g_how, cause, g_run_log);
    }
  }
  char h[160];
  snprintf(h, sizeof(h), "No se pudo abrir %s", base);
  aui_error(h, why);
}

static int run_exec(const char *file) {
  const char *base = strrchr(file, '/');
  base = base ? base + 1 : file;
  chmod(file, 0755);
  int appimage = is_appimage(file);
  g_win = aui__create_fixed_window(PW, 200 + AUI_TITLEBAR_H, "Abriendo aplicación");
  if (g_win < 0)
    return 1;
  sys_win_set_icon(g_win, "/system/icons/app-tienda.bmp");
  g_cv.px = (uint32_t *)malloc((size_t)PW * 200 * 4);
  g_cv.w = PW;
  g_cv.h = 200;
  if (!g_cv.px)
    return 1;
  aui_dlg_accent = ACCENT;
  FILE *lf = open_run_log();
  int log = lf ? fileno(lf) : -1;
  int pid = fork();
  if (pid == 0) {
    int nul = open("/dev/null", O_RDWR);
    if (nul >= 0) {
      dup2(nul, 0);
      dup2(log >= 0 ? log : nul, 1);
      dup2(log >= 0 ? log : nul, 2);
    }
    // --directo: sin él, aurora-run vuelve a mandar los .AppImage aquí y se
    // abre una ventana tras otra sin fin.
    execl("/usr/bin/aurora-run", "aurora-run", "--directo", "--", file, (char *)NULL);
    _exit(127);
  }
  if (lf)
    fclose(lf);
  if (pid < 0) {
    sys_win_destroy(g_win);
    aui_error("No se pudo abrir la aplicación", "No hay memoria para crear el proceso.");
    return 1;
  }
  uint64_t t0 = aui__now_ms(), shown = 0, checked = 0;
  int st = 0;
  for (;;) {
    winsrv_event_t ev;
    while (sys_win_poll_event(g_win, &ev, 0) > 0)
      if (ev.type == WINSRV_EV_CLOSE) {
        sys_win_destroy(g_win);
        _exit(0);
      }
    uint64_t now = aui__now_ms();
    if (waitpid(pid, &st, WNOHANG) == pid) {
      sys_win_destroy(g_win);
      if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        note_exit(st);
        run_failed(file, base);
        _exit(1);
      }
      _exit(0);
    }
    if (!shown && now - checked > 500) {
      checked = now;
      if (!appimage || has_child(pid))
        shown = now;
    }
    // Ya está en marcha: un margen para que salga su ventana (máximo 2 min).
    if ((shown && now - shown > 6000) || now - t0 > 120000)
      break;
    const aui_pal_t *P = (sys_theme_get() & 1) ? &AUI_PAL_LIGHT : &AUI_PAL_DARK;
    g_P = P;
    aui_fill(&g_cv, 0, 0, PW, 200, P->bg);
    draw_pkg_icon(28, 28, 64);
    text_fit(112, 30, base, PW - 140, P->text, 1);
    aui_text(&g_cv, 112, 30 + g_fb->height + 4,
             appimage && !shown ? "Descomprimiendo la aplicación..." : "Abriendo la aplicación...",
             P->dim, g_fr);
    draw_progress(28, 130, PW - 56, 0, 1, now);
    sys_win_blit(g_win, 0, 0, PW, 200, 0, 0, PW, g_cv.px);
    struct pollfd pfd = {-1, 0, 0};
    poll(&pfd, 1, 30);
  }
  sys_win_destroy(g_win);
  // Sin ventana, pero atento: si cae en los primeros minutos hay que decirlo.
  while (waitpid(pid, &st, 0) < 0) {
    if (errno != EINTR)
      _exit(0);
  }
  if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
    note_exit(st); // aunque haya pasado mucho rato, que quede en el registro
    if (aui__now_ms() - t0 < 120000)
      run_failed(file, base);
  }
  _exit(0);
}

// ---------------------------------------------------------------------------
int main(int argc, char **argv) {
  g_fr = font_system_ui();
  g_fb = font_system_ui_bold();
  if (!g_fr || !g_fb)
    return 1;
  if (argc >= 3 && !strcmp(argv[1], "--paquete"))
    return run_package(argv[2]);
  if (argc >= 3 && !strcmp(argv[1], "--ejecutar")) {
    g_retry = argc >= 4 && !strcmp(argv[3], "--reintento");
    return run_exec(argv[2]);
  }
  if (argc >= 3 && !strcmp(argv[1], "--instalar")) {
    static char *a[] = {"aurora-pkg", "install", NULL, NULL};
    a[2] = argv[2];
    execvp("aurora-pkg", a);
    return 127;
  }
  return run_store();
}
