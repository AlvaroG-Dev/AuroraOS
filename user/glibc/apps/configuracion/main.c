// user/glibc/apps/configuracion/main.c
//
// Configuración de Aurora OS. Secciones en la barra lateral:
//   - Apariencia: modo claro u oscuro del escritorio (ASYS_THEME_SET; el
//     compositor lo guarda en /data/aurora-theme).
//   - Fondo: fondos de /system/wallpapers en miniatura o "Automático" (el del
//     modo); ASYS_WALLPAPER_SET, que el sistema recuerda en /data.
//   - Pantalla: resolución actual del framebuffer.
//   - Red: interfaces (/proc/net/dev) con su IPv4 (SIOCGIFADDR), estado y
//     tráfico.
//   - Bluetooth: dispositivos emparejados y conectados, busqueda y emparejado
//     (servicio aurora-bt; ver Plan_Bluetooth.md).
//   - Almacenamiento: sistemas de ficheros montados (/proc/mounts + statfs)
//     con barra de uso.
//   - Acerca de: nombre del equipo (editable: sethostname y
//     /data/aurora-hostname, que el sistema lee al arrancar), versión,
//     procesador (/proc/cpuinfo), núcleos, memoria y tiempo encendido.
// Teclado: flechas arriba/abajo cambian de sección. Argumentos: el nombre o
// número de una sección para abrirla; --claro / --oscuro cambian el modo y
// --fondo [RUTA.bmp] el fondo, sin abrir ventana. Colores sólidos; el gris
// pizarra de su icono como color propio; sigue el modo claro/oscuro.

// Recortar nombres largos a la columna es intencionado.
#pragma GCC diagnostic ignored "-Wformat-truncation"

#define syscall aurora_syscall
#define puts aurora_puts_userlib
#define printf aurora_printf_userlib

#include "../../../lib/env.h"
#include "../../../lib/file.h"
#include "../../../lib/font_system.h"
#include "../../../lib/malloc.h"
#include "../../../lib/process.h"
#include "../../../lib/string.h"
#include "../../../lib/image_dec.h"
#include "../../../lib/text_aa.h"
#include "../../../syscall.h"
#include <stdlib.h>
#include <time.h>

#undef puts
#undef printf
#include <stdio.h>

#include "../../../lib/font_system.c"
#include "../../../lib/aurora_ui.h"
#include "../../../lib/aurora_icons.h"
#include "../../../lib/aurora_uiprefs.h"
#include "../../../lib/aurora_dialogs.h"
#include "../../../lib/aurora_sudo.h"

extern void _exit(int status) __attribute__((noreturn));
char *strstr(const char *haystack, const char *needle);

// El lienzo es más alto que la ventana (g_vh): lo que no cabe se ve con la
// rueda, así ninguna sección se queda cortada.
static aui_canvas_t cv;
static int g_vh, g_pscroll, g_pmax; // alto visible y desplazamiento de la sección
static int g_mx = -1, g_my = -1;    // puntero, en coordenadas de la sección
#define EXTRA_H 700
#define WIN_W cv.w
#define WIN_H g_vh
#define CW (WIN_W - CX - 28 > 860 ? 860 : WIN_W - CX - 28) // ancho de las tarjetas
#define TITLEBAR_H 38 // = AURORA_TITLEBAR_HEIGHT (kernel/gfx/theme.h)
#define SIDE_W 220
#define CX (SIDE_W + 28) // margen izquierdo del contenido
#define SYS_SOCKET_N 41
#define SYS_SETHOSTNAME_N 170
#define SYS_STATFS_N 137

typedef struct {
  uint32_t bg, side, line, card, text, dim, accent, sel, sel_text, ok, warn;
} palette_t;

static const palette_t PAL_DARK = {0xFF1E1E1E, 0xFF262628, 0xFF38383B, 0xFF2A2A2D,
                                   0xFFFFFFFF, 0xFFA3A3A8, 0xFF8A94A6, 0xFF3A3A3E,
                                   0xFFFFFFFF, 0xFF3FCF8E, 0xFFFFB020};
static const palette_t PAL_LIGHT = {0xFFF4F7F5, 0xFFFFFFFF, 0xFFDCE2DF, 0xFFFFFFFF,
                                    0xFF14211B, 0xFF5F6E66, 0xFF59606B, 0xFFDCE6E0,
                                    0xFF1B1F26, 0xFF1F9D63, 0xFFC77700};
static const palette_t *P = &PAL_DARK;

#define g_px cv.px
static const font_aa_t *g_font;
static int g_win = -1;
static int g_dirty = 1;
static uint32_t g_theme_seen;
static char g_msg[128];

enum { S_APARIENCIA, S_FONDO, S_BARRA, S_PANTALLA, S_SONIDO, S_RED, S_WIFI, S_BT, S_FW, S_DISP, S_BATERIA, S_HORA,
       S_ALMAC, S_ACTUAL, S_ACERCA, S_COUNT };
static const char *k_sections[S_COUNT] = {"Apariencia", "Fondo", "Barra superior", "Pantalla", "Sonido", "Red", "Wi-Fi",
                                          "Bluetooth", "Cortafuegos", "Dispositivos", "Batería", "Fecha y hora",
                                          "Almacenamiento", "Actualizaciones", "Acerca de"};
// Cada sección con su color (el verde aurora es solo de la identidad).
static const uint32_t k_sec_col[S_COUNT] = {0xFF8B5CF6, 0xFFFF7A59, 0xFF0891B2, 0xFF6366F1, 0xFFEC4899, 0xFF0EA5E9, 0xFF3B82F6,
                                            0xFF2563EB, 0xFFEF4444, 0xFFF59E0B, 0xFF22C55E, 0xFFE11D48,
                                            0xFF64748B, 0xFF14B8A6, 0xFF475569};
#define G_ETH S_COUNT
#define G_LO (S_COUNT + 1)
#define HEAD_Y 24 // título de la sección
#define BODY_Y 84 // primera tarjeta, bajo el título y su explicación
static int g_sec = S_APARIENCIA;
// Para qué sirve cada sección, bajo su título.
static const char *k_sec_desc[S_COUNT] = {
    "Modo claro u oscuro y estilo de las ventanas", "La imagen de fondo del escritorio",
    "Qué se muestra en la barra de arriba", "Brillo y resolución", "Volumen y dispositivos de salida",
    "Estado de las conexiones por cable y direcciones", "Redes inalámbricas cercanas", "Teclados, ratones y altavoces inalámbricos",
    "Qué conexiones pueden entrar en este equipo", "El hardware detectado y su controlador", "Carga, salud y ahorro de energía",
    "Zona horaria, formato y ajuste automático", "Espacio usado en cada disco", "Versiones nuevas de AuroraOS",
    "Este equipo y la versión del sistema"};

static uint64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

// ---- Lectura de ficheros pequeños (/proc) ----
static int read_small(const char *path, char *buf, int cap) {
  int fd = (int)syscall(SYS_OPENAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)path,
                        (uint64_t)O_RDONLY, 0, 0);
  if (fd < 0) {
    buf[0] = 0;
    return -1;
  }
  int n = 0;
  while (n < cap - 1) {
    long r = syscall(SYS_READ, (uint64_t)fd, (uint64_t)(buf + n), (uint64_t)(cap - 1 - n), 0, 0);
    if (r <= 0)
      break;
    n += (int)r;
  }
  buf[n] = 0;
  syscall(SYS_CLOSE, (uint64_t)fd, 0, 0, 0, 0);
  return n;
}

static void fmt_bytes(char *out, size_t cap, uint64_t b) {
  const char *u[] = {"B", "KB", "MB", "GB", "TB"};
  int i = 0;
  double v = (double)b;
  while (v >= 1024 && i < 4) {
    v /= 1024;
    i++;
  }
  if (i == 0)
    snprintf(out, cap, "%llu B", (unsigned long long)b);
  else
    snprintf(out, cap, v < 10 ? "%.1f %s" : "%.0f %s", v, u[i]);
  for (; *out; out++) // coma decimal
    if (*out == '.')
      *out = ',';
}

// ---- Datos del sistema ----
static char g_cpu_model[96] = "Desconocido";
static int g_ncpu = 1;
static char g_version[128];
static char g_hostname[64];
static aurora_sysinfo_t g_si;

static void load_static_info(void) {
  static char buf[16384];
  if (read_small("/proc/cpuinfo", buf, sizeof(buf)) > 0) {
    char *m = strstr(buf, "model name");
    if (m && (m = strchr(m, ':'))) {
      m += 2;
      int n = 0;
      while (m[n] && m[n] != '\n' && n < (int)sizeof(g_cpu_model) - 1)
        n++;
      memcpy(g_cpu_model, m, n);
      g_cpu_model[n] = 0;
      // Espacios dobles de la cadena de marca de Intel.
      for (char *p = g_cpu_model; *p; p++)
        while (p[0] == ' ' && p[1] == ' ')
          memmove(p, p + 1, strlen(p));
    }
  }
  if (read_small("/proc/version", g_version, sizeof(g_version)) > 0) {
    char *nl = strchr(g_version, '\n');
    if (nl)
      *nl = 0;
    char *par = strstr(g_version, " (");
    if (par)
      *par = 0; // "AuroraOS version 0.1.0"
  }
}

static void load_hostname(void) {
  struct {
    char f[6][65];
  } u;
  if (syscall(SYS_UNAME, (uint64_t)&u, 0, 0, 0, 0) == 0)
    snprintf(g_hostname, sizeof(g_hostname), "%s", u.f[1]);
}

// Interfaces de red.
typedef struct {
  char name[16];
  uint64_t rx, tx;
  uint32_t ip;
  int have_ip;
  uint32_t gw; // puerta de enlace (ruta por omisión), 0 = ninguna
  char mac[20];
} netif_row_t;
static char g_dns[40];
static netif_row_t g_if[8];
static int g_nif;

struct ifreq_s {
  char name[16];
  union {
    struct {
      uint16_t family;
      uint16_t port;
      uint32_t addr;
      uint8_t zero[8];
    } sin;
    uint8_t raw[24];
  } u;
};

static void load_net(void) {
  static char buf[4096];
  g_nif = 0;
  if (read_small("/proc/net/dev", buf, sizeof(buf)) <= 0)
    return;
  int sd = (int)syscall(SYS_SOCKET_N, 2 /* AF_INET */, 2 /* SOCK_DGRAM */, 0, 0, 0);
  char *line = buf;
  int ln = 0;
  while (line && *line && g_nif < 8) {
    char *nl = strchr(line, '\n');
    if (nl)
      *nl = 0;
    if (ln++ >= 2) {
      char *colon = strchr(line, ':');
      if (colon) {
        *colon = 0;
        char *nm = line;
        while (*nm == ' ')
          nm++;
        netif_row_t *r = &g_if[g_nif];
        memset(r, 0, sizeof(*r));
        snprintf(r->name, sizeof(r->name), "%s", nm);
        // bytes packets errs drop fifo frame compressed multicast | bytes ...
        char *p = colon + 1;
        uint64_t v[9];
        for (int i = 0; i < 9; i++)
          v[i] = strtoull(p, &p, 10);
        r->rx = v[0];
        r->tx = v[8];
        if (sd >= 0) {
          struct ifreq_s q;
          memset(&q, 0, sizeof(q));
          snprintf(q.name, sizeof(q.name), "%s", r->name);
          if (syscall(SYS_IOCTL, (uint64_t)sd, 0x8915 /* SIOCGIFADDR */, (uint64_t)&q, 0, 0) == 0) {
            r->ip = q.u.sin.addr;
            r->have_ip = r->ip != 0;
          }
          memset(&q.u, 0, sizeof(q.u));
          if (syscall(SYS_IOCTL, (uint64_t)sd, 0x8927 /* SIOCGIFHWADDR */, (uint64_t)&q, 0, 0) == 0) {
            const uint8_t *m = &q.u.raw[2];
            if (m[0] | m[1] | m[2] | m[3] | m[4] | m[5])
              snprintf(r->mac, sizeof(r->mac), "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2],
                       m[3], m[4], m[5]);
          }
        }
        g_nif++;
      }
    }
    line = nl ? nl + 1 : NULL;
  }
  if (sd >= 0)
    syscall(SYS_CLOSE, (uint64_t)sd, 0, 0, 0, 0);
  // Puerta de enlace: /proc/net/route (destino 0.0.0.0, hex del host).
  static char rt[2048];
  if (read_small("/proc/net/route", rt, sizeof(rt)) > 0) {
    int first = 1;
    for (char *l = rt; l && *l;) {
      char *nl = strchr(l, '\n');
      if (nl)
        *nl = 0;
      char ifn[16];
      unsigned dst, gw;
      if (!first && sscanf(l, "%15s %x %x", ifn, &dst, &gw) == 3 && dst == 0 && gw != 0)
        for (int i = 0; i < g_nif; i++)
          if (!strcmp(g_if[i].name, ifn))
            g_if[i].gw = gw;
      first = 0;
      l = nl ? nl + 1 : NULL;
    }
  }
  // DNS: primer "nameserver" de /etc/resolv.conf
  g_dns[0] = 0;
  static char rc[512];
  if (read_small("/etc/resolv.conf", rc, sizeof(rc)) > 0) {
    char *p = strstr(rc, "nameserver");
    if (p) {
      p += 10;
      while (*p == ' ' || *p == '\t')
        p++;
      int n = 0;
      while (p[n] && p[n] != '\n' && n < (int)sizeof(g_dns) - 1) {
        g_dns[n] = p[n];
        n++;
      }
      g_dns[n] = 0;
    }
  }
}

// Montajes.
typedef struct {
  char dev[48], dir[64], type[16];
  uint64_t total, used;
  int have, ro;
} mount_row_t;
static mount_row_t g_mnt[12];
static int g_nmnt;

struct statfs_s {
  int64_t type, bsize;
  uint64_t blocks, bfree, bavail, files, ffree;
  int32_t fsid[2];
  int64_t namelen, frsize, flags, spare[4];
};

static int virtual_fs(const char *t) {
  static const char *v[] = {"proc", "procfs", "sysfs", "devtmpfs", "devpts", "tmpfs",
                            "ramfs", "cgroup", "cgroup2", "debugfs", "devfs",
                            "securityfs", "pstore", "mqueue", "fusectl", "bpf"};
  for (unsigned i = 0; i < sizeof(v) / sizeof(v[0]); i++)
    if (!strcmp(t, v[i]))
      return 1;
  return 0;
}

static void load_mounts(void) {
  static char buf[8192];
  g_nmnt = 0;
  if (read_small("/proc/mounts", buf, sizeof(buf)) <= 0)
    return;
  char *line = buf;
  while (line && *line && g_nmnt < 12) {
    char *nl = strchr(line, '\n');
    if (nl)
      *nl = 0;
    char dev[128], dir[128], type[32], opts[128] = "";
    if (sscanf(line, "%127s %127s %31s %127s", dev, dir, type, opts) >= 3 &&
        (!virtual_fs(type) || !strcmp(dir, "/") || !strcmp(dir, "/tmp"))) {
      int dup = 0;
      for (int i = 0; i < g_nmnt; i++)
        dup |= !strcmp(g_mnt[i].dir, dir);
      if (!dup) {
        mount_row_t *m = &g_mnt[g_nmnt];
        memset(m, 0, sizeof(*m));
        snprintf(m->dev, sizeof(m->dev), "%s", dev);
        snprintf(m->dir, sizeof(m->dir), "%s", dir);
        snprintf(m->type, sizeof(m->type), "%s", type);
        m->ro = !strncmp(opts, "ro", 2) && (opts[2] == 0 || opts[2] == ',');
        if (!strcmp(type, "iso9660") || !strcmp(type, "tarfs"))
          m->ro = 1;
        struct statfs_s sf;
        memset(&sf, 0, sizeof(sf));
        if (syscall(SYS_STATFS_N, (uint64_t)dir, (uint64_t)&sf, 0, 0, 0) == 0 && sf.blocks) {
          uint64_t bs = sf.frsize ? (uint64_t)sf.frsize : (uint64_t)sf.bsize;
          m->total = sf.blocks * bs;
          m->used = (sf.blocks - sf.bfree) * bs;
          m->have = 1;
        }
        g_nmnt++;
      }
    }
    line = nl ? nl + 1 : NULL;
  }
}

// ---- Bluetooth (servicio aurora-bt: /run/aurora-bt, /data/aurora-bt) ----
#define BT_MAX 24
typedef struct {
  char addr[20];
  char name[48];
  char kind[16];
  int rssi;
  int paired, connected;
} bt_row_t;
static bt_row_t g_bt[BT_MAX];
static int g_nbt;
static int g_bt_have_ctrl;
static int g_bt_scan_pid, g_bt_pair_pid;
static char g_bt_status[96];
static char g_bt_passkey[16];

static bt_row_t *bt_find(const char *addr) {
  for (int i = 0; i < g_nbt; i++)
    if (!strcmp(g_bt[i].addr, addr))
      return &g_bt[i];
  if (g_nbt == BT_MAX)
    return NULL;
  bt_row_t *r = &g_bt[g_nbt++];
  memset(r, 0, sizeof(*r));
  snprintf(r->addr, sizeof(r->addr), "%s", addr);
  return r;
}

// Como read_small, pero con la salida de `sudo -n <orden> <arg>`.
static int read_admin(const char *cmd, const char *arg, char *buf, int cap) {
  int p[2];
  if (pipe(p) < 0)
    return -1;
  int c = fork();
  if (c == 0) {
    dup2(p[1], 1);
    close(p[0]);
    close(p[1]);
    execl("/usr/bin/sudo", "sudo", "-n", cmd, arg, (char *)NULL);
    _exit(127);
  }
  close(p[1]);
  int n = 0, r;
  while (n < cap - 1 && (r = (int)read(p[0], buf + n, (size_t)(cap - 1 - n))) > 0)
    n += r;
  close(p[0]);
  buf[n] = 0;
  int st;
  if (c > 0)
    waitpid(c, &st, 0);
  return n;
}

static void load_bt(void) {
  static char buf[8192];
  char cur[32] = "-";
  g_nbt = 0;
  g_bt_have_ctrl = read_small("/run/aurora-bt/state", buf, sizeof(buf)) >= 0;
  if (g_bt_have_ctrl)
    sscanf(buf, "%31s", cur);
  // emparejados: lineas "AA:BB:CC:DD:EE:FF <clave>"
  const char *paths[2] = {"/data/aurora-bt/keys", "/run/aurora-bt/keys"};
  for (int k = 0; k < 2; k++) {
    if (getuid() ? k || read_admin("/usr/bin/aurora-bt", "list", buf, sizeof(buf)) <= 0
                 : read_small(paths[k], buf, sizeof(buf)) <= 0)
      continue;
    for (char *l = buf; l && *l;) {
      char *nl = strchr(l, '\n');
      if (nl)
        *nl = 0;
      if (strlen(l) >= 17 && l[2] == ':') {
        char a[20];
        memcpy(a, l, 17);
        a[17] = 0;
        bt_row_t *r = bt_find(a);
        if (r) {
          r->paired = 1;
          r->connected = !strcmp(a, cur);
        }
      }
      l = nl ? nl + 1 : NULL;
    }
  }
  // encontrados en la ultima busqueda (columnas fijas de `aurora-bt scan`)
  if (read_small("/run/aurora-bt/scan.txt", buf, sizeof(buf)) > 0) {
    for (char *l = buf; l && *l;) {
      char *nl = strchr(l, '\n');
      if (nl)
        *nl = 0;
      if (strlen(l) >= 43 && l[2] == ':') {
        char a[20];
        memcpy(a, l, 17);
        a[17] = 0;
        bt_row_t *r = bt_find(a);
        if (r) {
          snprintf(r->kind, sizeof(r->kind), "%.12s", l + 19);
          for (int i = (int)strlen(r->kind) - 1; i >= 0 && r->kind[i] == ' '; i--)
            r->kind[i] = 0;
          r->rssi = atoi(l + 33);
          snprintf(r->name, sizeof(r->name), "%s", l + 43);
        }
      }
      l = nl ? nl + 1 : NULL;
    }
  }
  g_bt_status[0] = 0;
  if (read_small("/run/aurora-bt/pair-status", g_bt_status, sizeof(g_bt_status)) > 0) {
    char *nl = strchr(g_bt_status, '\n');
    if (nl)
      *nl = 0;
  }
  g_bt_passkey[0] = 0;
  if (g_bt_pair_pid > 0 && read_small("/run/aurora-bt/passkey", g_bt_passkey, sizeof(g_bt_passkey)) > 0) {
    char *nl = strchr(g_bt_passkey, '\n');
    if (nl)
      *nl = 0;
  }
  // procesos hijos terminados
  int st;
  if (g_bt_scan_pid > 0 && waitpid(g_bt_scan_pid, &st, 1) == g_bt_scan_pid)
    g_bt_scan_pid = 0;
  if (g_bt_pair_pid > 0 && waitpid(g_bt_pair_pid, &st, 1) == g_bt_pair_pid)
    g_bt_pair_pid = 0;
}

static int bt_run(const char *a1, const char *a2, const char *a3) {
  // El controlador es de root: sudo deja pasar esta orden sin contraseña.
  char *argv[8] = {"sudo", "-n", "/usr/bin/aurora-bt", (char *)a1, (char *)a2, (char *)a3, NULL};
  int argc = a3 ? 6 : a2 ? 5 : 4;
  return getuid() ? spawn_args("/usr/bin/sudo", argv, argc)
                  : spawn_args("/usr/bin/aurora-bt", argv + 2, argc - 2);
}


// ---- Wi-Fi (/dev/aurora-wifi; redes guardadas, CLI y servicio: aurora-wifi) ----
#define WF_MAX 64
typedef struct {
  char ssid[40], sec[12];
  int freq, sig, known;
} wf_row_t;
static wf_row_t g_wf[WF_MAX];
static int g_nwf;
static int g_wf_dev; // existe /dev/aurora-wifi
static char g_wf_state[16], g_wf_iface[16], g_wf_ssid[40], g_wf_err[96];
static char g_known[16][40];
static int g_nknown;
static int g_wf_pid; // hijo aurora-wifi en curso
static int g_wf_connecting; // ese hijo está conectando a g_wf_target
static char g_wf_target[40], g_wf_fail[96]; // último intento y por qué falló
static char g_wf_sel[40]; // red elegida (pide clave)
static int g_pw_edit;
static char g_pw[64];
static int g_wf_page;

static int wf_known(const char *ssid) {
  for (int i = 0; i < g_nknown; i++)
    if (!strcmp(g_known[i], ssid))
      return 1;
  return 0;
}

static void load_known(void) {
  static char buf[2048];
  g_nknown = 0;
  if (getuid() ? read_admin("/usr/bin/aurora-wifi", "known", buf, sizeof(buf)) <= 0
               : read_small("/data/aurora-wifi/known", buf, sizeof(buf)) <= 0)
    return;
  for (char *l = buf; l && *l && g_nknown < 16;) {
    char *nl = strchr(l, '\n');
    if (nl)
      *nl = 0;
    char *tab = strchr(l, '\t');
    if (tab)
      *tab = 0;
    if (*l)
      snprintf(g_known[g_nknown++], sizeof(g_known[0]), "%s", l);
    l = nl ? nl + 1 : NULL;
  }
}

static void load_wifi(void) {
  static char buf[8192];
  g_nwf = 0;
  g_wf_state[0] = g_wf_iface[0] = g_wf_ssid[0] = g_wf_err[0] = 0;
  g_wf_dev = read_small("/dev/aurora-wifi", buf, sizeof(buf)) >= 0;
  load_known();
  if (g_wf_dev) {
    for (char *l = buf; l && *l;) {
      char *nl = strchr(l, '\n');
      if (nl)
        *nl = 0;
      if (!strncmp(l, "state ", 6))
        snprintf(g_wf_state, sizeof(g_wf_state), "%s", l + 6);
      else if (!strncmp(l, "error ", 6))
        snprintf(g_wf_err, sizeof(g_wf_err), "%s", l + 6);
      else if (!strncmp(l, "iface ", 6))
        snprintf(g_wf_iface, sizeof(g_wf_iface), "%s", l + 6);
      else if (!strncmp(l, "ssid ", 5))
        snprintf(g_wf_ssid, sizeof(g_wf_ssid), "%s", l + 5);
      else if (!strncmp(l, "bss ", 4)) {
        // bss <mac> <freq> <dBm> <seg> <ssid...>
        char *p = l + 4;
        while (*p && *p != ' ')
          p++;
        char *e;
        long freq = strtol(p, &e, 10);
        long sig = strtol(e, &e, 10);
        while (*e == ' ')
          e++;
        char sec[12];
        int k = 0;
        while (*e && *e != ' ' && k < 11)
          sec[k++] = *e++;
        sec[k] = 0;
        while (*e == ' ')
          e++;
        if (*e) { // sin nombre = red oculta: no se lista
          int at = -1;
          for (int i = 0; i < g_nwf; i++)
            if (!strcmp(g_wf[i].ssid, e))
              at = i;
          if (at < 0 && g_nwf < WF_MAX)
            at = g_nwf++;
          else if (at < 0) { // lista llena: fuera la más débil si esta es mejor
            int weak = 0;
            for (int i = 1; i < g_nwf; i++)
              if (g_wf[i].sig < g_wf[weak].sig)
                weak = i;
            if (sig > g_wf[weak].sig)
              at = weak;
          } else if (at >= 0 && g_wf[at].sig >= sig)
            at = -1;
          if (at >= 0) {
            wf_row_t *r = &g_wf[at];
            snprintf(r->ssid, sizeof(r->ssid), "%s", e);
            snprintf(r->sec, sizeof(r->sec), "%s", sec);
            r->freq = (int)freq;
            r->sig = (int)sig;
            r->known = wf_known(r->ssid);
          }
        }
      }
      l = nl ? nl + 1 : NULL;
    }
    for (int i = 1; i < g_nwf; i++) { // más señal primero
      wf_row_t t = g_wf[i];
      int j = i - 1;
      while (j >= 0 && g_wf[j].sig < t.sig) {
        g_wf[j + 1] = g_wf[j];
        j--;
      }
      g_wf[j + 1] = t;
    }
  }
  int st = 0, r = g_wf_pid > 0 ? (int)waitpid(g_wf_pid, &st, 1) : 0;
  if (r != 0 && g_wf_pid > 0) { // terminó (o ya no existe)
    g_wf_pid = 0;
    if (g_wf_connecting) {
      g_wf_connecting = 0;
      if (g_msg[0] && !strncmp(g_msg, "Conectando", 10))
        g_msg[0] = 0;
      if (r > 0 && st != 0 && strcmp(g_wf_state, "connected"))
        snprintf(g_wf_fail, sizeof(g_wf_fail), "%s",
                 !strcmp(g_wf_state, "failed") && g_wf_err[0]
                     ? g_wf_err
                     : "No se pudo iniciar. Pulsa Buscar y comprueba la clave.");
    }
  }
  if (g_wf_connecting) { // el driver aún no ha cambiado de estado
    if (strcmp(g_wf_state, "handshake") && strcmp(g_wf_state, "connected")) {
      snprintf(g_wf_state, sizeof(g_wf_state), "connecting");
      snprintf(g_wf_ssid, sizeof(g_wf_ssid), "%s", g_wf_target);
    }
  } else if (g_wf_fail[0]) {
    if (!strcmp(g_wf_state, "connected")) {
      g_wf_fail[0] = 0;
    } else {
      snprintf(g_wf_state, sizeof(g_wf_state), "failed");
      snprintf(g_wf_err, sizeof(g_wf_err), "%s", g_wf_fail);
    }
  }
}

static int wf_busy(void) {
  return g_wf_pid > 0 || !strcmp(g_wf_state, "scanning") || !strcmp(g_wf_state, "connecting") ||
         !strcmp(g_wf_state, "handshake");
}

static int wf_run(const char *a1, const char *a2, const char *a3) {
  if (getuid()) { // conectar es de root: sudo lo deja pasar sin contraseña
    char *s[7] = {"sudo", "-n", "/usr/bin/aurora-wifi", (char *)a1, (char *)a2, (char *)a3, NULL};
    return spawn_args("/usr/bin/sudo", s, a3 ? 6 : a2 ? 5 : 4);
  }
  char *argv[6] = {"bash", "/usr/bin/aurora-wifi", (char *)a1, (char *)a2, (char *)a3, NULL};
  int argc = a3 ? 5 : a2 ? 4 : 3;
  return spawn_args("/bin/bash", argv, argc);
}

// ---- Dispositivos PCI (/proc/bus/pci y enlace "driver" de /sys/bus/pci) ----
#define PCI_MAXR 64
typedef struct {
  uint8_t bus, slot, func, cls, sub;
  uint16_t ven, dev;
  char drv[32];
  uint8_t pif;
} pci_row_t;
static pci_row_t g_pci[PCI_MAXR];
static int g_npci, g_nlkpi;
static int g_disp_filter, g_disp_page;

static int hexv(const char *s, int n) {
  int v = 0;
  for (int i = 0; i < n; i++) {
    char c = s[i];
    v = v * 16 + (c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0');
  }
  return v;
}

static int pci_bucket(const pci_row_t *d) { // 1 red, 2 gráficos, 3 almacenamiento, 4 otros
  if (d->cls == 2 || (d->cls == 0x0d && d->sub == 0x11))
    return 1;
  if (d->cls == 3)
    return 2;
  if (d->cls == 1)
    return 3;
  return 4;
}

// Dispositivos sin driver que no lo necesitan (o que no es un fallo): texto
// para la etiqueta, o NULL si de verdad falta un driver.
static const char *pci_nodrv_note(const pci_row_t *d) {
  if (d->cls == 6)
    return NULL; // puentes: sin etiqueta
  if (d->cls == 0x0c && d->sub == 0x03 && d->pif == 0x20)
    return "EHCI: por xHCI"; // los puertos USB2 los lleva el xHCI
  if (d->ven == 0x8086 && d->cls == 0x07 && d->sub == 0x80)
    return "No necesario"; // Intel MEI/HECI
  return NULL;
}

// Lector de tarjetas Realtek (rtsx): hoy no hay driver de verdad.
static int pci_is_rtsx(const pci_row_t *d) {
  return d->ven == 0x10ec && (d->dev == 0x5209 || d->dev == 0x5227 || d->dev == 0x5229 || d->dev == 0x522a ||
                              d->dev == 0x5249 || d->dev == 0x524a || d->dev == 0x525a || d->dev == 0x5260 ||
                              d->dev == 0x5261 || d->dev == 0x5228 || d->dev == 0x5287 || d->dev == 0x5286);
}

static int pci_rank(const pci_row_t *d) {
  return d->cls == 6 ? 9 : pci_bucket(d); // puentes al final
}

static void load_pci(void) {
  static char buf[4096], lnk[160];
  g_npci = 0;
  if (read_small("/proc/bus/pci/devices", buf, sizeof(buf)) > 0) {
    for (char *l = buf; l && *l && g_npci < PCI_MAXR;) {
      char *nl = strchr(l, '\n');
      if (nl)
        *nl = 0;
      if (strlen(l) >= 13 && l[4] == '\t') {
        pci_row_t *d = &g_pci[g_npci];
        memset(d, 0, sizeof(*d));
        int devfn = hexv(l, 4);
        d->bus = (uint8_t)(devfn >> 8);
        d->slot = (uint8_t)((devfn >> 3) & 31);
        d->func = (uint8_t)(devfn & 7);
        d->ven = (uint16_t)hexv(l + 5, 4);
        d->dev = (uint16_t)hexv(l + 9, 4);
        d->cls = d->sub = 0xFF;
        char path[96];
        snprintf(path, sizeof(path), "/proc/bus/pci/%02x/%02x.%x", d->bus, d->slot, d->func);
        int fd = (int)syscall(SYS_OPENAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)path,
                              (uint64_t)O_RDONLY, 0, 0);
        if (fd >= 0) {
          uint8_t c[16];
          long n = syscall(SYS_READ, (uint64_t)fd, (uint64_t)c, 16, 0, 0);
          if (n >= 12) {
            d->pif = c[0x09];
            d->sub = c[0x0A];
            d->cls = c[0x0B];
          }
          syscall(SYS_CLOSE, (uint64_t)fd, 0, 0, 0, 0);
        }
        snprintf(path, sizeof(path), "/sys/bus/pci/devices/0000:%02x:%02x.%x/driver", d->bus,
                 d->slot, d->func);
        long n = syscall(SYS_READLINK, (uint64_t)path, (uint64_t)lnk, sizeof(lnk) - 1, 0, 0);
        if (n > 0) {
          lnk[n] = 0;
          const char *b = strrchr(lnk, '/');
          snprintf(d->drv, sizeof(d->drv), "%s", b ? b + 1 : lnk);
        }
        g_npci++;
      }
      l = nl ? nl + 1 : NULL;
    }
  }
  for (int i = 1; i < g_npci; i++) { // red, gráficos, almacenamiento, otros, puentes
    pci_row_t t = g_pci[i];
    int j = i - 1;
    while (j >= 0 && pci_rank(&g_pci[j]) > pci_rank(&t)) {
      g_pci[j + 1] = g_pci[j];
      j--;
    }
    g_pci[j + 1] = t;
  }
  g_nlkpi = 0;
  static char mods[4096];
  if (read_small("/proc/modules", mods, sizeof(mods)) > 0)
    for (char *l = mods; l && *l;) {
      if (!strncmp(l, "lkpi_", 5))
        g_nlkpi++;
      char *nl = strchr(l, '\n');
      l = nl ? nl + 1 : NULL;
    }
}

static int g_walls_loaded;     // (definidos con los fondos, más abajo)
static char g_wall_cur[192];

static int g_fw_editing;
static void load_fw(void);
// ---- Actualizaciones (aurora-update; el servicio vive en init: aurora-update daemon) ----
#define UPD_RUN "/run/aurora-update"
typedef struct {
  char ver[64], url[200], state[16], text[160], slot[48], auto_mode[16];
  char log[6][120];
  int nlog, daemon, trial, can_rollback;
} upd_t;
static upd_t g_upd;

static void load_upd(void) {
  upd_t *u = &g_upd;
  char b[1024], line[256];
  memset(u, 0, sizeof(*u));
  if (read_small("/usr/share/aurora-update/version", b, sizeof(b)) > 0) {
    snprintf(u->ver, sizeof(u->ver), "%s", b);
    u->ver[strcspn(u->ver, "\r\n")] = 0;
  }
  snprintf(u->url, sizeof(u->url), "%s",
           "https://github.com/AlvaroG-Dev/AuroraOS/releases/download/dev-latest");
  snprintf(u->auto_mode, sizeof(u->auto_mode), "download");
  if (read_small("/data/etc/aurora-update.conf", b, sizeof(b)) > 0) {
    for (char *l = strtok(b, "\n"); l; l = strtok(NULL, "\n")) {
      if (!strncmp(l, "url=", 4))
        snprintf(u->url, sizeof(u->url), "%s", l + 4);
      else if (!strncmp(l, "auto=", 5))
        snprintf(u->auto_mode, sizeof(u->auto_mode), "%s", l + 5);
    }
  }
  if (read_small("/proc/cmdline", b, sizeof(b)) > 0) {
    char *q = strstr(b, "aur.slot=");
    if (q) {
      q += 9;
      snprintf(u->slot, sizeof(u->slot), "%.*s", (int)strcspn(q, " \r\n"), q);
    }
    u->trial = strstr(b, "aur.trial=1") != NULL;
  }
  if (read_small(UPD_RUN "/status", line, sizeof(line)) > 0) {
    line[strcspn(line, "\r\n")] = 0;
    char *bar = strchr(line, '|');
    if (bar) {
      *bar = 0;
      snprintf(u->state, sizeof(u->state), "%s", line);
      snprintf(u->text, sizeof(u->text), "%s", bar + 1);
    }
    u->daemon = 1;
  }
  if (read_small(UPD_RUN "/log", b, sizeof(b)) > 0) {
    size_t n = strlen(b);
    while (n && (b[n - 1] == '\n' || b[n - 1] == '\r'))
      b[--n] = 0;
    // últimas 6 líneas
    char *ls[64];
    int nl = 0;
    for (char *l = strtok(b, "\n"); l && nl < 64; l = strtok(NULL, "\n"))
      ls[nl++] = l;
    for (int i = nl > 6 ? nl - 6 : 0; i < nl; i++)
      snprintf(u->log[u->nlog++], sizeof(u->log[0]), "%s", ls[i]);
  }
  FILE *bf = fopen("/data/update/backup/version", "r");
  if (bf) {
    u->can_rollback = 1;
    fclose(bf);
  }
}

static void upd_request(const char *cmd) {
  FILE *f = fopen(UPD_RUN "/cmd", "w");
  if (f) {
    fputs(cmd, f);
    fputc('\n', f);
    fclose(f);
  }
}

static void load_bat(void);
static void load_sync_info(void);
static int load_levels(void);
static void refresh_live(void) {
  memset(&g_si, 0, sizeof(g_si));
  sys_sysinfo(&g_si);
  if (g_si.ncpu)
    g_ncpu = (int)g_si.ncpu;
  if (g_sec == S_RED || g_sec == S_WIFI)
    load_net();
  if (g_sec == S_RED)
    load_wifi(); // para saber qué interfaz es Wi-Fi
  if (g_sec == S_WIFI) {
    load_wifi();
    if (!g_wf_dev)
      load_pci();
  }
  if (g_sec == S_SONIDO || g_sec == S_PANTALLA)
    load_levels();
  if (g_sec == S_DISP)
    load_pci();
  if (g_sec == S_BT)
    load_bt();
  if (g_sec == S_FW && !g_fw_editing)
    load_fw();
  if (g_sec == S_ALMAC)
    load_mounts();
  if (g_sec == S_BATERIA)
    load_bat();
  if (g_sec == S_HORA)
    load_sync_info();
  if (g_sec == S_ACTUAL)
    load_upd();
  if (g_sec == S_FONDO && g_walls_loaded) { // lo puede cambiar Imágenes
    char cur[sizeof(g_wall_cur)];
    if (sys_wallpaper_get(cur, sizeof(cur)) >= 0)
      memcpy(g_wall_cur, cur, sizeof(cur));
  }
}

// ---- Fondos de escritorio ----
#define WALL_MAX 16
#define TH_COLS ((CW + TH_GAP) / (TH_W + TH_GAP))
#define TH_GAP 14
#define TH_W 160
#define TH_H (TH_W * 9 / 16)
#define TH_ROW (TH_H + 34)
typedef struct {
  char path[128]; // "" = automático (el del modo)
  char label[40];
  uint32_t *thumb;
  int tried;
} wall_t;
static wall_t g_wall[WALL_MAX];
static int g_nwall;
static char g_wall_cur[192];
static int g_walls_loaded;

struct linux_dirent64 {
  uint64_t d_ino;
  int64_t d_off;
  unsigned short d_reclen;
  unsigned char d_type;
  char d_name[];
};

static uint8_t *read_all(const char *path, size_t *out_n) {
  int fd = (int)syscall(SYS_OPENAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)path,
                        (uint64_t)O_RDONLY, 0, 0);
  if (fd < 0)
    return NULL;
  size_t cap = 1 << 20, n = 0;
  uint8_t *b = (uint8_t *)malloc(cap);
  while (b) {
    if (n == cap) {
      uint8_t *nb = (uint8_t *)realloc(b, cap * 2);
      if (!nb) {
        free(b);
        b = NULL;
        break;
      }
      b = nb;
      cap *= 2;
    }
    long r = syscall(SYS_READ, (uint64_t)fd, (uint64_t)(b + n), (uint64_t)(cap - n), 0, 0);
    if (r <= 0)
      break;
    n += (size_t)r;
  }
  syscall(SYS_CLOSE, (uint64_t)fd, 0, 0, 0, 0);
  *out_n = n;
  return b;
}

// Reduce `src` (sw x sh) a dw x dh recortando para llenar (como el escritorio
// estira, la miniatura se ve casi igual), promediando 4 muestras por píxel.
static uint32_t *scale_cover(const uint32_t *src, int sw, int sh, int dw, int dh) {
  uint32_t *o = (uint32_t *)malloc((size_t)dw * dh * 4);
  if (!o)
    return NULL;
  double sx = (double)sw / dw, sy = (double)sh / dh;
  for (int y = 0; y < dh; y++)
    for (int x = 0; x < dw; x++) {
      uint32_t r = 0, g = 0, b = 0;
      for (int k = 0; k < 4; k++) {
        int px = (int)((x + 0.25 + 0.5 * (k & 1)) * sx), py = (int)((y + 0.25 + 0.5 * (k >> 1)) * sy);
        if (px >= sw) px = sw - 1;
        if (py >= sh) py = sh - 1;
        uint32_t c = src[(size_t)py * sw + px];
        r += (c >> 16) & 0xFF;
        g += (c >> 8) & 0xFF;
        b += c & 0xFF;
      }
      o[y * dw + x] = 0xFF000000u | ((r / 4) << 16) | ((g / 4) << 8) | (b / 4);
    }
  return o;
}

static int wall_cmp(const void *a, const void *b) {
  return strcmp(((const wall_t *)a)->label, ((const wall_t *)b)->label);
}

static void load_walls(void) {
  g_walls_loaded = 1;
  g_nwall = 0;
  wall_t *a = &g_wall[g_nwall++];
  memset(a, 0, sizeof(*a));
  snprintf(a->label, sizeof(a->label), "Automático");
  const char *dir = "/system/wallpapers";
  int fd = (int)syscall(SYS_OPENAT, (uint64_t)(int64_t)AT_FDCWD, (uint64_t)dir,
                        (uint64_t)(O_RDONLY | 0x10000), 0, 0);
  if (fd >= 0) {
    static char buf[8192];
    for (;;) {
      long n = syscall(SYS_GETDENTS64, (uint64_t)fd, (uint64_t)buf, sizeof(buf), 0, 0);
      if (n <= 0)
        break;
      for (long off = 0; off < n;) {
        struct linux_dirent64 *d = (struct linux_dirent64 *)(buf + off);
        off += d->d_reclen;
        const char *nm = d->d_name;
        size_t ln = strlen(nm);
        if (nm[0] == '.' || ln < 5 || strcmp(nm + ln - 4, ".bmp") || g_nwall >= WALL_MAX)
          continue;
        wall_t *w = &g_wall[g_nwall++];
        memset(w, 0, sizeof(*w));
        snprintf(w->path, sizeof(w->path), "%s/%s", dir, nm);
        const char *b = nm;
        if (!strncmp(b, "aurora-", 7))
          b += 7;
        else if (!strncmp(b, "wallpaper-", 10))
          b += 10;
        snprintf(w->label, sizeof(w->label), "%.*s", (int)(strlen(b) - 4), b);
        for (char *q = w->label; *q; q++)
          if (*q == '-')
            *q = ' ';
        if (w->label[0] >= 'a' && w->label[0] <= 'z')
          w->label[0] -= 32;
      }
    }
    syscall(SYS_CLOSE, (uint64_t)fd, 0, 0, 0, 0);
  }
  if (g_nwall > 2)
    qsort(g_wall + 1, (size_t)(g_nwall - 1), sizeof(wall_t), wall_cmp);
  sys_wallpaper_get(g_wall_cur, sizeof(g_wall_cur));
}

static int wall_find(const char *suffix) {
  for (int i = 1; i < g_nwall; i++) {
    size_t a = strlen(g_wall[i].path), b = strlen(suffix);
    if (a >= b && !strcmp(g_wall[i].path + a - b, suffix))
      return i;
  }
  return -1;
}

// Prepara una miniatura pendiente. Devuelve 1 si hizo trabajo.
static int wall_thumb_step(void) {
  for (int i = 1; i < g_nwall; i++) {
    wall_t *w = &g_wall[i];
    if (w->tried)
      continue;
    w->tried = 1;
    size_t n = 0;
    uint8_t *d = read_all(w->path, &n);
    if (d) {
      int iw, ih;
      uint32_t *px = img_decode(d, n, &iw, &ih);
      free(d);
      if (px) {
        w->thumb = scale_cover(px, iw, ih, TH_W, TH_H);
        free(px);
      }
    }
    return 1;
  }
  return 0;
}

static void choose_wall(int i) {
  if (i < 0 || i >= g_nwall)
    return;
  int rc = sys_wallpaper_set(g_wall[i].path);
  if (rc != 0) {
    char m[160];
    snprintf(m, sizeof(m), "El sistema no aceptó la imagen elegida (código %d). Prueba con otro fondo.", rc);
    aui_error("No se pudo cambiar el fondo", m);
  }
  g_msg[0] = 0;
  sys_wallpaper_get(g_wall_cur, sizeof(g_wall_cur));
  g_dirty = 1;
}

// ---- Edición del nombre del equipo ----
static int g_editing;
static char g_edit[64];

static int host_char_ok(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
         c == '-';
}

static int admin_self(const char *what, const char *arg);

static void save_hostname(void) {
  int n = (int)strlen(g_edit);
  while (n > 0 && g_edit[n - 1] == '-')
    g_edit[--n] = 0;
  if (n == 0 || g_edit[0] == '-') {
    aui_warning("Nombre del equipo no válido", "Usa solo letras, cifras y guiones, y no empieces por un guion.");
    return;
  }
  if (getuid()) {
    if (admin_self("nombre", g_edit) == 0)
      snprintf(g_msg, sizeof(g_msg), "Nombre del equipo cambiado");
    else
      aui_warning("No se pudo cambiar el nombre", "Hace falta la contraseña de administrador.");
    return;
  }
  long rc = syscall(SYS_SETHOSTNAME_N, (uint64_t)g_edit, (uint64_t)n, 0, 0, 0);
  int fd = (int)syscall(SYS_OPENAT, (uint64_t)(int64_t)AT_FDCWD,
                        (uint64_t)"/data/aurora-hostname",
                        (uint64_t)(O_WRONLY | O_CREAT | O_TRUNC), 0644, 0);
  int saved = 0;
  if (fd >= 0) {
    char line[72];
    int ln = snprintf(line, sizeof(line), "%s\n", g_edit);
    saved = syscall(SYS_WRITE, (uint64_t)fd, (uint64_t)line, (uint64_t)ln, 0, 0) == ln;
    syscall(SYS_CLOSE, (uint64_t)fd, 0, 0, 0, 0);
  }
  if (rc == 0 && saved)
    snprintf(g_msg, sizeof(g_msg), "Nombre del equipo cambiado");
  else if (rc == 0)
    aui_warning("Nombre cambiado, pero no guardado", "El cambio vale hasta que apagues el equipo: no se pudo escribir en /data.");
  else if (saved)
    snprintf(g_msg, sizeof(g_msg), "Guardado; se aplicará al reiniciar");
  else {
    char m[120];
    snprintf(m, sizeof(m), "El sistema rechazó el nombre (código %ld).", rc);
    aui_error("No se pudo cambiar el nombre del equipo", m);
  }
  g_dirty = 1;
  load_hostname();
  g_editing = 0;
}

// ---- Dibujo ----
static void fill(int x, int y, int w, int h, uint32_t c) {
  aui_fill(&cv, x, y, w, h, c);
}

static void fill_round(int x, int y, int w, int h, int r, uint32_t c) {
  aui_fill_round(&cv, x, y, w, h, r * 2 > w ? w / 2 : r, c);
}

static void stroke_round(int x, int y, int w, int h, int r, int t, uint32_t c, uint32_t inner) {
  fill_round(x, y, w, h, r, c);
  fill_round(x + t, y + t, w - 2 * t, h - 2 * t, r > t ? r - t : 0, inner);
}

static int text(int x, int y, const char *s, uint32_t col) {
  return ui_draw_text(g_px, WIN_W, WIN_W, cv.h, x, y - aui_cap_shift(g_font), s, col & 0xFFFFFF, g_font);
}

static void text_fit(int x, int y, const char *s, int maxw, uint32_t col) {
  aui_text_fit(&cv, x, y - aui_cap_shift(g_font), maxw, s, col, g_font);
}

// Fila "etiqueta ........ valor" dentro de una tarjeta.
static int row_kv(int x, int y, int w, const char *k, const char *v) {
  int fh = g_font->height;
  text(x + 16, y + (36 - fh) / 2, k, P->dim);
  int vw = ui_text_width(g_font, v);
  int maxv = w - 32 - 150;
  if (vw > maxv)
    vw = maxv;
  text_fit(x + w - 16 - vw, y + (36 - fh) / 2, v, maxv, P->text);
  return y + 36;
}

static void card(int x, int y, int w, int h) { fill_round(x, y, w, h, 12, P->card); }
static void draw_brillo_card(int y, int w);
static void draw_speaker(int x, int y, int s, int waves, uint32_t c);
#define BRI_CARD_H 92
static void card_sep(int x, int y, int w) { fill(x + 16, y, w - 32, 1, P->line); }

// Miniatura de escritorio para el selector de modo.
static void mini_desktop(int x, int y, int w, int h, int light) {
  uint32_t desk = light ? 0xFFE9ECF1 : 0xFF101317;
  uint32_t bar = light ? 0xFFFFFFFF : 0xFF1B1E24;
  uint32_t win = light ? 0xFFFFFFFF : 0xFF22262D;
  uint32_t line = light ? 0xFFD5DAE1 : 0xFF343A44;
  uint32_t txt = light ? 0xFFB7BEC9 : 0xFF4A515C;
  fill_round(x, y, w, h, 8, desk);
  fill(x + 6, y + 4, w - 12, 8, bar);
  fill_round(x + 14, y + 22, w - 46, h - 40, 6, line);
  fill_round(x + 15, y + 23, w - 48, h - 42, 5, win);
  fill(x + 24, y + 36, w - 90, 4, txt);
  fill(x + 24, y + 46, w - 110, 4, txt);
  fill(x + 24, y + 56, w - 100, 4, txt);
  fill_round(x + w / 2 - 30, y + h - 14, 60, 9, 4, bar);
}

#define MODE_Y (BODY_Y + 26)
#define MODE_W 200
#define MODE_H 124
#define HOST_Y (BODY_Y + 88) // fila del nombre del equipo (Acerca de)

static void draw_presets(void);
static void page_empty(const char *icon, const char *title, const char *txt);
static void draw_apariencia(void) {
  int fh = g_font->height;
  text(CX, BODY_Y, "Modo", P->text);
  int light = (int)(g_theme_seen & 1);
  for (int i = 0; i < 2; i++) {
    int x = CX + i * (MODE_W + 24), y = MODE_Y;
    int on = (i == 0) == !!light;
    if (on)
      stroke_round(x - 4, y - 4, MODE_W + 8, MODE_H + 8, 12, 3, P->accent, P->bg);
    mini_desktop(x, y, MODE_W, MODE_H, i == 0);
    const char *lab = i == 0 ? "Claro" : "Oscuro";
    int tw = ui_text_width(g_font, lab);
    text(x + (MODE_W - tw) / 2, y + MODE_H + 12, lab, on ? P->text : P->dim);
  }
  int y = MODE_Y + MODE_H + 12 + fh + 24;
  text_fit(CX, y, "Se aplica a todo el escritorio y se recuerda al reiniciar.", CW, P->dim);
  draw_presets();
}

static void blit_thumb(const uint32_t *t, int x, int y, int x0, int x1) {
  for (int j = 0; j < TH_H; j++)
    for (int i = x0; i < x1; i++) {
      int X = x + i, Y = y + j;
      if (X >= 0 && Y >= 0 && X < WIN_W && Y < cv.h)
        g_px[Y * WIN_W + X] = t[j * TH_W + i];
    }
}

// Esquinas redondeadas sobre la miniatura: pintar el fondo fuera del radio.
static void round_corners(int x, int y, int w, int h, int r, uint32_t bg) {
  for (int j = 0; j < r; j++)
    for (int i = 0; i < r; i++) {
      uint32_t a = 255 - aui_corner_cov(r, i, j);
      aui_blend(&cv, x + i, y + j, bg, a);
      aui_blend(&cv, x + w - 1 - i, y + j, bg, a);
      aui_blend(&cv, x + i, y + h - 1 - j, bg, a);
      aui_blend(&cv, x + w - 1 - i, y + h - 1 - j, bg, a);
    }
}

static void wall_rect(int i, int *x, int *y) {
  *x = CX + (i % TH_COLS) * (TH_W + TH_GAP);
  *y = BODY_Y + 4 + (i / TH_COLS) * TH_ROW;
}

static void draw_fondo(void) {
  for (int i = 0; i < g_nwall; i++) {
    int x, y;
    wall_rect(i, &x, &y);
    wall_t *w = &g_wall[i];
    int on = !strcmp(w->path, g_wall_cur);
    if (on)
      stroke_round(x - 4, y - 4, TH_W + 8, TH_H + 8, 10, 3, P->accent, P->bg);
    if (i == 0) {
      // Automático: mitad claro y mitad oscuro (los fondos por defecto).
      int a = wall_find("/aurora-claro.bmp"), b = wall_find("/aurora-sereno.bmp");
      if (a > 0 && g_wall[a].thumb)
        blit_thumb(g_wall[a].thumb, x, y, 0, TH_W / 2);
      else
        fill(x, y, TH_W / 2, TH_H, 0xFFE9ECF1);
      if (b > 0 && g_wall[b].thumb)
        blit_thumb(g_wall[b].thumb, x, y, TH_W / 2, TH_W);
      else
        fill(x + TH_W / 2, y, TH_W - TH_W / 2, TH_H, 0xFF101317);
    } else if (w->thumb) {
      blit_thumb(w->thumb, x, y, 0, TH_W);
    } else {
      fill(x, y, TH_W, TH_H, P->card);
    }
    round_corners(x, y, TH_W, TH_H, 8, P->bg);
    int tw = ui_text_width(g_font, w->label);
    if (tw > TH_W)
      tw = TH_W;
    text_fit(x + (TH_W - tw) / 2, y + TH_H + 8, w->label, TH_W, on ? P->text : P->dim);
  }
  int lx, ly;
  wall_rect(g_nwall + TH_COLS - 1, &lx, &ly);
  text_fit(CX, ly + 6, "Automático cambia de fondo con el modo claro u oscuro.", CW, P->dim);
}

static void draw_pantalla(void) {
  int w = CW;
  uint32_t ss = sys_screen_size();
  char res[48], ratio[24];
  int sw = (int)(ss >> 16), sh = (int)(ss & 0xFFFF);
  snprintf(res, sizeof(res), "%d × %d", sw, sh);
  int a = sw, b = sh;
  while (b) {
    int t = a % b;
    a = b;
    b = t;
  }
  if (a > 0)
    snprintf(ratio, sizeof(ratio), "%d:%d", sw / a, sh / a);
  else
    snprintf(ratio, sizeof(ratio), "-");
  if (!strcmp(ratio, "8:5"))
    snprintf(ratio, sizeof(ratio), "16:10");
  draw_brillo_card(BODY_Y, w);
  int y0 = BODY_Y + BRI_CARD_H + 14;
  card(CX, y0, w, 36 * 3);
  int y = row_kv(CX, y0, w, "Resolución", res);
  card_sep(CX, y, w);
  y = row_kv(CX, y, w, "Proporción", ratio);
  card_sep(CX, y, w);
  row_kv(CX, y, w, "Escala", "100 %");
  // Dibujo de la pantalla a escala.
  int pw = 220, ph = sw > 0 ? pw * sh / sw : 120;
  if (ph > 150)
    ph = 150;
  int px = CX + (w - pw) / 2, py = y0 + 36 * 3 + 30;
  fill_round(px - 6, py - 6, pw + 12, ph + 12, 8, P->line);
  fill_round(px, py, pw, ph, 4, P->sel);
  fill(px + pw / 2 - 18, py + ph + 6, 36, 10, P->line);
  fill_round(px + pw / 2 - 40, py + ph + 16, 80, 6, 3, P->line);
  int tw = ui_text_width(g_font, res);
  text(px + (pw - tw) / 2, py + (ph - g_font->height) / 2, res, P->sel_text);
}


// ---- Zonas pulsables (se rellenan al dibujar cada página) ----
enum { H_WF_SCAN = 1, H_WF_DISC, H_WF_CONN, H_WF_FORGET, H_WF_PWGO, H_WF_PW, H_WF_PAGE, H_WF_CANCEL,
       H_GOTO, H_DISP_FILT, H_DISP_PAGE, H_UPD_CHECK, H_UPD_APPLY, H_UPD_ROLLBACK, H_FW_TOGGLE, H_FW_PROFILE, H_FW_SAVE, H_FW_DEL, H_FW_PORT,
       H_PRESET, H_BAR_OPT, H_BAR_BIT, H_POWER_SAVE, H_AUTO_TIME, H_SYNC_NOW, H_TZ, H_SET_INC, H_SET_DEC,
       H_SET_APPLY, H_SL_VOL, H_SL_BRI, H_SND_MUTE, H_SND_TEST };
typedef struct {
  int x, y, w, h, id, arg;
} hit_t;
static hit_t g_hit[96];
static int g_nhit;

static void hit(int x, int y, int w, int h, int id, int arg) {
  if (g_nhit < (int)(sizeof(g_hit) / sizeof(g_hit[0])))
    g_hit[g_nhit++] = (hit_t){x, y, w, h, id, arg};
}

static uint32_t mix(uint32_t a, uint32_t b, int t) { // t/255 de b sobre a
  uint32_t r = 0xFF000000;
  for (int s = 0; s <= 16; s += 8) {
    int ca = (a >> s) & 0xFF, cb = (b >> s) & 0xFF;
    r |= (uint32_t)((ca * (255 - t) + cb * t) / 255) << s;
  }
  return r;
}

static void btn(int x, int y, int w, int h, const char *label, uint32_t bg, uint32_t fg) {
  if (g_mx >= x && g_mx < x + w && g_my >= y && g_my < y + h && fg != P->dim)
    bg = aui_mix(bg, P->text, 24);
  fill_round(x, y, w, h, 9, bg);
  if ((label[0] == '<' || label[0] == '>') && !label[1]) {
    aic_draw(&cv, label[0] == '<' ? "sim-go-previous" : "sim-go-next", x + (w - 14) / 2, y + (h - 14) / 2, 14, fg);
    return;
  }
  int tw = ui_text_width(g_font, label);
  text(x + (w - tw) / 2, y + (h - g_font->height) / 2, label, fg);
}

static void chip(int x, int y, int h, const char *label, uint32_t bg, uint32_t fg, int *out_w) {
  int w = ui_text_width(g_font, label) + 22;
  fill_round(x, y, w, h, h / 2, bg);
  text(x + 11, y + (h - g_font->height) / 2, label, fg);
  if (out_w)
    *out_w = w;
}

static int sig_level(int dbm) { return dbm >= -55 ? 4 : dbm >= -65 ? 3 : dbm >= -75 ? 2 : dbm >= -85 ? 1 : 0; }

// Barras de señal (22 x 16 px).
static void sig_bars(int x, int y, int lvl, uint32_t on, uint32_t off) {
  for (int i = 0; i < 4; i++) {
    int h = 4 + i * 4;
    fill_round(x + i * 6, y + 16 - h, 4, h, 1, i < lvl ? on : off);
  }
}

// Glifo blanco dentro de una baldosa de color bg, tamaño s.
static void glyph(int kind, int x, int y, int s, uint32_t bg) {
  uint32_t W = 0xFFFFFFFF;
  int cx = x + s / 2, cy = y + s / 2, u = s / 22 > 0 ? s / 22 : 1;
  int r = s * 28 / 100;
  switch (kind) {
  case S_APARIENCIA:
    fill_round(cx - r, cy - r, 2 * r, 2 * r, r, W);
    fill_round(cx - r + u, cy - r + u, 2 * r - 2 * u, 2 * r - 2 * u, r - u, bg);
    fill_round(cx, cy - r + u, r - u, 2 * r - 2 * u, (r - u) / 2, W);
    break;
  case S_FONDO:
    fill_round(cx - r - u, cy - r, 2 * r + 2 * u, 2 * r, 2 * u, W);
    fill_round(cx - r, cy - r + u, 2 * r, 2 * r - 2 * u, u, bg);
    fill_round(cx - r + 2 * u, cy - r + 3 * u, 3 * u, 3 * u, u, W);
    fill(cx - r + 2 * u, cy + u, 2 * r - 4 * u, 3 * u, W);
    break;
  case S_PANTALLA:
    fill_round(cx - r - u, cy - r, 2 * r + 2 * u, 2 * r - 2 * u, 2 * u, W);
    fill_round(cx - r, cy - r + u, 2 * r, 2 * r - 4 * u, u, bg);
    fill(cx - 2 * u, cy + r - 2 * u, 4 * u, 2 * u, W);
    fill(cx - 4 * u, cy + r, 8 * u, u, W);
    break;
  case S_RED:
    fill_round(cx - r, cy - r, 2 * r, 2 * r, r, W);
    fill_round(cx - r + u, cy - r + u, 2 * r - 2 * u, 2 * r - 2 * u, r - u, bg);
    fill(cx - u / 2, cy - r, u > 1 ? u : 1, 2 * r, W);
    fill(cx - r, cy - u / 2, 2 * r, u > 1 ? u : 1, W);
    fill_round(cx - r / 2, cy - r, r, 2 * r, r / 2, W);
    fill_round(cx - r / 2 + u, cy - r + u, r - 2 * u, 2 * r - 2 * u, r / 2 - u > 0 ? r / 2 - u : 1, bg);
    break;
  case S_WIFI:
    sig_bars(cx - 11 * s / 22, cy - 8 * s / 22, 4, W, mix(bg, W, 90));
    break;
  case S_BT: {
    int tw = ui_text_width(g_font, "B");
    text(cx - tw / 2, cy - g_font->height / 2, "B", W);
    break;
  }
  case S_DISP:
    fill_round(cx - r + u, cy - r + u, 2 * r - 2 * u, 2 * r - 2 * u, 2 * u, W);
    fill_round(cx - r + 3 * u, cy - r + 3 * u, 2 * r - 6 * u, 2 * r - 6 * u, u, bg);
    for (int i = -1; i <= 1; i++) {
      fill(cx + i * 5 * u - u / 2, cy - r - u, u > 1 ? u : 1, 2 * u, W);
      fill(cx + i * 5 * u - u / 2, cy + r - u, u > 1 ? u : 1, 2 * u, W);
      fill(cx - r - u, cy + i * 5 * u - u / 2, 2 * u, u > 1 ? u : 1, W);
      fill(cx + r - u, cy + i * 5 * u - u / 2, 2 * u, u > 1 ? u : 1, W);
    }
    break;
  case S_ALMAC:
    fill_round(cx - r - u, cy - r / 2 - u, 2 * r + 2 * u, r + 2 * u, 3 * u, W);
    fill_round(cx - r, cy - r / 2, 2 * r, r, 2 * u, bg);
    fill(cx - r + 2 * u, cy + u, 2 * r - 4 * u, u > 1 ? u : 1, W);
    fill_round(cx + r - 4 * u, cy + u + 2 * u, 2 * u, 2 * u, u, W);
    break;
  case S_ACERCA: {
    fill_round(cx - r, cy - r, 2 * r, 2 * r, r, W);
    fill_round(cx - r + u, cy - r + u, 2 * r - 2 * u, 2 * r - 2 * u, r - u, bg);
    int tw = ui_text_width(g_font, "i");
    text(cx - tw / 2, cy - g_font->height / 2, "i", W);
    break;
  }
  case G_ETH:
    fill_round(cx - r, cy - r / 2, 2 * r, r + 2 * u, 3 * u, W);
    fill_round(cx - r + 2 * u, cy - r / 2 + 2 * u, 2 * r - 4 * u, r - 2 * u, u, bg);
    for (int i = -1; i <= 1; i++)
      fill(cx + i * 4 * u - u / 2, cy - r / 2 + 3 * u, u > 1 ? u : 1, 3 * u, W);
    fill(cx - u, cy + r / 2 + 2 * u, 2 * u, 3 * u, W);
    break;
  case G_LO:
    fill_round(cx - r, cy - r, 2 * r, 2 * r, r, W);
    fill_round(cx - r + 2 * u, cy - r + 2 * u, 2 * r - 4 * u, 2 * r - 4 * u, r - 2 * u, bg);
    fill_round(cx - u, cy - u, 2 * u, 2 * u, u, W);
    break;
  }
}

// Icono de la sección o del dispositivo: PNG simbólico del initrd, monocromo.
static void tile(int kind, int x, int y, int s, uint32_t col) {
  static const char *const n[S_COUNT + 2] = {
      "sim-preferences-desktop-appearance", "sim-preferences-desktop-wallpaper", "sim-focus-top-bar", "sim-video-display",
      "sim-audio-volume-high",
      "sim-network-workgroup", "sim-network-wireless-signal-excellent", "sim-bluetooth-active",
      "sim-security-high", "sim-computer", "sim-battery-full", "sim-preferences-system-time", "sim-drive-harddisk", "sim-view-refresh", "sim-help-about",
      "sim-network-wired", "sim-network-workgroup"};
  (void)col;
  int is = s * 5 / 8;
  aic_draw(&cv, n[kind], x + (s - is) / 2, y + (s - is) / 2, is, kind == g_sec && s <= 26 ? P->sel_text : P->dim);
  (void)glyph;
}

static void ip_str(char *o, size_t n, uint32_t ip) {
  snprintf(o, n, "%u.%u.%u.%u", ip & 0xFF, (ip >> 8) & 0xFF, (ip >> 16) & 0xFF, ip >> 24);
}

// Pequeño par etiqueta (tenue) / valor, en una celda de ancho cw.
static void cell(int x, int y, int cw, const char *k, const char *v) {
  text(x, y, k, P->dim);
  text_fit(x, y + g_font->height + 3, v, cw - 10, P->text);
}

// Pantalla vacía en el área de contenido de la sección.
static void page_empty(const char *icon, const char *title, const char *txt) {
  aui_empty(&cv, SIDE_W, BODY_Y, WIN_W - SIDE_W, WIN_H - BODY_Y - 40, icon ? icon : "sim-audio-volume-high", title, txt);
}

// ---- Red ----
static void draw_red(void) {
  int fh = g_font->height, w = CW;
  if (g_nif == 0) {
    page_empty("sim-network-wired", "No hay conexiones de red",
               "Conecta un cable de red o un adaptador USB y aparecerá aquí.");
    return;
  }
  int y = BODY_Y;
  for (int pass = 0; pass < 2; pass++) // primero las reales, luego el bucle local
    for (int i = 0; i < g_nif; i++) {
      netif_row_t *r = &g_if[i];
      int lo = !strcmp(r->name, "lo");
      if ((pass == 0) == lo)
        continue;
      int wl = r->name[0] == 'w' || (g_wf_iface[0] && !strcmp(r->name, g_wf_iface));
      int ch = lo ? 60 : 58 + 4 * fh + 38;
      card(CX, y, w, ch);
      int kind = lo ? G_LO : wl ? S_WIFI : G_ETH;
      uint32_t col = lo ? k_sec_col[S_ALMAC] : k_sec_col[wl ? S_WIFI : S_RED];
      tile(kind, CX + 16, y + 12, 36, col);
      char title[80];
      snprintf(title, sizeof(title), "%s  ·  %s", lo ? "Bucle local" : wl ? "Wi-Fi" : "Ethernet", r->name);
      text(CX + 64, y + 14, title, P->text);
      const char *st = lo ? "Activo" : r->have_ip ? "Conectado" : "Sin dirección";
      uint32_t dc = (lo || r->have_ip) ? P->ok : P->warn;
      int sw = ui_text_width(g_font, st);
      text(CX + w - 16 - sw, y + 14, st, P->dim);
      fill_round(CX + w - 16 - sw - 16, y + 14 + (fh - 8) / 2, 8, 8, 4, dc);
      char ip[32], gw[32] = "-", rx[24], tx[24];
      if (r->have_ip)
        ip_str(ip, sizeof(ip), r->ip);
      else
        snprintf(ip, sizeof(ip), "-");
      if (r->gw)
        ip_str(gw, sizeof(gw), r->gw);
      fmt_bytes(rx, sizeof(rx), r->rx);
      fmt_bytes(tx, sizeof(tx), r->tx);
      if (lo) {
        char s2[96];
        snprintf(s2, sizeof(s2), "%s  ·  Recibido %s  ·  Enviado %s", ip, rx, tx);
        text_fit(CX + 64, y + 14 + fh + 4, s2, w - 80, P->dim);
      } else {
        int cw = (w - 32) / 3, cy1 = y + 58, cy2 = cy1 + 2 * fh + 18;
        cell(CX + 16, cy1, cw, "Dirección IP", ip);
        cell(CX + 16 + cw, cy1, cw, "Puerta de enlace", gw);
        cell(CX + 16 + 2 * cw, cy1, cw, "DNS", g_dns[0] ? g_dns : "-");
        cell(CX + 16, cy2 - 2, cw, "Dirección MAC", r->mac[0] ? r->mac : "-");
        cell(CX + 16 + cw, cy2 - 2, cw, "Recibido", rx);
        cell(CX + 16 + 2 * cw, cy2 - 2, cw, "Enviado", tx);
        if (wl) {
          const char *a = "Ajustes de Wi-Fi  >";
          int aw = ui_text_width(g_font, a);
          text(CX + w - 16 - aw, y + 14 + fh + 4, a, k_sec_col[S_WIFI]);
          hit(CX, y, w, ch, H_GOTO, S_WIFI);
        }
      }
      y += ch + 12;
    }
}

// ---- Wi-Fi ----
static const char *sec_label(const char *s) {
  if (!strcmp(s, "open")) return "Abierta";
  if (!strcmp(s, "wpa2")) return "WPA2";
  if (!strcmp(s, "wpa2-mfp")) return "WPA2";
  if (!strcmp(s, "wpa3")) return "WPA3 (sin soporte)";
  if (!strcmp(s, "wpa")) return "WPA (sin soporte)";
  if (!strcmp(s, "wep")) return "WEP (sin soporte)";
  if (!strcmp(s, "802.1x")) return "802.1X (sin soporte)";
  return "Protegida";
}

static int sec_supported(const char *s) { return !strcmp(s, "open") || !strncmp(s, "wpa2", 4); }

static const char *vendor_name(uint16_t v) {
  switch (v) {
  case 0x8086: case 0x8087: return "Intel";
  case 0x10de: return "NVIDIA";
  case 0x1002: case 0x1022: return "AMD";
  case 0x10ec: return "Realtek";
  case 0x14c3: return "MediaTek";
  case 0x168c: case 0x1969: return "Qualcomm Atheros";
  case 0x14e4: return "Broadcom";
  case 0x1af4: case 0x1b36: return "Red Hat (virtio/QEMU)";
  case 0x1234: return "QEMU";
  case 0x15ad: return "VMware";
  case 0x80ee: return "VirtualBox";
  case 0x11ab: case 0x1b4b: return "Marvell";
  case 0x1106: return "VIA";
  case 0x144d: return "Samsung";
  case 0x15b7: return "SanDisk";
  case 0x1c5c: return "SK hynix";
  case 0x126f: return "Silicon Motion";
  case 0x1987: return "Phison";
  case 0x1b21: return "ASMedia";
  case 0x197b: return "JMicron";
  case 0x1912: return "Renesas";
  case 0x10b7: return "3Com";
  case 0x1d0f: return "Amazon";
  default: return NULL;
  }
}

static const char *class_name(const pci_row_t *d) {
  switch (d->cls) {
  case 0x01:
    return d->sub == 0x08 ? "Almacenamiento NVMe" : d->sub == 0x06 ? "Controlador SATA" : d->sub == 0x01 ? "Controlador IDE" : "Almacenamiento";
  case 0x02: return d->sub == 0x80 ? "Red inalámbrica" : "Red Ethernet";
  case 0x03: return "Gráficos";
  case 0x04: return d->sub == 0x03 ? "Audio" : "Multimedia";
  case 0x05: return "Memoria";
  case 0x06: return "Puente";
  case 0x07: return "Comunicaciones";
  case 0x08: return "Sistema";
  case 0x0c: return d->sub == 0x03 ? "Controlador USB" : "Bus serie";
  case 0x0d: return d->sub == 0x11 ? "Bluetooth" : "Inalámbrico";
  default: return "Dispositivo";
  }
}

static int pci_glyph(const pci_row_t *d) {
  if (d->cls == 2)
    return d->sub == 0x80 ? S_WIFI : G_ETH;
  if (d->cls == 0x0d && d->sub == 0x11)
    return S_BT;
  if (d->cls == 3)
    return S_PANTALLA;
  if (d->cls == 1)
    return S_ALMAC;
  return S_DISP;
}

static void draw_wifi_missing(int w) {
  int fh = g_font->height;
  card(CX, BODY_Y, w, 112);
  tile(S_WIFI, CX + 16, BODY_Y + 16, 44, P->line);
  text(CX + 74, BODY_Y + 16, "No hay ningún adaptador Wi-Fi activo", P->text);
  int found = 0;
  for (int i = 0; i < g_npci; i++) {
    const pci_row_t *d = &g_pci[i];
    if (d->cls != 2 || d->sub != 0x80)
      continue;
    char l[160];
    const char *vn = vendor_name(d->ven);
    if (d->drv[0])
      snprintf(l, sizeof(l), "%s %04x:%04x con el driver %s, pero no ha creado la interfaz (¿falta el firmware?)",
               vn ? vn : "Dispositivo", d->ven, d->dev, d->drv);
    else
      snprintf(l, sizeof(l), "Detectado %s %04x:%04x, pero ningún driver lo ha tomado todavía",
               vn ? vn : "un adaptador", d->ven, d->dev);
    text_fit(CX + 74, BODY_Y + 16 + fh + 6 + found * (fh + 4), l, w - 90, P->dim);
    if (++found == 2)
      break;
  }
  if (!found)
    text_fit(CX + 74, BODY_Y + 16 + fh + 6,
             "No se ha detectado ninguno por PCI. Los adaptadores USB funcionan con su driver.", w - 90, P->dim);
  btn(CX + 74, BODY_Y + 112 - 14 - 30, 150, 30, "Ver dispositivos", k_sec_col[S_DISP], 0xFF1B1F26);
  hit(CX + 74, BODY_Y + 112 - 14 - 30, 150, 30, H_GOTO, S_DISP);
}

#define WF_ROW_H 50
#define WF_GAP 6
static void draw_wifi(void) {
  int fh = g_font->height, w = CW;
  uint32_t C = k_sec_col[S_WIFI];
  if (!g_wf_dev) {
    draw_wifi_missing(w);
    return;
  }
  int connected = !strcmp(g_wf_state, "connected");
  int busy = wf_busy();
  // Estado
  card(CX, BODY_Y, w, 76);
  int cur_sig = -100;
  for (int i = 0; i < g_nwf; i++)
    if (connected && !strcmp(g_wf[i].ssid, g_wf_ssid))
      cur_sig = g_wf[i].sig;
  fill_round(CX + 16, BODY_Y + 16, 44, 44, 22, connected ? C : P->line);
  sig_bars(CX + 27, BODY_Y + 30, connected ? sig_level(cur_sig) : 0, 0xFFFFFFFF,
           connected ? mix(C, 0xFFFFFFFF, 90) : P->dim);
  char t[120], sub[160];
  if (connected)
    snprintf(t, sizeof(t), "Conectado a %s", g_wf_ssid);
  else if (!strcmp(g_wf_state, "scanning"))
    snprintf(t, sizeof(t), "Buscando redes...");
  else if (!strcmp(g_wf_state, "connecting") || !strcmp(g_wf_state, "handshake"))
    snprintf(t, sizeof(t), "Conectando a %s...", g_wf_ssid);
  else if (!strcmp(g_wf_state, "failed"))
    snprintf(t, sizeof(t), "No se pudo conectar");
  else
    snprintf(t, sizeof(t), "Sin conexión");
  text_fit(CX + 74, BODY_Y + 16, t, w - 74 - 260, P->text);
  const char *ip = NULL;
  char ipb[32];
  for (int i = 0; i < g_nif; i++)
    if (!strcmp(g_if[i].name, g_wf_iface) && g_if[i].have_ip) {
      ip_str(ipb, sizeof(ipb), g_if[i].ip);
      ip = ipb;
    }
  if (connected)
    snprintf(sub, sizeof(sub), "%s  ·  %s  ·  %d dBm", g_wf_iface, ip ? ip : "esperando dirección (DHCP)", cur_sig > -100 ? cur_sig : 0);
  else if (!strcmp(g_wf_state, "failed"))
    snprintf(sub, sizeof(sub), "%s", g_wf_err[0] ? g_wf_err : "Comprueba la clave e inténtalo de nuevo");
  else
    snprintf(sub, sizeof(sub), "Interfaz %s", g_wf_iface[0] && strcmp(g_wf_iface, "none") ? g_wf_iface : "no disponible");
  text_fit(CX + 74, BODY_Y + 16 + fh + 4, sub, w - 74 - 260, P->dim);
  int bx = CX + w - 16 - 100;
  btn(bx, BODY_Y + 24, 100, 28, busy ? "Ocupado..." : "Buscar", busy ? P->line : C, busy ? P->dim : 0xFFFFFFFF);
  if (!busy)
    hit(bx, BODY_Y + 24, 100, 28, H_WF_SCAN, 0);
  if (connected) {
    btn(bx - 112, BODY_Y + 24, 104, 28, "Desconectar", P->line, P->text);
    hit(bx - 112, BODY_Y + 24, 104, 28, H_WF_DISC, 0);
  }
  // Redes
  int ly = BODY_Y + 76 + 22;
  text(CX, ly, "Redes disponibles", P->dim);
  int y0 = ly + fh + 12;
  int sel_extra = 0;
  for (int i = 0; i < g_nwf; i++)
    if (g_wf_sel[0] && !strcmp(g_wf[i].ssid, g_wf_sel))
      sel_extra = 56;
  int cap = (WIN_H - 44 - y0 - sel_extra) / (WF_ROW_H + WF_GAP);
  if (cap < 1)
    cap = 1;
  int pages = (g_nwf + cap - 1) / cap;
  if (g_wf_page >= pages)
    g_wf_page = pages > 0 ? pages - 1 : 0;
  if (pages > 1) {
    char pg[32];
    snprintf(pg, sizeof(pg), "%d / %d", g_wf_page + 1, pages);
    int pw = ui_text_width(g_font, pg);
    int px = CX + w - 28 - pw - 28;
    btn(px, ly - 6, 24, 24, "<", P->line, P->text);
    hit(px, ly - 6, 24, 24, H_WF_PAGE, -1);
    text(px + 24 + 14, ly, pg, P->dim);
    btn(px + 24 + 28 + pw, ly - 6, 24, 24, ">", P->line, P->text);
    hit(px + 24 + 28 + pw, ly - 6, 24, 24, H_WF_PAGE, 1);
  }
  if (g_nwf == 0) {
    text(CX, y0 + 6, "No se ha encontrado ninguna red. Pulsa Buscar.", P->dim);
    return;
  }
  int y = y0;
  for (int k = g_wf_page * cap; k < g_nwf && k < (g_wf_page + 1) * cap; k++) {
    wf_row_t *r = &g_wf[k];
    int cur = connected && !strcmp(r->ssid, g_wf_ssid);
    card(CX, y, w, WF_ROW_H);
    sig_bars(CX + 16, y + 17, sig_level(r->sig), cur ? C : P->text, P->line);
    text_fit(CX + 52, y + 8, r->ssid, w - 52 - 220, P->text);
    char s2[96];
    snprintf(s2, sizeof(s2), "%s  ·  %s%s%s", sec_label(r->sec), r->freq > 5900 ? "6 GHz" : r->freq > 4000 ? "5 GHz" : "2,4 GHz",
             r->known ? "  ·  Guardada" : "", cur ? "  ·  Conectada" : "");
    text_fit(CX + 52, y + 10 + fh, s2, w - 52 - 220, P->dim);
    int ok = sec_supported(r->sec);
    int bx2 = CX + w - 16 - 92;
    if (!cur && ok) {
      int asking = g_wf_sel[0] && !strcmp(r->ssid, g_wf_sel);
      btn(bx2, y + (WF_ROW_H - 28) / 2, 92, 28, asking ? "Cancelar" : "Conectar", asking ? P->line : C,
          asking ? P->text : 0xFFFFFFFF);
      hit(bx2, y + (WF_ROW_H - 28) / 2, 92, 28, asking ? H_WF_CANCEL : H_WF_CONN, k);
      if (r->known) {
        btn(bx2 - 82, y + (WF_ROW_H - 28) / 2, 74, 28, "Olvidar", P->line, P->text);
        hit(bx2 - 82, y + (WF_ROW_H - 28) / 2, 74, 28, H_WF_FORGET, k);
      }
    } else if (cur && r->known) {
      btn(bx2, y + (WF_ROW_H - 28) / 2, 92, 28, "Olvidar", P->line, P->text);
      hit(bx2, y + (WF_ROW_H - 28) / 2, 92, 28, H_WF_FORGET, k);
    }
    y += WF_ROW_H + 4;
    if (g_wf_sel[0] && !strcmp(r->ssid, g_wf_sel) && ok && !cur) { // campo de clave
      card(CX, y, w, 52);
      int fw = w - 32 - 112;
      stroke_round(CX + 16, y + 9, fw, 34, 8, 1, g_pw_edit ? C : P->line, P->bg);
      char dots[80];
      int n = (int)strlen(g_pw);
      if (n > 60) n = 60;
      for (int i = 0; i < n; i++) dots[i] = '*';
      dots[n] = 0;
      if (n == 0)
        text(CX + 28, y + 9 + (34 - fh) / 2, "Clave de la red", P->dim);
      else {
        int tw = text(CX + 28, y + 9 + (34 - fh) / 2, dots, P->text);
        (void)tw;
        if (g_pw_edit && ((now_ms() / 500) & 1))
          fill(CX + 28 + ui_text_width(g_font, dots) + 2, y + 15, 2, 22, P->text);
      }
      if (n == 0 && g_pw_edit && ((now_ms() / 500) & 1))
        fill(CX + 28, y + 15, 2, 22, P->text);
      hit(CX + 16, y + 9, fw, 34, H_WF_PW, 0);
      btn(CX + w - 16 - 96, y + 11, 96, 30, "Conectar", n >= 8 ? C : P->line, n >= 8 ? 0xFFFFFFFF : P->dim);
      hit(CX + w - 16 - 96, y + 11, 96, 30, H_WF_PWGO, k);
      y += 52 + 4;
    }
    y += WF_GAP - 4;
  }
}

// ---- Dispositivos ----
static const char *k_filt[] = {"Todos", "Red", "Gráficos", "Almacenamiento", "Otros"};

static int disp_visible(int *idx) {
  int n = 0;
  for (int i = 0; i < g_npci; i++)
    if (g_disp_filter == 0 || pci_bucket(&g_pci[i]) == g_disp_filter)
      idx[n++] = i;
  return n;
}

static void draw_disp(void) {
  int fh = g_font->height, w = CW;
  uint32_t C = k_sec_col[S_DISP];
  int nodrv = 0, bound = 0;
  for (int i = 0; i < g_npci; i++) {
    int b = pci_bucket(&g_pci[i]);
    if (g_pci[i].drv[0])
      bound++;
    else if ((b <= 3 && g_pci[i].cls != 6 && !pci_nodrv_note(&g_pci[i])) || pci_is_rtsx(&g_pci[i]))
      nodrv++;
  }
  card(CX, BODY_Y, w, 56);
  char s1[128], s2[128];
  snprintf(s1, sizeof(s1), "%d dispositivos PCI  ·  %d con driver", g_npci, bound);
  snprintf(s2, sizeof(s2), "%d drivers LinuxKPI cargados  ·  %d sin driver", g_nlkpi, nodrv);
  text(CX + 16, BODY_Y + 9, s1, P->text);
  text_fit(CX + 16, BODY_Y + 9 + fh + 3, s2, w - 32, nodrv ? P->warn : P->dim);
  // Filtros
  int fx = CX, fy = BODY_Y + 56 + 14;
  for (int i = 0; i < 5; i++) {
    int cw;
    int on = i == g_disp_filter;
    chip(fx, fy, 26, k_filt[i], on ? C : P->card, on ? 0xFF1B1F26 : P->text, &cw);
    hit(fx, fy, cw, 26, H_DISP_FILT, i);
    fx += cw + 8;
  }
  static int idx[PCI_MAXR];
  int n = disp_visible(idx);
  int y0 = fy + 26 + 12, rh = 46, gap = 5;
  int cap = (WIN_H - 24 - y0) / (rh + gap);
  if (cap < 1) cap = 1;
  int pages = (n + cap - 1) / cap;
  if (g_disp_page >= pages) g_disp_page = pages > 0 ? pages - 1 : 0;
  if (pages > 1) {
    char pg[32];
    snprintf(pg, sizeof(pg), "%d / %d", g_disp_page + 1, pages);
    int pw = ui_text_width(g_font, pg);
    int px = CX + w - 24 - 28 - pw - 28;
    btn(px, fy + 1, 24, 24, "<", P->line, P->text);
    hit(px, fy + 1, 24, 24, H_DISP_PAGE, -1);
    text(px + 24 + 14, fy + 4, pg, P->dim);
    btn(px + 24 + 28 + pw, fy + 1, 24, 24, ">", P->line, P->text);
    hit(px + 24 + 28 + pw, fy + 1, 24, 24, H_DISP_PAGE, 1);
  }
  if (n == 0) {
    text(CX, y0 + 6, "No hay dispositivos de este tipo.", P->dim);
    return;
  }
  int y = y0;
  for (int k = g_disp_page * cap; k < n && k < (g_disp_page + 1) * cap; k++) {
    const pci_row_t *d = &g_pci[idx[k]];
    int b = pci_bucket(d);
    card(CX, y, w, rh);
    uint32_t col = b == 1 ? k_sec_col[d->sub == 0x80 || d->cls == 0x0d ? S_WIFI : S_RED]
                 : b == 2 ? k_sec_col[S_PANTALLA] : b == 3 ? k_sec_col[S_ALMAC] : k_sec_col[S_DISP];
    tile(pci_glyph(d), CX + 12, y + 7, 32, col);
    const char *vn = vendor_name(d->ven);
    char title[96], sub[96];
    snprintf(title, sizeof(title), "%s", class_name(d));
    if (vn)
      snprintf(sub, sizeof(sub), "%s  ·  %04x:%04x  ·  ranura %02x:%02x.%x", vn, d->ven, d->dev, d->bus, d->slot, d->func);
    else
      snprintf(sub, sizeof(sub), "%04x:%04x  ·  ranura %02x:%02x.%x", d->ven, d->dev, d->bus, d->slot, d->func);
    text_fit(CX + 56, y + 6, title, w - 56 - 200, P->text);
    text_fit(CX + 56, y + 8 + fh, sub, w - 56 - 200, P->dim);
    int cw = 0;
    if (d->drv[0]) {
      char dl[48];
      snprintf(dl, sizeof(dl), "Driver %s", d->drv);
      cw = ui_text_width(g_font, dl) + 22;
      chip(CX + w - 14 - cw, y + (rh - 24) / 2, 24, dl, mix(P->card, P->ok, 70), P->text, NULL);
    } else if ((b <= 3 && d->cls != 6) || pci_nodrv_note(d) || pci_is_rtsx(d)) {
      const char *nt = pci_nodrv_note(d);
      const char *l = nt ? nt : "Sin driver";
      cw = ui_text_width(g_font, l) + 22;
      chip(CX + w - 14 - cw, y + (rh - 24) / 2, 24, l, nt ? P->card : mix(P->card, P->warn, 70), P->text, NULL);
    }
    y += rh + gap;
  }
}

#define BT_ROW_H 52
#define BT_BTN_W 96
#define BT_BTN_H 28
static int bt_row_y(int i) { return BODY_Y + 46 + i * (BT_ROW_H + 8); }

static void bt_button(int x, int y, const char *label, int enabled) {
  fill_round(x, y, BT_BTN_W, BT_BTN_H, 8, enabled ? k_sec_col[S_BT] : P->line);
  int tw = ui_text_width(g_font, label);
  text(x + (BT_BTN_W - tw) / 2, y + (BT_BTN_H - g_font->height) / 2, label,
       enabled ? 0xFFFFFFFF : P->dim);
}

static void draw_bt(void) {
  int fh = g_font->height, w = CW;
  if (!g_bt_have_ctrl) {
    page_empty("sim-bluetooth-active", "No hay Bluetooth",
               "No se ha encontrado ningún controlador Bluetooth, o el servicio no ha arrancado.");
    return;
  }
  // Barra superior: estado + buscar
  text_fit(CX, BODY_Y + (BT_BTN_H - fh) / 2, g_bt_passkey[0] ? "" : g_bt_status[0] ? g_bt_status : "Listo", w - BT_BTN_W - 16, P->dim);
  if (g_bt_passkey[0]) {
    char pk[80];
    snprintf(pk, sizeof(pk), "Teclea %s en el teclado y pulsa Enter", g_bt_passkey);
    text_fit(CX, BODY_Y + (BT_BTN_H - fh) / 2, pk, w - BT_BTN_W - 16, P->text);
  }
  bt_button(CX + w - BT_BTN_W, BODY_Y, g_bt_scan_pid > 0 ? "Buscando..." : "Buscar", g_bt_scan_pid <= 0);
  if (g_nbt == 0) {
    page_empty("sim-bluetooth-active", "Ningún dispositivo",
               "Pon el teclado, el ratón o los auriculares en modo de emparejar y pulsa Buscar.");
    return;
  }
  for (int i = 0; i < g_nbt && bt_row_y(i) + BT_ROW_H < cv.h - 20; i++) {
    bt_row_t *r = &g_bt[i];
    int y = bt_row_y(i);
    card(CX, y, w, BT_ROW_H);
    fill_round(CX + 16, y + 21, 10, 10, 5, r->connected ? P->ok : r->paired ? P->line : P->warn);
    text_fit(CX + 38, y + 8, r->name[0] ? r->name : r->addr, w - 38 - BT_BTN_W - 40, P->text);
    char sub[96];
    snprintf(sub, sizeof(sub), "%s%s%s", r->connected ? "Conectado" : r->paired ? "Emparejado" : "Disponible",
             r->kind[0] ? "  ·  " : "", r->kind);
    text_fit(CX + 38, y + 10 + fh, sub, w - 38 - BT_BTN_W - 40, P->dim);
    if (r->paired)
      bt_button(CX + w - 16 - BT_BTN_W, y + (BT_ROW_H - BT_BTN_H) / 2, "Olvidar", 1);
    else
      bt_button(CX + w - 16 - BT_BTN_W, y + (BT_ROW_H - BT_BTN_H) / 2, "Emparejar", g_bt_pair_pid <= 0);
  }
}

static void bt_click(int x, int y) {
  int w = CW;
  if (x >= CX + w - BT_BTN_W && x < CX + w && y >= BODY_Y && y < BODY_Y + BT_BTN_H && g_bt_scan_pid <= 0) {
    g_bt_scan_pid = bt_run("scan", "8", NULL);
    snprintf(g_bt_status, sizeof(g_bt_status), "Buscando dispositivos...");
    return;
  }
  for (int i = 0; i < g_nbt; i++) {
    int ry = bt_row_y(i);
    int bx = CX + w - 16 - BT_BTN_W, by = ry + (BT_ROW_H - BT_BTN_H) / 2;
    if (x < bx || x >= bx + BT_BTN_W || y < by || y >= by + BT_BTN_H)
      continue;
    if (g_bt[i].paired) {
      int pid = bt_run("forget", g_bt[i].addr, NULL);
      if (pid > 0) {
        int st;
        waitpid(pid, &st, 0);
      }
      load_bt();
    } else if (g_bt_pair_pid <= 0) {
      g_bt_pair_pid = bt_run("connect", g_bt[i].addr, NULL);
      snprintf(g_bt_status, sizeof(g_bt_status), "Emparejando con %s...", g_bt[i].addr);
    }
    return;
  }
}

static void draw_almac(void) {
  int fh = g_font->height, w = CW;
  if (g_nmnt == 0) {
    page_empty("sim-drive-harddisk", "No hay discos en uso", "Conecta un disco o un pendrive y aparecerá aquí.");
    return;
  }
  int y = BODY_Y;
  for (int i = 0; i < g_nmnt && y + 100 < cv.h; i++) {
    mount_row_t *m = &g_mnt[i];
    card(CX, y, w, 66);
    char title[128];
    const char *nice = !strcmp(m->dir, "/") ? "Sistema" : !strcmp(m->dir, "/data") ? "Datos"
                     : !strcmp(m->dir, "/tmp") ? "Temporal" : !strcmp(m->dir, "/cdrom") ? "Disco de arranque"
                     : NULL;
    if (nice)
      snprintf(title, sizeof(title), "%s  (%s)", nice, m->dir);
    else
      snprintf(title, sizeof(title), "%s", m->dir);
    text_fit(CX + 16, y + 10, title, w / 2, P->text);
    char right[96];
    if (m->have) {
      char u[24], t[24];
      fmt_bytes(u, sizeof(u), m->used);
      fmt_bytes(t, sizeof(t), m->total);
      snprintf(right, sizeof(right), "%s de %s", u, t);
    } else {
      snprintf(right, sizeof(right), "%s", m->type);
    }
    int rw = ui_text_width(g_font, right);
    text(CX + w - 16 - rw, y + 10, right, P->dim);
    int bx = CX + 16, bw = w - 32, by = y + 18 + fh;
    fill_round(bx, by, bw, 8, 4, P->line);
    if (m->have && m->total) {
      int pw = (int)((double)bw * (double)m->used / (double)m->total);
      if (pw > 0 && pw < 8)
        pw = 8;
      double pct = (double)m->used / (double)m->total;
      fill_round(bx, by, pw, 8, 4, pct > 0.9 && !m->ro ? P->warn : P->accent);
    }
    char sub[128];
    int nodev = !strcmp(m->dev, "none") || !strcmp(m->dev, m->type);
    snprintf(sub, sizeof(sub), "%s%s%s%s", m->type, nodev ? "" : "  ·  ", nodev ? "" : m->dev,
             m->ro ? "  ·  solo lectura" : "");
    text_fit(CX + 16, by + 12, sub, w - 32, P->dim);
    y += 78;
  }
  (void)fh;
}

static void draw_actual(void) {
  int fh = g_font->height, w = CW;
  upd_t *u = &g_upd;
  int busy = !strcmp(u->state, "busy");
  uint32_t C = k_sec_col[S_ACTUAL];
  // Estado + botones
  card(CX, BODY_Y, w, 76);
  const char *st = !u->daemon ? "Servicio de actualizaciones no activo"
                 : u->text[0] ? u->text : "Sin comprobar todavía";
  uint32_t sc = !strcmp(u->state, "error") ? P->warn : !strcmp(u->state, "available") ? C : P->text;
  text_fit(CX + 16, BODY_Y + 14, st, w - 16 - 330, sc);
  char sub[160];
  snprintf(sub, sizeof(sub), "Instalada: %s", u->ver[0] ? u->ver : "(sin versión)");
  text_fit(CX + 16, BODY_Y + 14 + fh + 4, sub, w - 16 - 330, P->dim);
  int bx = CX + w - 16 - 104, by = BODY_Y + 24;
  int can = u->daemon && !busy;
  btn(bx, by, 104, 28, busy ? "Ocupado..." : "Comprobar", can ? C : P->line, can ? 0xFFFFFFFF : P->dim);
  if (can)
    hit(bx, by, 104, 28, H_UPD_CHECK, 0);
  int av = can && !strcmp(u->state, "available");
  btn(bx - 112, by, 104, 28, "Actualizar", av ? C : P->line, av ? 0xFFFFFFFF : P->dim);
  if (av)
    hit(bx - 112, by, 104, 28, H_UPD_APPLY, 0);
  int rb = can && u->can_rollback;
  btn(bx - 224, by, 104, 28, "Revertir", P->line, rb ? P->text : P->dim);
  if (rb)
    hit(bx - 224, by, 104, 28, H_UPD_ROLLBACK, 0);

  int y = BODY_Y + 88;
  card(CX, y, w, 36 * 4);
  int ry = row_kv(CX, y, w, "Servidor", u->url);
  card_sep(CX, ry, w);
  ry = row_kv(CX, ry, w, "Kernel en uso", u->slot[0] ? u->slot : "base");
  card_sep(CX, ry, w);
  ry = row_kv(CX, ry, w, "Arranque de prueba", u->trial ? "sí (se confirma al llegar al escritorio)" : "no");
  card_sep(CX, ry, w);
  row_kv(CX, ry, w, "Comprobación automática", !strcmp(u->auto_mode, "off") ? "desactivada"
         : !strcmp(u->auto_mode, "apply") ? "cada 6 h, instala y avisa"
         : !strcmp(u->auto_mode, "download") ? "cada 6 h, descarga y avisa" : "cada 6 h, avisa");
  y += 36 * 4 + 14;
  if (u->nlog) {
    text(CX, y, "Último resultado", P->dim);
    y += fh + 8;
    for (int i = 0; i < u->nlog && y + fh < cv.h - 20; i++, y += fh + 4)
      text_fit(CX, y, u->log[i], w, P->text);
  }
}

static void draw_acerca(void) {
  int fh = g_font->height, w = CW;
  // Identidad: el verde aurora solo aquí.
  card(CX, BODY_Y, w, 76);
  aic_draw(&cv, "aurora", CX + 14, BODY_Y + 10, 56, 0);
  aui_text_box(&cv, CX + 86, BODY_Y + 12, w - 100, 30, "AuroraOS", P->text, font_system_ui_title(), 0);
  text_fit(CX + 86, BODY_Y + 46, g_version[0] ? g_version : "AuroraOS", w - 100, P->dim);

  int y = HOST_Y;
  card(CX, y, w, 36);
  int fy = y + (36 - fh) / 2;
  text(CX + 16, fy, "Nombre del equipo", P->dim);
  if (g_editing) {
    int bw = 220, bx = CX + w - 16 - bw;
    stroke_round(bx, y + 5, bw, 26, 6, 2, P->accent, P->bg);
    int ex = text(bx + 8, fy, g_edit, P->text);
    if ((now_ms() / 500) & 1)
      fill(ex + 1, fy, 2, fh, P->text);
  } else {
    char hv[96];
    snprintf(hv, sizeof(hv), "%s   Cambiar", g_hostname);
    int hw = ui_text_width(g_font, hv);
    int nx = CX + w - 16 - hw;
    int ax = text(nx, fy, g_hostname, P->text);
    text(ax + ui_text_width(g_font, "   "), fy, "Cambiar", P->accent);
  }
  y += 48;

  char cores[16], mem[64], up[48];
  snprintf(cores, sizeof(cores), "%d", g_ncpu);
  char mt[24], mf[24];
  fmt_bytes(mt, sizeof(mt), g_si.mem_total_kb * 1024);
  fmt_bytes(mf, sizeof(mf), g_si.mem_free_kb * 1024);
  snprintf(mem, sizeof(mem), "%s (%s libres)", mt, mf);
  uint64_t s = g_si.uptime_ms / 1000;
  if (s >= 86400)
    snprintf(up, sizeof(up), "%llu d %llu h %llu min", (unsigned long long)(s / 86400),
             (unsigned long long)(s / 3600 % 24), (unsigned long long)(s / 60 % 60));
  else if (s >= 3600)
    snprintf(up, sizeof(up), "%llu h %llu min", (unsigned long long)(s / 3600),
             (unsigned long long)(s / 60 % 60));
  else
    snprintf(up, sizeof(up), "%llu min %llu s", (unsigned long long)(s / 60),
             (unsigned long long)(s % 60));
  uint32_t ss = sys_screen_size();
  char res[32];
  snprintf(res, sizeof(res), "%u × %u", ss >> 16, ss & 0xFFFF);

  card(CX, y, w, 36 * 6);
  int ry = row_kv(CX, y, w, "Procesador", g_cpu_model);
  card_sep(CX, ry, w);
  ry = row_kv(CX, ry, w, "Núcleos", cores);
  card_sep(CX, ry, w);
  ry = row_kv(CX, ry, w, "Memoria", mem);
  card_sep(CX, ry, w);
  ry = row_kv(CX, ry, w, "Pantalla", res);
  card_sep(CX, ry, w);
  ry = row_kv(CX, ry, w, "Arquitectura", "x86_64");
  card_sep(CX, ry, w);
  row_kv(CX, ry, w, "Tiempo encendido", up);
}

// Y de cada entrada de la barra lateral, con un título por grupo.

// ---- Cortafuegos (kernel: /proc/net/firewall; herramienta: aurora-fw) ----
#define FW_MAXR 40
typedef struct {
  int chain, pos; // cadena (0 entrada, 1 salida) y posicion dentro de ella
  char text[128];
  unsigned long pkts;
} fw_row_t;
static fw_row_t g_fwr[FW_MAXR];
static int g_nfwr, g_fw_have, g_fw_on;
static char g_fw_pol[2][8];
static unsigned long g_fw_in_drop, g_fw_in_ok, g_fw_nconn;
static int g_fw_editing;
static char g_fw_edit[24];

static const char *fw_tok(const char *s, const char *key, char *out, size_t cap) {
  // valor que sigue a " key " en la linea
  char pat[24];
  snprintf(pat, sizeof(pat), " %s ", key);
  const char *f = strstr(s, pat);
  if (!f)
    return NULL;
  f += strlen(pat);
  size_t n = strcspn(f, " #");
  if (n >= cap)
    n = cap - 1;
  memcpy(out, f, n);
  out[n] = 0;
  return out;
}

// "add in accept proto tcp dport 22 state new" -> "Permitir TCP, puerto 22, conexiones nuevas"
static void fw_describe(const char *raw, char *out, size_t cap) {
  char v[64];
  int acc = strstr(raw, " accept") != NULL;
  size_t o = (size_t)snprintf(out, cap, "%s", acc ? "Permitir " : "Bloquear ");
  int any = 0;
#define ADD(...) do { o += (size_t)snprintf(out + o, o < cap ? cap - o : 0, __VA_ARGS__); any = 1; } while (0)
  if (fw_tok(raw, "proto", v, sizeof(v))) {
    if (!strcmp(v, "icmp"))
      ADD("ping/ICMP");
    else {
      for (char *c = v; *c; c++)
        if (*c >= 'a' && *c <= 'z')
          *c -= 32;
      ADD("%s", v);
    }
  }
  if (fw_tok(raw, "dport", v, sizeof(v)))
    ADD("%spuerto %s", any ? ", " : "", v);
  if (fw_tok(raw, "sport", v, sizeof(v)))
    ADD("%sorigen puerto %s", any ? ", " : "", v);
  if (fw_tok(raw, "src", v, sizeof(v)))
    ADD("%sdesde %s", any ? ", " : "", v);
  if (fw_tok(raw, "dst", v, sizeof(v)))
    ADD("%shacia %s", any ? ", " : "", v);
  if (fw_tok(raw, "iface", v, sizeof(v)))
    ADD("%sen %s", any ? ", " : "", v);
  if (fw_tok(raw, "state", v, sizeof(v))) {
    char t[64] = "";
    char *sv = NULL;
    for (char *w = strtok_r(v, ",", &sv); w; w = strtok_r(NULL, ",", &sv)) {
      const char *n = !strcmp(w, "new") ? "nuevas" : !strcmp(w, "established") ? "establecidas"
                    : !strcmp(w, "related") ? "relacionadas" : "no validas";
      if (t[0])
        strncat(t, ", ", sizeof(t) - strlen(t) - 1);
      strncat(t, n, sizeof(t) - strlen(t) - 1);
    }
    ADD("%sconexiones %s", any ? ", " : "", t);
  }
  if (!any)
    ADD("todo el trafico");
#undef ADD
}

static void load_fw(void) {
  g_nfwr = 0;
  g_fw_have = 0;
  static char buf[49152];
  int fd = open("/proc/net/firewall", O_RDONLY);
  if (fd < 0)
    return;
  size_t n = 0;
  for (;;) {
    ssize_t r = read(fd, buf + n, sizeof(buf) - 1 - n);
    if (r <= 0)
      break;
    n += (size_t)r;
  }
  close(fd);
  buf[n] = 0;
  g_fw_have = 1;
  g_fw_on = !strncmp(buf, "enable", 6);
  g_fw_in_drop = g_fw_in_ok = g_fw_nconn = 0;
  snprintf(g_fw_pol[0], sizeof(g_fw_pol[0]), "?");
  snprintf(g_fw_pol[1], sizeof(g_fw_pol[1]), "?");
  int cnt[2] = {0, 0};
  char *sv = NULL;
  for (char *l = strtok_r(buf, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
    if (!strncmp(l, "policy in ", 10))
      snprintf(g_fw_pol[0], sizeof(g_fw_pol[0]), "%s", l + 10);
    else if (!strncmp(l, "policy out ", 11))
      snprintf(g_fw_pol[1], sizeof(g_fw_pol[1]), "%s", l + 11);
    else if (!strncmp(l, "# in: aceptados=", 16)) {
      sscanf(l + 16, "%lu descartados=%lu", &g_fw_in_ok, &g_fw_in_drop);
    } else if (!strncmp(l, "# conntrack ", 12)) {
      g_fw_nconn = strtoul(l + 12, NULL, 10);
    } else if (!strncmp(l, "add ", 4) && g_nfwr < FW_MAXR) {
      fw_row_t *r = &g_fwr[g_nfwr];
      r->chain = !strncmp(l + 4, "out ", 4);
      r->pos = ++cnt[r->chain];
      char *h = strstr(l, " # pkts=");
      r->pkts = h ? strtoul(h + 8, NULL, 10) : 0;
      if (h)
        *h = 0;
      fw_describe(l, r->text, sizeof(r->text));
      g_nfwr++;
    }
  }
}

// Orden de administrador a traves de esta misma app (--admin), con contraseña.
static int admin_self(const char *what, const char *arg) {
  if (!aus_get_root("Escribe tu contraseña de administrador", "Aceptar"))
    return -1;
  int c = fork();
  if (c == 0) {
    execl("/usr/bin/sudo", "sudo", "-n", "/usr/bin/configuracion", "--admin", what, arg,
          (char *)NULL);
    _exit(127);
  }
  int st = 0;
  if (c < 0 || waitpid(c, &st, 0) != c)
    return -1;
  return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}

static int fw_cmd(const char *cmd) {
  if (getuid()) {
    if (admin_self("fw", cmd) == 0)
      return 0;
    snprintf(g_msg, sizeof(g_msg), "El cambio necesita permisos de administrador.");
    return -1;
  }
  int fd = open("/proc/net/firewall", O_WRONLY);
  if (fd < 0)
    return -1;
  ssize_t w = write(fd, cmd, strlen(cmd));
  close(fd);
  if (w < 0) {
    snprintf(g_msg, sizeof(g_msg), "El kernel rechazó la orden (hacen falta permisos de administrador).");
    return -1;
  }
  return 0;
}

static int fw_tool(const char *a1, const char *a2) {
  char *argv[4] = {"aurora-fw", (char *)a1, (char *)a2, NULL};
  int pid;
  if (getuid()) {
    if (!aus_get_root("Escribe tu contraseña de administrador", "Aceptar"))
      return -1;
    char *s[6] = {"sudo", "-n", "/usr/bin/aurora-fw", (char *)a1, (char *)a2, NULL};
    pid = spawn_args("/usr/bin/sudo", s, a2 ? 5 : 4);
  } else {
    pid = spawn_args("/usr/bin/aurora-fw", argv, a2 ? 3 : 2);
  }
  if (pid <= 0)
    return -1;
  int st = 0;
  waitpid(pid, &st, 0);
  return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}

static void fw_profile(int which) {
  if (which == 0) { // recomendado
    fw_cmd("enable\ndefault");
    snprintf(g_msg, sizeof(g_msg), "Perfil recomendado: todo permitido salvo servicios peligrosos de entrada (SMB, RDP, telnet...).");
  } else { // permitir todo
    fw_cmd("enable\nflush\npolicy in accept\npolicy out accept\nct flush");
    snprintf(g_msg, sizeof(g_msg), "Todo el tráfico está permitido (cortafuegos sin reglas).");
  }
}

static void fw_open_port(void) {
  int n = (int)strlen(g_fw_edit);
  int ok = n > 0;
  for (int i = 0; i < n; i++) {
    char c = g_fw_edit[i];
    if (!((c >= '0' && c <= '9') || c == '/' || c == 't' || c == 'c' || c == 'p' || c == 'u' || c == 'd'))
      ok = 0;
  }
  if (!ok || !(g_fw_edit[0] >= '0' && g_fw_edit[0] <= '9')) {
    aui_info("Puerto no válido", "Escribe un número de puerto, por ejemplo 22 o 5353/udp.");
    return;
  }
  if (fw_tool("allow", g_fw_edit) == 0)
    snprintf(g_msg, sizeof(g_msg), "Puerto %s abierto para conexiones nuevas.", g_fw_edit);
  else
    snprintf(g_msg, sizeof(g_msg), "No se pudo abrir el puerto %s.", g_fw_edit);
  g_fw_edit[0] = 0;
  g_fw_editing = 0;
  load_fw();
}

#define FW_ROW_H 30
static void draw_fw(void) {
  int fh = g_font->height, w = CW;
  if (!g_fw_have) {
    page_empty("sim-security-high", "El cortafuegos no está disponible",
               "Este arranque lo tiene desactivado (sec.fw=0).");
    return;
  }
  // Estado
  card(CX, BODY_Y, w, 84);
  fill_round(CX + 18, BODY_Y + 17, 12, 12, 6, g_fw_on ? P->ok : P->warn);
  text(CX + 42, BODY_Y + 12, g_fw_on ? "Cortafuegos activo" : "Cortafuegos apagado", P->text);
  char sub[160];
  if (!g_fw_on)
    snprintf(sub, sizeof(sub), "Se acepta todo el tráfico, sin comprobar nada.");
  else if (!strcmp(g_fw_pol[0], "drop"))
    snprintf(sub, sizeof(sub), "Entrada: solo respuestas a tus conexiones y lo que permitas abajo.");
  else
    snprintf(sub, sizeof(sub), "Entrada: se acepta todo salvo los servicios peligrosos y lo que bloquees abajo.");
  text_fit(CX + 42, BODY_Y + 14 + fh, sub, w - 42 - 130, P->dim);
  char st[160];
  snprintf(st, sizeof(st), "%lu conexiones seguidas  ·  %lu paquetes de entrada bloqueados", g_fw_nconn, g_fw_in_drop);
  text_fit(CX + 42, BODY_Y + 50, st, w - 60, P->dim);
  btn(CX + w - 112, BODY_Y + 16, 96, 30, g_fw_on ? "Apagar" : "Encender", g_fw_on ? P->line : P->ok,
      g_fw_on ? P->text : 0xFF0B1F15);
  hit(CX + w - 112, BODY_Y + 16, 96, 30, H_FW_TOGGLE, 0);

  // Perfiles
  int y = BODY_Y + 96;
  card(CX, y, w, 52);
  text(CX + 16, y + (52 - fh) / 2, "Perfil", P->dim);
  int bx = CX + 90;
  btn(bx, y + 11, 130, 30, "Recomendado", P->line, P->text);
  hit(bx, y + 11, 130, 30, H_FW_PROFILE, 0);
  btn(bx + 142, y + 11, 130, 30, "Permitir todo", P->line, P->text);
  hit(bx + 142, y + 11, 130, 30, H_FW_PROFILE, 1);
  btn(CX + w - 16 - 150, y + 11, 150, 30, "Guardar reglas", P->accent, 0xFFFFFFFF);
  hit(CX + w - 16 - 150, y + 11, 150, 30, H_FW_SAVE, 0);

  // Abrir un puerto
  y += 64;
  text(CX, y + 5, "Reglas", P->text);
  int fx = CX + w - 250, fwd = 170;
  fill_round(fx, y, fwd, 28, 8, P->card);
  stroke_round(fx, y, fwd, 28, 8, 1, g_fw_editing ? P->accent : P->line, P->card);
  if (g_fw_editing || g_fw_edit[0]) {
    int ex = text(fx + 10, y + (28 - fh) / 2, g_fw_edit, P->text);
    if (g_fw_editing && ((now_ms() / 500) & 1))
      fill(ex + 1, y + 6, 1, 16, P->text);
  } else {
    text(fx + 10, y + (28 - fh) / 2, "Abrir puerto: 22", P->dim);
  }
  hit(fx, y, fwd, 28, H_FW_PORT, 0);
  btn(fx + fwd + 8, y, 72, 28, "Abrir", P->accent, 0xFFFFFFFF);
  hit(fx + fwd + 8, y, 72, 28, H_FW_PORT, 1);

  y += 38;
  if (g_nfwr == 0) {
    text(CX, y + 4, "Sin reglas. Con el perfil Recomendado se crean las básicas.", P->dim);
    return;
  }
  int maxrows = (cv.h - 60 - y) / FW_ROW_H;
  int shown = 0;
  for (int i = 0; i < g_nfwr && shown < maxrows; i++, shown++) {
    fw_row_t *r = &g_fwr[i];
    int ry = y + shown * FW_ROW_H;
    card(CX, ry, w, FW_ROW_H - 4);
    text(CX + 14, ry + (FW_ROW_H - 4 - fh) / 2, r->chain ? "Sal." : "Ent.", P->dim);
    char cnt[32];
    snprintf(cnt, sizeof(cnt), "%lu pq", r->pkts);
    int cw = ui_text_width(g_font, cnt);
    text_fit(CX + 62, ry + (FW_ROW_H - 4 - fh) / 2, r->text, w - 62 - 100 - cw - 20, P->text);
    text(CX + w - 90 - cw - 12, ry + (FW_ROW_H - 4 - fh) / 2, cnt, P->dim);
    btn(CX + w - 84, ry + 2, 72, FW_ROW_H - 8, "Quitar", P->line, P->text);
    hit(CX + w - 84, ry + 2, 72, FW_ROW_H - 8, H_FW_DEL, r->chain * 100 + r->pos);
  }
  if (shown < g_nfwr) {
    char more[80];
    snprintf(more, sizeof(more), "... y %d reglas más (aurora-fw list en el terminal)", g_nfwr - shown);
    text(CX, y + shown * FW_ROW_H + 2, more, P->dim);
  }
}

// ---- Preferencias del escritorio (aurora-ui.conf) ----
// Configuracion corre como el usuario de la sesion: los cambios se piden al
// servicio escritorio (root), que comprueba que seas administrador (wheel).
static uip_conf_t g_uip;
static uint64_t g_uir_wait; // esperando respuesta hasta este instante
static char g_sync_info[96];

static void uir_send(const char *extra) {
  FILE *f = fopen("/run/aurora-ui/request.tmp", "w");
  if (!f) {
    snprintf(g_msg, sizeof(g_msg), "No se pudo pedir el cambio (¿está el servicio escritorio?)");
    return;
  }
  fprintf(f, "tz=%s\nmenubar=0x%x\npreset=%d\npower_save=%d\nbat_limit=%d\nauto_time=%d\n", g_uip.tz,
          g_uip.menubar, g_uip.preset, g_uip.power_save, g_uip.bat_limit, g_uip.auto_time);
  if (extra)
    fputs(extra, f);
  fclose(f);
  unlink("/run/aurora-ui/result");
  rename("/run/aurora-ui/request.tmp", "/run/aurora-ui/request");
  g_uir_wait = now_ms() + 5000;
  g_msg[0] = 0;
}

// Respuesta del servicio; 1 si hay que repintar.
static int uir_check(void) {
  if (!g_uir_wait)
    return 0;
  char b[200];
  if (read_small("/run/aurora-ui/result", b, sizeof(b)) > 0) {
    g_uir_wait = 0;
    char *nl = strchr(b, '\n');
    if (nl)
      *nl = 0;
    if (strncmp(b, "ok", 2)) {
      snprintf(g_msg, sizeof(g_msg), "%s", b[0] == 'e' && b[1] == 'r' ? b + 7 : b);
      uip_load(&g_uip); // vuelve a lo guardado
    }
    return 1;
  }
  if (now_ms() > g_uir_wait) {
    g_uir_wait = 0;
    snprintf(g_msg, sizeof(g_msg), "El servicio del escritorio no respondió: el cambio no se aplicó");
    uip_load(&g_uip);
    return 1;
  }
  return 0;
}

static void draw_switch(int x, int y, int on, uint32_t col) {
  fill_round(x, y, 38, 22, 11, on ? col : P->line);
  fill_round(x + (on ? 18 : 2), y + 2, 18, 18, 9, 0xFFFFFFFF);
}

static int text_b(int x, int y, const char *s, uint32_t col) {
  const font_aa_t *b = font_system_ui_bold();
  return ui_draw_text(g_px, WIN_W, WIN_W, cv.h, x, y - aui_cap_shift(b), s, col & 0xFFFFFF, b);
}

// ---- Sonido y brillo (/sys/kernel/aurora/{volume,mute,brightness,audio_device}) ----
static struct {
  int vol, mute, bri; // -1 = no hay control
  uint32_t col;       // color de las barras, el mismo que en la barra superior
  char dev[96];
} g_lv = {-1, 0, -1, 0xFF57B88D, ""};
static int g_sl_drag; // H_SL_* que se está arrastrando
static int g_snd_pid;

static int lv_int(const char *name) {
  char p[64], b[16];
  snprintf(p, sizeof(p), UIP_SYS "%s", name);
  return read_small(p, b, sizeof(b)) > 0 ? atoi(b) : -1;
}

// 1 si algo ha cambiado (teclas, Centro de control) y hay que repintar.
static int load_levels(void) {
  __typeof__(g_lv) n;
  memset(&n, 0, sizeof(n));
  n.vol = lv_int("volume");
  n.mute = lv_int("mute") > 0;
  n.bri = lv_int("brightness");
  char cb[16];
  n.col = read_small(UIP_SYS "level_color", cb, sizeof(cb)) > 0 ? (uint32_t)strtoul(cb, NULL, 16) : 0xFF57B88D;
  if (read_small(UIP_SYS "audio_device", n.dev, sizeof(n.dev)) > 0)
    n.dev[strcspn(n.dev, "\n")] = 0;
  if (g_sl_drag == H_SL_VOL)
    n.vol = g_lv.vol;
  if (g_sl_drag == H_SL_BRI)
    n.bri = g_lv.bri;
  int ch = memcmp(&n, &g_lv, sizeof(n)) != 0, st;
  g_lv = n;
  if (g_snd_pid > 0 && waitpid(g_snd_pid, &st, 1) == g_snd_pid) {
    g_snd_pid = 0;
    if (st)
      snprintf(g_msg, sizeof(g_msg), "No se pudo reproducir la prueba de sonido.");
    ch = 1;
  }
  return ch;
}

// Mezcla c sobre el píxel con cobertura cov (0..255).
static void px_cov(int x, int y, uint32_t c, int cov) {
  if (x < 0 || y < 0 || x >= WIN_W || y >= cv.h || cov <= 0)
    return;
  uint32_t *d = &g_px[y * WIN_W + x];
  *d = cov >= 255 ? c : mix(*d, c, cov);
}

// Altavoz con 0..3 ondas en un cuadro de s px; -1 = tachado. Suavizado 4x4.
static void draw_speaker(int x, int y, int s, int waves, uint32_t c) {
  for (int j = 0; j < s; j++)
    for (int i = 0; i < s; i++) {
      int n = 0;
      for (int k = 0; k < 16; k++) {
        // coordenadas en 1/64 del lado, centro vertical en 0
        float u = ((float)i + ((float)(k & 3) + .5f) / 4) * 64 / (float)s;
        float v = ((float)j + ((float)(k >> 2) + .5f) / 4) * 64 / (float)s - 32;
        float av = v < 0 ? -v : v;
        int in = (u >= 4 && u < 14 && av < 9) || (u >= 14 && u < 29 && av < 9 + (u - 14) * .9f);
        float dx = u - 27, d2 = dx * dx + v * v;
        for (int w = 0; w < waves && !in; w++) {
          float r1 = 10 + (float)w * 10, r2 = r1 + 5;
          in = dx > 0 && av < dx * 1.15f && d2 >= r1 * r1 && d2 < r2 * r2;
        }
        if (waves < 0 && !in && u >= 38 && u <= 60 && av < 11) { // aspa
          float a = u - 49 - v, b = u - 49 + v;
          in = (a > -3.6f && a < 3.6f) || (b > -3.6f && b < 3.6f);
        }
        n += in;
      }
      px_cov(x + i, y + j, c, n * 255 / 16);
    }
}

static void draw_disc(int cx, int cy, int r, uint32_t c) { // centro en la esquina del píxel (cx,cy)
  for (int j = -r - 1; j <= r; j++)
    for (int i = -r - 1; i <= r; i++) {
      int n = 0;
      for (int k = 0; k < 16; k++) {
        int u = i * 8 + (k & 3) * 2 + 1, v = j * 8 + (k >> 2) * 2 + 1;
        n += u * u + v * v <= r * r * 64;
      }
      px_cov(cx + i, cy + j, c, n * 255 / 16);
    }
}

static void draw_sun(int x, int y, int s, uint32_t c) {
  static const int8_t dir[8][2] = {{8, 0}, {6, 6}, {0, 8}, {-6, 6}, {-8, 0}, {-6, -6}, {0, -8}, {6, -6}};
  int cx = x + s / 2, cy = y + s / 2;
  draw_disc(cx, cy, s / 4, c);
  for (int i = 0; i < 8; i++)
    draw_disc(cx + dir[i][0] * s / 18, cy + dir[i][1] * s / 18, 1, c);
}

#define SL_R 9
// Deslizador de una fila: barra de alto 6 con tirador; val 0..100.
static void draw_slider(int x, int cy, int w, int val, int on, uint32_t col, int id) {
  int cx = x + SL_R + (w - 2 * SL_R) * val / 100;
  fill_round(x, cy - 3, w, 6, 3, P->line);
  if (cx - x > 6)
    fill_round(x, cy - 3, cx - x, 6, 3, on ? col : P->dim);
  draw_disc(cx, cy, SL_R, on ? col : P->dim);
  draw_disc(cx, cy, SL_R - 3, 0xFFFFFFFF);
  hit(x, cy - 16, w, 32, id, 0);
}

static void slider_to(int id, int x) {
  for (int i = 0; i < g_nhit; i++) {
    const hit_t *h = &g_hit[i];
    if (h->id != id)
      continue;
    int v = ((x - h->x - SL_R) * 100 + (h->w - 2 * SL_R) / 2) / (h->w - 2 * SL_R);
    v = v < 0 ? 0 : v > 100 ? 100 : v;
    char b[8];
    if (id == H_SL_BRI) {
      v = v < 1 ? 1 : v;
      if (v == g_lv.bri)
        return;
      g_lv.bri = v;
    } else {
      if (v == g_lv.vol && !g_lv.mute)
        return;
      g_lv.vol = v;
      if (g_lv.mute) { // mover la barra devuelve el sonido
        g_lv.mute = 0;
        uip_sys_write("mute", "0");
      }
    }
    snprintf(b, sizeof(b), "%d", v);
    if (uip_sys_write(id == H_SL_BRI ? "brightness" : "volume", b) != 0)
      snprintf(g_msg, sizeof(g_msg), "No se pudo cambiar %s.", id == H_SL_BRI ? "el brillo" : "el volumen");
    g_dirty = 1;
    return;
  }
}

static void pct_right(int xr, int y, int v) {
  char b[12];
  snprintf(b, sizeof(b), "%d %%", v);
  text(xr - ui_text_width(g_font, b), y, b, P->dim);
}

static void draw_brillo_card(int y, int w) {
  int fh = g_font->height;
  card(CX, y, w, BRI_CARD_H);
  text(CX + 16, y + 14, "Brillo", P->text);
  if (g_lv.bri < 0) {
    text_fit(CX + 16, y + 22 + fh, "Esta pantalla no deja cambiar el brillo desde el sistema.", w - 32, P->dim);
    text_fit(CX + 16, y + 26 + 2 * fh, "En un monitor de sobremesa se ajusta con sus propios botones.", w - 32, P->dim);
    return;
  }
  pct_right(CX + w - 16, y + 14, g_lv.bri);
  int cy = y + 62;
  draw_sun(CX + 16, cy - 7, 14, P->dim);
  draw_sun(CX + w - 16 - 20, cy - 10, 20, P->dim);
  draw_slider(CX + 44, cy, w - 44 - 52, g_lv.bri, 1, g_lv.col, H_SL_BRI);
}

static void draw_sonido(void) {
  int fh = g_font->height, w = CW;
  uint32_t C = g_lv.col;
  if (g_lv.vol < 0) {
    page_empty(NULL, "No hay ningún dispositivo de sonido",
               "Si conectas unos auriculares o un altavoz USB aparecerán aquí solos.");
    return;
  }
  // Volumen
  card(CX, BODY_Y, w, 92);
  text(CX + 16, BODY_Y + 14, "Volumen", P->text);
  if (g_lv.mute)
    text(CX + w - 16 - ui_text_width(g_font, "Silencio"), BODY_Y + 14, "Silencio", P->dim);
  else
    pct_right(CX + w - 16, BODY_Y + 14, g_lv.vol);
  int cy = BODY_Y + 62;
  draw_speaker(CX + 14, cy - 10, 20, g_lv.mute ? -1 : 0, P->dim);
  hit(CX + 8, cy - 16, 32, 32, H_SND_MUTE, 0);
  draw_speaker(CX + w - 16 - 20, cy - 10, 20, 3, P->dim);
  draw_slider(CX + 44, cy, w - 44 - 52, g_lv.vol, !g_lv.mute, C, H_SL_VOL);
  // Opciones
  int y = BODY_Y + 92 + 14, rh = 40;
  card(CX, y, w, rh * 3);
  text(CX + 16, y + (rh - fh) / 2, "Silenciar", P->text);
  draw_switch(CX + w - 16 - 38, y + (rh - 22) / 2, g_lv.mute, C);
  hit(CX, y, w, rh, H_SND_MUTE, 0);
  card_sep(CX, y + rh, w);
  text(CX + 16, y + rh + (rh - fh) / 2, "Mostrar el volumen en la barra superior", P->text);
  draw_switch(CX + w - 16 - 38, y + rh + (rh - 22) / 2, (g_uip.menubar & UIP_BAR_VOL) != 0, C);
  hit(CX, y + rh, w, rh, H_BAR_BIT, UIP_BAR_VOL);
  card_sep(CX, y + 2 * rh, w);
  text(CX + 16, y + 2 * rh + (rh - fh) / 2, "Salida", P->text);
  const char *dn = g_lv.dev[0] ? g_lv.dev : "Predeterminada";
  int dw = ui_text_width(g_font, dn), mw = w - 32 - 120;
  text_fit(CX + w - 16 - (dw < mw ? dw : mw), y + 2 * rh + (rh - fh) / 2, dn, mw, P->dim);
  y += rh * 3 + 14;
  btn(CX, y, 170, 34, g_snd_pid > 0 ? "Sonando..." : "Probar sonido", g_snd_pid > 0 ? P->line : C,
      g_snd_pid > 0 ? P->text : 0xFF04261A);
  hit(CX, y, 170, 34, H_SND_TEST, 0);
  y += 34 + 18;
  text_fit(CX, y, "Con las teclas de volumen subes o bajas de 5 en 5; con Mayús, de 1 en 1.", w, P->dim);
  text_fit(CX, y + fh + 6, "También puedes girar la rueda sobre el altavoz de la barra superior.", w, P->dim);
}

static int sound_hit(int id) {
  if (id == H_SND_MUTE) {
    g_lv.mute = !g_lv.mute;
    uip_sys_write("mute", g_lv.mute ? "1" : "0");
    return 1;
  }
  if (id == H_SND_TEST && g_snd_pid <= 0) {
    // Por PulseAudio si está (comparte la tarjeta con las demás apps); si no, directo.
    static const char cmd[] =
        "f=$(mktemp /tmp/aurora-prueba.XXXXXX) || exit 1; snd_test tono \"$f\" 660 >/dev/null 2>&1;"
        "timeout 8 paplay \"$f\" 2>/dev/null || timeout 8 aplay -q \"$f\" 2>/dev/null; r=$?; rm -f \"$f\"; exit $r";
    char *argv[4] = {"bash", "-c", (char *)cmd, NULL};
    g_msg[0] = 0;
    g_snd_pid = spawn_args("/bin/bash", argv, 3);
    return 1;
  }
  return 0;
}

// ---- Pre-ajustes de apariencia (kernel/gfx/uiprefs.c) ----
#define PRESET_N 5
static const char *const k_preset_name[PRESET_N] = {"Aurora", "Cristal", "Sólido", "Compacto", "Grafito"};
static const char *const k_preset_desc[PRESET_N] = {
    "El de siempre: cristal desenfocado y esquinas suaves.",
    "Más transparente y más desenfoque, acento azul hielo.",
    "Sin transparencias: ventanas, Dock y barra opacos (más rápido).",
    "Esquinas pequeñas, Dock más bajo: más espacio para las ventanas.",
    "Tonos grafito neutros y menos transparencia, acento gris azulado."};
// alfa de las ventanas (0..255), radio, ancho relativo del Dock, acento
static const int k_preset_alpha[PRESET_N] = {170, 120, 255, 170, 215};
static const int k_preset_rad[PRESET_N] = {7, 9, 5, 3, 6};
static const int k_preset_dock[PRESET_N] = {100, 100, 100, 82, 92};
static const uint32_t k_preset_acc[PRESET_N] = {0xFF3EE89B, 0xFF5AC8FA, 0xFF3EE89B, 0xFF3EE89B, 0xFF8E9AAF};
#define PRE_Y (BODY_Y + 268)
#define PRE_H 88

static void preset_rect(int i, int *x, int *w) {
  int tw = CW, gap = 12;
  *w = (tw - gap * (PRESET_N - 1)) / PRESET_N;
  *x = CX + i * (*w + gap);
}

static void draw_presets(void) {
  int fh = g_font->height, light = (int)(g_theme_seen & 1);
  text(CX, PRE_Y - 28, "Estilo", P->text);
  for (int i = 0; i < PRESET_N; i++) {
    int x, w;
    preset_rect(i, &x, &w);
    int on = g_uip.preset == i, y = PRE_Y;
    if (on)
      stroke_round(x - 4, y - 4, w + 8, PRE_H + 8, 12, 3, P->accent, P->bg);
    uint32_t desk = light ? 0xFFCFD8E3 : 0xFF0F2A2E;
    uint32_t deco = light ? 0xFFF2B8A0 : 0xFF2E6B5E;
    fill_round(x, y, w, PRE_H, 8, desk);
    fill_round(x + w / 2, y + 8, w / 2 - 6, PRE_H / 2, 20, deco); // "paisaje" del fondo
    uint32_t base = i == 4 ? (light ? 0xFFDADDE2 : 0xFF262A31) : (light ? 0xFFFFFFFF : 0xFF1E1E1E);
    uint32_t winc = mix(desk, base, k_preset_alpha[i]);
    uint32_t barc = mix(desk, base, k_preset_alpha[i] - 40 > 0 ? k_preset_alpha[i] - 40 : 0);
    fill(x, y, w, 7, barc);
    int ww = w - 34, wh = PRE_H - 34;
    fill_round(x + 10, y + 13, ww, wh, k_preset_rad[i], winc);
    fill_round(x + 16, y + 19, 4, 4, 2, 0xFFFF6A3D);
    fill_round(x + 22, y + 19, 4, 4, 2, 0xFF4DA3FF);
    fill_round(x + 28, y + 19, 4, 4, 2, k_preset_acc[i]);
    int dw = (w - 40) * k_preset_dock[i] / 100, dh = 9 * k_preset_dock[i] / 100;
    fill_round(x + (w - dw) / 2, y + PRE_H - dh - 4, dw, dh, dh / 2, barc);
    round_corners(x, y, w, PRE_H, 8, P->bg);
    int tw2 = ui_text_width(g_font, k_preset_name[i]);
    text(x + (w - tw2) / 2, y + PRE_H + 10, k_preset_name[i], on ? P->text : P->dim);
    hit(x, y, w, PRE_H + 10 + fh, H_PRESET, i);
  }
  int p = g_uip.preset >= 0 && g_uip.preset < PRESET_N ? g_uip.preset : 0;
  text_fit(CX, PRE_Y + PRE_H + 18 + fh + 12, k_preset_desc[p], CW, P->dim);
}

// ---- Barra superior ----
typedef struct {
  unsigned bit;
  const char *name, *sub;
} bar_opt_t;
static const bar_opt_t k_bar_opts[] = {
    {UIP_BAR_SECONDS, "Mostrar los segundos", NULL},
    {UIP_BAR_12H, "Formato de 12 horas", "3:05 p. m. en vez de 15:05"},
    {UIP_BAR_WEEKDAY, "Día de la semana", NULL},
    {UIP_BAR_DATE, "Fecha", NULL},
    {UIP_BAR_YEAR, "Año en la fecha", NULL},
    {UIP_BAR_BAT, "Batería", NULL},
    {UIP_BAR_BATPCT, "Porcentaje de la batería", NULL},
    {UIP_BAR_NET, "Red (Wi-Fi / Ethernet)", NULL},
    {UIP_BAR_VOL, "Volumen", NULL},
    {UIP_BAR_CPU, "Uso del procesador", "CPU 12%"},
    {UIP_BAR_RAM, "Memoria en uso", "RAM 2,8 GB"},
};
#define BAR_NOPT ((int)(sizeof(k_bar_opts) / sizeof(k_bar_opts[0])))

static void bar_preview(char *o, size_t cap) {
  static const char *const wd[] = {"dom", "lun", "mar", "mié", "jue", "vie", "sáb"};
  static const char *const mo[] = {"ene", "feb", "mar", "abr", "may", "jun",
                                   "jul", "ago", "sept", "oct", "nov", "dic"};
  time_t now = time(NULL);
  struct tm tm;
  localtime_r(&now, &tm);
  unsigned f = g_uip.menubar;
  char d[48] = "", t[24];
  size_t n = 0;
  if (f & UIP_BAR_WEEKDAY)
    n += (size_t)snprintf(d + n, sizeof(d) - n, "%s", wd[tm.tm_wday]);
  if ((f & UIP_BAR_DATE) && n < sizeof(d)) {
    n += (size_t)snprintf(d + n, sizeof(d) - n, "%s%d %s", n ? " " : "", tm.tm_mday, mo[tm.tm_mon]);
    if ((f & UIP_BAR_YEAR) && n < sizeof(d))
      n += (size_t)snprintf(d + n, sizeof(d) - n, " %d", tm.tm_year + 1900);
  }
  int h = tm.tm_hour;
  if (f & UIP_BAR_12H)
    h = h % 12 ? h % 12 : 12;
  if (f & UIP_BAR_SECONDS)
    snprintf(t, sizeof(t), (f & UIP_BAR_12H) ? "%d:%02d:%02d" : "%02d:%02d:%02d", h, tm.tm_min, tm.tm_sec);
  else
    snprintf(t, sizeof(t), (f & UIP_BAR_12H) ? "%d:%02d" : "%02d:%02d", h, tm.tm_min);
  if (f & UIP_BAR_12H)
    snprintf(t + strlen(t), sizeof(t) - strlen(t), "%s", tm.tm_hour < 12 ? " a. m." : " p. m.");
  snprintf(o, cap, "%s%s%s", d, d[0] ? "  " : "", t);
}

static void draw_barra(void) {
  int fh = g_font->height, w = CW;
  // Vista previa de la zona derecha de la barra
  fill_round(CX, BODY_Y, w, 34, 10, P->card);
  char pv[96];
  bar_preview(pv, sizeof(pv));
  char extra[64] = "";
  if (g_uip.menubar & UIP_BAR_CPU)
    snprintf(extra + strlen(extra), sizeof(extra) - strlen(extra), "CPU 12%%   ");
  if (g_uip.menubar & UIP_BAR_RAM)
    snprintf(extra + strlen(extra), sizeof(extra) - strlen(extra), "RAM 2,8 GB   ");
  if ((g_uip.menubar & UIP_BAR_BAT) && (g_uip.menubar & UIP_BAR_BATPCT))
    snprintf(extra + strlen(extra), sizeof(extra) - strlen(extra), "87 %%");
  int pw = ui_text_width(g_font, pv);
  text(CX + w - 16 - pw, BODY_Y + (34 - fh) / 2, pv, P->text);
  if (extra[0])
    text(CX + w - 16 - pw - 24 - ui_text_width(g_font, extra), BODY_Y + (34 - fh) / 2, extra, P->dim);
  int y = BODY_Y + 46, rh = 36;
  card(CX, y, w, rh * BAR_NOPT);
  for (int i = 0; i < BAR_NOPT; i++) {
    const bar_opt_t *o = &k_bar_opts[i];
    int ry = y + i * rh;
    if (i)
      card_sep(CX, ry, w);
    text(CX + 16, ry + (rh - fh) / 2, o->name, P->text);
    if (o->sub)
      text(CX + 30 + ui_text_width(g_font, o->name), ry + (rh - fh) / 2, o->sub, P->dim);
    draw_switch(CX + w - 16 - 38, ry + (rh - 22) / 2, (g_uip.menubar & o->bit) != 0, k_sec_col[S_BARRA]);
    hit(CX, ry, w, rh, H_BAR_OPT, i);
  }
}

// ---- Batería (/sys/class/power_supply/BAT0) ----
static struct {
  int have, cap;
  char status[24];
  long long en_now, en_full, en_design, power, volt, cycles;
} g_bat;

static long long sys_ll(const char *f) {
  char p[96], b[48];
  snprintf(p, sizeof(p), "/sys/class/power_supply/BAT0/%s", f);
  if (read_small(p, b, sizeof(b)) <= 0)
    return -1;
  return strtoll(b, NULL, 10);
}

static void load_bat(void) {
  char b[48];
  g_bat.have = read_small("/sys/class/power_supply/BAT0/status", b, sizeof(b)) > 0;
  if (!g_bat.have)
    return;
  char *nl = strchr(b, '\n');
  if (nl)
    *nl = 0;
  snprintf(g_bat.status, sizeof(g_bat.status), "%s", b);
  g_bat.cap = (int)sys_ll("capacity");
  g_bat.en_now = sys_ll("energy_now");
  g_bat.en_full = sys_ll("energy_full");
  g_bat.en_design = sys_ll("energy_full_design");
  g_bat.power = sys_ll("power_now");
  g_bat.volt = sys_ll("voltage_now");
  g_bat.cycles = sys_ll("cycle_count");
}

static void draw_bateria(void) {
  int fh = g_font->height, w = CW;
  uint32_t C = k_sec_col[S_BATERIA];
  if (!g_bat.have) {
    card(CX, BODY_Y, w, 64);
    tile(S_BATERIA, CX + 12, BODY_Y + 12, 40, 0);
    text(CX + 64, BODY_Y + 14, "Este equipo no tiene batería", P->text);
    text_fit(CX + 64, BODY_Y + 17 + fh, "Es de sobremesa, o su firmware no informa de ella.", w - 80, P->dim);
  } else {
    int charging = !strcmp(g_bat.status, "Charging"), full = !strcmp(g_bat.status, "Full");
    int disch = !strcmp(g_bat.status, "Discharging");
    card(CX, BODY_Y, w, 104);
    char pc[16];
    snprintf(pc, sizeof(pc), "%d %%", g_bat.cap < 0 ? 0 : g_bat.cap);
    text_b(CX + 16, BODY_Y + 14, pc, P->text);
    const char *st = charging ? "Cargando" : full ? "Carga completa" : disch ? "Usando la batería" : "Enchufado, sin cargar";
    text(CX + 30 + ui_text_width(font_system_ui_bold(), pc), BODY_Y + 14, st, P->dim);
    // barra de carga
    int bw = w - 32, bx = CX + 16, by = BODY_Y + 24 + fh;
    fill_round(bx, by, bw, 14, 7, P->line);
    int cap = g_bat.cap < 0 ? 0 : g_bat.cap > 100 ? 100 : g_bat.cap;
    uint32_t fc = cap <= 15 && !charging ? 0xFFEF4444 : cap <= 30 && !charging ? 0xFFF59E0B : C;
    if (cap)
      fill_round(bx, by, bw * cap / 100 < 14 ? 14 : bw * cap / 100, 14, 7, fc);
    char est[96] = "";
    if (g_bat.power > 0 && disch && g_bat.en_now > 0) {
      long long mins = g_bat.en_now * 60 / g_bat.power;
      snprintf(est, sizeof(est), "Quedan unas %lld h %02lld min al ritmo actual", mins / 60, mins % 60);
    } else if (g_bat.power > 0 && charging && g_bat.en_full > g_bat.en_now) {
      long long mins = (g_bat.en_full - g_bat.en_now) * 60 / g_bat.power;
      snprintf(est, sizeof(est), "Carga completa en unas %lld h %02lld min", mins / 60, mins % 60);
    } else if (disch) {
      snprintf(est, sizeof(est), "Calculando el tiempo que queda...");
    }
    if (est[0])
      text(CX + 16, by + 26, est, P->dim);
    // Estado
    int y = BODY_Y + 116;
    card(CX, y, w, 36 * 4);
    char v[64];
    if (g_bat.en_full > 0 && g_bat.en_design > 0) {
      int health = (int)(g_bat.en_full * 100 / g_bat.en_design);
      snprintf(v, sizeof(v), "%d %% (%.1f de %.1f Wh)", health > 100 ? 100 : health, g_bat.en_full / 1e6,
               g_bat.en_design / 1e6);
    } else
      snprintf(v, sizeof(v), "sin datos");
    y = row_kv(CX, y, w, "Salud (capacidad máxima)", v);
    card_sep(CX, y, w);
    if (g_bat.power >= 0)
      snprintf(v, sizeof(v), "%.1f W", g_bat.power / 1e6);
    else
      snprintf(v, sizeof(v), "sin datos");
    y = row_kv(CX, y, w, charging ? "Potencia de carga" : "Consumo actual", v);
    card_sep(CX, y, w);
    if (g_bat.volt > 0)
      snprintf(v, sizeof(v), "%.2f V", g_bat.volt / 1e6);
    else
      snprintf(v, sizeof(v), "sin datos");
    y = row_kv(CX, y, w, "Voltaje", v);
    card_sep(CX, y, w);
    if (g_bat.cycles > 0)
      snprintf(v, sizeof(v), "%lld", g_bat.cycles);
    else
      snprintf(v, sizeof(v), "no lo indica el firmware");
    y = row_kv(CX, y, w, "Ciclos de carga", v);
  }
  // Opciones (valen también sin batería)
  int y = g_bat.have ? BODY_Y + 116 + 36 * 4 + 12 : BODY_Y + 76;
  card(CX, y, w, 36 * 2 + 8);
  text(CX + 16, y + 8 + (36 - fh) / 2, "Ahorro de energía", P->text);
  text(CX + 30 + ui_text_width(g_font, "Ahorro de energía"), y + 8 + (36 - fh) / 2,
       "animaciones a 30 fps, menos consultas de estado", P->dim);
  draw_switch(CX + w - 16 - 38, y + 8 + 7, g_uip.power_save, C);
  hit(CX, y, w, 44, H_POWER_SAVE, 0);
  card_sep(CX, y + 44, w);
  text(CX + 16, y + 44 + (36 - fh) / 2, "Porcentaje en la barra superior", P->text);
  draw_switch(CX + w - 16 - 38, y + 44 + 7, (g_uip.menubar & UIP_BAR_BATPCT) != 0, C);
  hit(CX, y + 44, w, 36, H_BAR_BIT, UIP_BAR_BATPCT);
}

// ---- Fecha y hora ----
typedef struct {
  const char *zone, *name;
} tz_opt_t;
static const tz_opt_t k_zones[] = {
    {"Europe/Madrid", "Madrid"},       {"Atlantic/Canary", "Canarias"},   {"Europe/Lisbon", "Lisboa"},
    {"Europe/London", "Londres"},      {"Europe/Paris", "París"},         {"Europe/Berlin", "Berlín"},
    {"Europe/Rome", "Roma"},           {"Europe/Athens", "Atenas"},       {"Europe/Moscow", "Moscú"},
    {"Africa/Casablanca", "Casablanca"}, {"America/Mexico_City", "Ciudad de México"},
    {"America/Bogota", "Bogotá"},      {"America/Lima", "Lima"},          {"America/Caracas", "Caracas"},
    {"America/Santiago", "Santiago"},  {"America/Argentina/Buenos_Aires", "Buenos Aires"},
    {"America/Sao_Paulo", "São Paulo"}, {"America/New_York", "Nueva York"}, {"America/Chicago", "Chicago"},
    {"America/Los_Angeles", "Los Ángeles"}, {"Asia/Tokyo", "Tokio"},      {"Asia/Shanghai", "Shanghái"},
    {"Asia/Kolkata", "India"},         {"Australia/Sydney", "Sídney"},    {"", "UTC"},
};
#define TZ_N ((int)(sizeof(k_zones) / sizeof(k_zones[0])))
static int g_set_on; // editando la hora a mano
static int g_set[5]; // dia, mes, año, hora, minuto (locales)

static int days_in_month(int m, int y) {
  static const int d[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (m == 2 && ((y % 4 == 0 && y % 100) || y % 400 == 0))
    return 29;
  return d[(m - 1) % 12];
}

static void set_from_now(void) {
  time_t now = time(NULL);
  struct tm tm;
  localtime_r(&now, &tm);
  g_set[0] = tm.tm_mday;
  g_set[1] = tm.tm_mon + 1;
  g_set[2] = tm.tm_year + 1900;
  g_set[3] = tm.tm_hour;
  g_set[4] = tm.tm_min;
}

static void tz_env(void) {
  char tz[96];
  snprintf(tz, sizeof(tz), ":%s", g_uip.tz[0] ? g_uip.tz : "UTC");
  setenv("TZ", tz, 1);
  tzset();
}

static void draw_hora(void) {
  int fh = g_font->height, w = CW;
  uint32_t C = k_sec_col[S_HORA];
  tz_env();
  time_t now = time(NULL);
  struct tm tm;
  localtime_r(&now, &tm);
  static const char *const wdl[] = {"domingo", "lunes", "martes", "miércoles", "jueves", "viernes", "sábado"};
  static const char *const mol[] = {"enero", "febrero", "marzo", "abril", "mayo", "junio", "julio",
                                    "agosto", "septiembre", "octubre", "noviembre", "diciembre"};
  card(CX, BODY_Y, w, 62);
  char b[96];
  snprintf(b, sizeof(b), "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
  text_b(CX + 16, BODY_Y + 12, b, P->text);
  snprintf(b, sizeof(b), "%s, %d de %s de %d", wdl[tm.tm_wday], tm.tm_mday, mol[tm.tm_mon], tm.tm_year + 1900);
  text(CX + 16, BODY_Y + 16 + fh, b, P->dim);
  long off = tm.tm_gmtoff;
  snprintf(b, sizeof(b), "%s  (UTC%c%ld:%02ld)", g_uip.tz[0] ? g_uip.tz : "UTC", off < 0 ? '-' : '+',
           (off < 0 ? -off : off) / 3600, ((off < 0 ? -off : off) % 3600) / 60);
  int bw = ui_text_width(g_font, b);
  text(CX + w - 16 - bw, BODY_Y + 12, b, P->dim);

  // Automático
  int y = BODY_Y + 72;
  card(CX, y, w, 44);
  text(CX + 16, y + (44 - fh) / 2, "Poner en hora por internet", P->text);
  if (g_sync_info[0])
    text(CX + 30 + ui_text_width(g_font, "Poner en hora por internet"), y + (44 - fh) / 2, g_sync_info, P->dim);
  draw_switch(CX + w - 16 - 38, y + 11, g_uip.auto_time, C);
  hit(CX + w - 70, y, 70, 44, H_AUTO_TIME, 0);
  btn(CX + w - 16 - 38 - 14 - 120, y + 8, 120, 28, "Sincronizar", P->line, P->text);
  hit(CX + w - 16 - 38 - 14 - 120, y + 8, 120, 28, H_SYNC_NOW, 0);

  // Manual: dia / mes / año  hora : minuto
  y += 54;
  card(CX, y, w, 118);
  text(CX + 16, y + 12 + (30 - fh) / 2, "Ajustar a mano", P->text);
  if (!g_set_on)
    set_from_now();
  static const char *const lab[5] = {"día", "mes", "año", "hora", "min"};
  int x = CX + 16;
  for (int i = 0; i < 5; i++) {
    char v[8];
    snprintf(v, sizeof(v), i == 2 ? "%04d" : "%02d", g_set[i]);
    int cw = i == 2 ? 46 : 32;
    aui_text_box(&cv, x + 26 + (cw - ui_text_width(font_system_ui_small(), lab[i])) / 2, y + 50, cw + 20, 20, lab[i], P->dim, font_system_ui_small(), 0);
    btn(x, y + 74, 26, 30, "", P->line, P->text);
    aic_draw(&cv, "sim-list-remove", x + 7, y + 83, 12, P->text);
    hit(x, y + 74, 26, 30, H_SET_DEC, i);
    aui_text_centered(&cv, x + 26, y + 74, cw, 30, v, g_set_on ? P->text : P->dim, g_font);
    btn(x + 26 + cw, y + 74, 26, 30, "", P->line, P->text);
    aic_draw(&cv, "sim-list-add", x + 26 + cw + 7, y + 83, 12, P->text);
    hit(x + 26 + cw, y + 74, 26, 30, H_SET_INC, i);
    x += 26 + cw + 26 + 6;
  }
  btn(CX + w - 16 - 84, y + 12, 84, 30, "Aplicar", g_set_on ? C : P->line, g_set_on ? 0xFFFFFFFF : P->dim);
  hit(CX + w - 16 - 84, y + 12, 84, 30, H_SET_APPLY, 0);

  // Zona horaria
  y += 134;
  text(CX, y, "Zona horaria", P->text);
  y += fh + 10;
  int cols = 4, gap = 8, cw = (w - gap * (cols - 1)) / cols, ch = 28;
  for (int i = 0; i < TZ_N; i++) {
    int cx = CX + (i % cols) * (cw + gap), cy = y + (i / cols) * (ch + 6);
    int on = !strcmp(g_uip.tz, k_zones[i].zone);
    fill_round(cx, cy, cw, ch, 8, on ? C : P->card);
    text_fit(cx + 10, cy + (ch - fh) / 2, k_zones[i].name, cw - 16, on ? 0xFFFFFFFF : P->text);
    hit(cx, cy, cw, ch, H_TZ, i);
  }
}

static void load_sync_info(void) {
  char b[64];
  g_sync_info[0] = 0;
  if (read_small("/run/aurora-ui/sync-ok", b, sizeof(b)) > 0) {
    time_t t = (time_t)strtoll(b, NULL, 10);
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(g_sync_info, sizeof(g_sync_info), "puesta en hora a las %02d:%02d", tm.tm_hour, tm.tm_min);
  } else if (read_small("/run/aurora-ui/sync-fail", b, sizeof(b)) > 0) {
    snprintf(g_sync_info, sizeof(g_sync_info), "sin conexión la última vez");
  }
}

// configuracion --hora-internet: lo lanza el servicio escritorio (root).
static int hora_internet(void) {
  long long t = uip_net_time();
  if (t <= 0) {
    FILE *f = fopen("/run/aurora-ui/sync-fail", "w");
    if (f) {
      fprintf(f, "%lld\n", (long long)time(NULL));
      fclose(f);
    }
    fprintf(stderr, "configuracion: sin hora de internet\n");
    return 1;
  }
  struct {
    int64_t s, us;
  } tv = {t, 0};
  long r = syscall(164 /* settimeofday */, (uint64_t)&tv, 0, 0, 0, 0);
  if (r != 0) {
    fprintf(stderr, "configuracion: settimeofday rechazado (%ld)\n", r);
    return 1;
  }
  unlink("/run/aurora-ui/sync-fail");
  FILE *f = fopen("/run/aurora-ui/sync-ok", "w");
  if (f) {
    fprintf(f, "%lld\n", t);
    fclose(f);
  }
  fprintf(stderr, "configuracion: hora de internet aplicada (%lld)\n", t);
  return 0;
}

static long long days_civil(int y, int m, int d) { return uip_days_from_civil(y, m, d); }

static int prefs_hit(int id, int arg) {
  switch (id) {
  case H_PRESET:
    if (arg >= 0 && arg < PRESET_N && g_uip.preset != arg) {
      g_uip.preset = arg;
      uir_send(NULL);
    }
    return 1;
  case H_BAR_OPT:
    g_uip.menubar ^= k_bar_opts[arg].bit;
    uir_send(NULL);
    return 1;
  case H_BAR_BIT:
    g_uip.menubar ^= (unsigned)arg;
    uir_send(NULL);
    return 1;
  case H_POWER_SAVE:
    g_uip.power_save = !g_uip.power_save;
    uir_send(NULL);
    return 1;
  case H_AUTO_TIME:
    g_uip.auto_time = !g_uip.auto_time;
    uir_send(g_uip.auto_time ? "sync=1\n" : NULL);
    return 1;
  case H_SYNC_NOW:
    uir_send("sync=1\n");
    snprintf(g_sync_info, sizeof(g_sync_info), "conectando...");
    return 1;
  case H_TZ:
    snprintf(g_uip.tz, sizeof(g_uip.tz), "%s", k_zones[arg].zone);
    uir_send(NULL);
    g_set_on = 0;
    return 1;
  case H_SET_INC:
  case H_SET_DEC: {
    if (!g_set_on)
      set_from_now();
    g_set_on = 1;
    int d = id == H_SET_INC ? 1 : -1;
    static const int lo[5] = {1, 1, 2000, 0, 0}, hi[5] = {31, 12, 2099, 23, 59};
    int v = g_set[arg] + d;
    int top = arg == 0 ? days_in_month(g_set[1], g_set[2]) : hi[arg];
    if (v > top)
      v = lo[arg];
    if (v < lo[arg])
      v = top;
    g_set[arg] = v;
    if (g_set[0] > days_in_month(g_set[1], g_set[2]))
      g_set[0] = days_in_month(g_set[1], g_set[2]);
    return 1;
  }
  case H_SET_APPLY: {
    if (!g_set_on)
      return 1;
    tz_env();
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    long long local = days_civil(g_set[2], g_set[1], g_set[0]) * 86400LL + g_set[3] * 3600 + g_set[4] * 60;
    long long utc = local - tm.tm_gmtoff;
    char ex[64];
    snprintf(ex, sizeof(ex), "settime=%lld\n", utc);
    if (g_uip.auto_time) { // si no, la sincronizacion lo desharia
      g_uip.auto_time = 0;
      snprintf(g_msg, sizeof(g_msg), "Puesta en hora automática desactivada");
    }
    uir_send(ex);
    g_set_on = 0;
    return 1;
  }
  }
  return 0;
}

static int side_y(int i) {
  int g = i >= S_DISP ? 3 : i >= S_RED ? 2 : 1;
  return 6 + g * 34 + i * 33;
}
static int g_sscroll; // la barra lateral también se desplaza si no cabe
static int g_side_hover = -1;

static void redraw(void) {
  aui_fill(&cv, 0, 0, WIN_W, cv.h, P->bg);
  g_nhit = 0;
  aui_text_box(&cv, CX, HEAD_Y - 6, WIN_W - CX - 28, 30, k_sections[g_sec], P->text, font_system_ui_title(), 0);
  aui_text_box(&cv, CX, HEAD_Y + 24, WIN_W - CX - 28, 22, k_sec_desc[g_sec], P->dim, g_font, 0);
  switch (g_sec) {
  case S_APARIENCIA: draw_apariencia(); break;
  case S_FONDO: draw_fondo(); break;
  case S_PANTALLA: draw_pantalla(); break;
  case S_SONIDO: draw_sonido(); break;
  case S_RED: draw_red(); break;
  case S_WIFI: draw_wifi(); break;
  case S_DISP: draw_disp(); break;
  case S_BT: draw_bt(); break;
  case S_FW: draw_fw(); break;
  case S_ALMAC: draw_almac(); break;
  case S_ACTUAL: draw_actual(); break;
  case S_ACERCA: draw_acerca(); break;
  case S_BARRA: draw_barra(); break;
  case S_BATERIA: draw_bateria(); break;
  case S_HORA: draw_hora(); break;
  }
  // Hasta dónde llega lo dibujado: de ahí sale cuánto se puede desplazar.
  int end = cv.h - 1;
  for (; end > 0; end--) {
    const uint32_t *row = &g_px[end * WIN_W];
    int x = CX;
    while (x < WIN_W && row[x] == P->bg)
      x++;
    if (x < WIN_W)
      break;
  }
  g_pmax = end + 24 - g_vh;
  g_pmax = g_pmax < 0 ? 0 : g_pmax;
  g_pscroll = g_pscroll > g_pmax ? g_pmax : g_pscroll;
  if (g_msg[0]) { // aviso pasajero sobre el borde de abajo
    int tw = ui_text_width(g_font, g_msg) + 36, y = g_pscroll + g_vh - 56;
    tw = tw > CW ? CW : tw;
    fill_round(CX - 1, y - 1, tw + 2, 40, 13, P->line);
    fill_round(CX, y, tw, 38, 12, P->side);
    aui_text_box(&cv, CX + 18, y, tw - 34, 38, g_msg, P->text, g_font, 0);
  }
  aui_scrollbar(&cv, WIN_W - 10, g_pscroll + 6, g_vh - 12, g_vh + g_pmax, g_vh, g_pscroll, aui_mix(P->line, P->dim, 90));
  // Lateral, con su propio desplazamiento.
  int top = g_pscroll, smax = side_y(S_COUNT - 1) + 42 - g_vh;
  g_sscroll = g_sscroll > smax ? smax : g_sscroll;
  g_sscroll = g_sscroll < 0 ? 0 : g_sscroll;
  fill(0, 0, SIDE_W, cv.h, P->side);
  static const char *const grp[3] = {"Personalización", "Conexiones", "Sistema"};
  for (int i = 0; i < S_COUNT; i++) {
    int y = top + side_y(i) - g_sscroll, on = i == g_sec;
    if (i == 0 || i == S_RED || i == S_DISP)
      aui_text_box(&cv, 22, y - 27, SIDE_W - 40, 24, grp[i == 0 ? 0 : i == S_RED ? 1 : 2], P->dim, font_system_ui_small(), 0);
    if (on || i == g_side_hover)
      fill_round(10, y, SIDE_W - 20, 32, 9, on ? P->sel : aui_mix(P->side, P->sel, 130));
    tile(i, 16, y + 3, 26, 0);
    aui_text_box(&cv, 52, y, SIDE_W - 70, 32, k_sections[i], on ? P->sel_text : P->text, g_font, 0);
  }
  fill(SIDE_W - 1, 0, 1, cv.h, P->line);
  sys_win_blit(g_win, 0, 0, WIN_W, g_vh, 0, g_pscroll, WIN_W, g_px);
  g_dirty = 0;
}

static void set_section(int s) {
  if (s < 0 || s >= S_COUNT || s == g_sec)
    return;
  g_sec = s;
  g_pscroll = 0;
  if (side_y(s) - g_sscroll < 30)
    g_sscroll = side_y(s) - 36;
  else if (side_y(s) + 40 - g_sscroll > g_vh)
    g_sscroll = side_y(s) + 40 - g_vh;
  g_editing = 0;
  g_pw_edit = 0;
  g_fw_editing = 0;
  g_wf_sel[0] = 0;
  g_msg[0] = 0;
  if (s == S_FONDO && !g_walls_loaded)
    load_walls();
  refresh_live();
  g_dirty = 1;
}

static void wifi_connect_to(const char *name, const char *pass, int known) {
  char ssid[40]; // copia: name puede ser g_wf_sel, que se vacía más abajo
  snprintf(ssid, sizeof(ssid), "%s", name);
  if (g_wf_pid > 0) {
    snprintf(g_msg, sizeof(g_msg), "Espera: todavía hay otra operación Wi-Fi en curso.");
    return;
  }
  g_wf_pid = known ? wf_run("reconnect", ssid, NULL) : wf_run("connect", ssid, pass);
  g_wf_fail[0] = 0;
  if (g_wf_pid <= 0) {
    g_wf_pid = 0;
    snprintf(g_msg, sizeof(g_msg), "No se pudo ejecutar aurora-wifi.");
    return;
  }
  g_wf_connecting = 1;
  snprintf(g_wf_target, sizeof(g_wf_target), "%s", ssid);
  g_wf_sel[0] = 0;
  g_pw_edit = 0;
  g_pw[0] = 0;
  snprintf(g_msg, sizeof(g_msg), "Conectando a %s...", ssid);
  snprintf(g_wf_state, sizeof(g_wf_state), "connecting");
  snprintf(g_wf_ssid, sizeof(g_wf_ssid), "%s", ssid);
}

static int on_hit(int id, int arg) {
  if (id == H_SND_MUTE || id == H_SND_TEST)
    return sound_hit(id);
  switch (id) {
  case H_GOTO:
    set_section(arg);
    return 1;
  case H_UPD_CHECK:
    upd_request("check");
    snprintf(g_upd.state, sizeof(g_upd.state), "busy");
    return 1;
  case H_UPD_APPLY:
    upd_request("apply");
    snprintf(g_upd.state, sizeof(g_upd.state), "busy");
    return 1;
  case H_UPD_ROLLBACK:
    upd_request("rollback");
    snprintf(g_upd.state, sizeof(g_upd.state), "busy");
    return 1;
  case H_WF_SCAN:
    if (!wf_busy()) {
      g_wf_fail[0] = 0;
      g_wf_pid = wf_run("scan", NULL, NULL);
      g_msg[0] = 0;
      snprintf(g_wf_state, sizeof(g_wf_state), "scanning");
    }
    return 1;
  case H_WF_DISC:
    g_wf_fail[0] = 0;
    wf_run("disconnect", NULL, NULL);
    g_msg[0] = 0;
    return 1;
  case H_WF_CONN: {
    wf_row_t *r = &g_wf[arg];
    if (r->known || !strcmp(r->sec, "open")) {
      wifi_connect_to(r->ssid, "", r->known);
    } else {
      snprintf(g_wf_sel, sizeof(g_wf_sel), "%s", r->ssid);
      g_pw[0] = 0;
      g_pw_edit = 1;
    }
    return 1;
  }
  case H_WF_FORGET: {
    int pid = wf_run("forget", g_wf[arg].ssid, NULL);
    if (pid > 0) {
      int st;
      waitpid(pid, &st, 0);
    }
    load_wifi();
    return 1;
  }
  case H_WF_CANCEL:
    g_wf_sel[0] = 0;
    g_pw[0] = 0;
    g_pw_edit = 0;
    return 1;
  case H_WF_PW:
    g_pw_edit = 1;
    return 1;
  case H_WF_PWGO:
    if (strlen(g_pw) < 8)
      aui_info("La clave es demasiado corta", "Las redes Wi-Fi con WPA2 piden una clave de al menos 8 caracteres.");
    else
      wifi_connect_to(g_wf_sel, g_pw, 0);
    return 1;
  case H_WF_PAGE:
    g_wf_page = g_wf_page + arg < 0 ? 0 : g_wf_page + arg;
    return 1;
  case H_FW_TOGGLE:
    fw_cmd(g_fw_on ? "disable" : "enable");
    g_msg[0] = 0;
    load_fw();
    return 1;
  case H_FW_PROFILE:
    fw_profile(arg);
    load_fw();
    return 1;
  case H_FW_SAVE:
    if (fw_tool("save", NULL) == 0)
      snprintf(g_msg, sizeof(g_msg), "Reglas guardadas: se cargarán en el próximo arranque.");
    else
      snprintf(g_msg, sizeof(g_msg), "No se pudieron guardar las reglas (¿no hay disco de datos?).");
    return 1;
  case H_FW_DEL: {
    char c[40];
    snprintf(c, sizeof(c), "del %s %d", arg >= 100 ? "out" : "in", arg % 100);
    fw_cmd(c);
    g_msg[0] = 0;
    load_fw();
    return 1;
  }
  case H_FW_PORT:
    if (arg == 1)
      fw_open_port();
    else
      g_fw_editing = 1;
    return 1;
  case H_DISP_FILT:
    g_disp_filter = arg;
    g_disp_page = 0;
    return 1;
  case H_DISP_PAGE:
    g_disp_page = g_disp_page + arg < 0 ? 0 : g_disp_page + arg;
    return 1;
  default:
    return prefs_hit(id, arg);
  }
  return 0;
}

static void on_click(int x, int y) {
  if (x < SIDE_W) {
    for (int i = 0; i < S_COUNT; i++) {
      int ry = side_y(i) - g_sscroll + g_pscroll;
      if (y >= ry && y < ry + 33)
        set_section(i);
    }
    return;
  }
  for (int i = g_nhit - 1; i >= 0; i--) {
    const hit_t *h = &g_hit[i];
    if (x >= h->x && x < h->x + h->w && y >= h->y && y < h->y + h->h) {
      if (h->id == H_SL_VOL || h->id == H_SL_BRI) {
        g_sl_drag = h->id;
        slider_to(g_sl_drag, x);
        return;
      }
      if (on_hit(h->id, h->arg))
        g_dirty = 1;
      return;
    }
  }
  if (g_pw_edit) {
    g_pw_edit = 0;
    g_wf_sel[0] = 0;
  }
  g_fw_editing = 0;
  if (g_sec == S_APARIENCIA && y >= MODE_Y && y < MODE_Y + MODE_H + 30) {
    for (int i = 0; i < 2; i++) {
      int bx = CX + i * (MODE_W + 24);
      if (x >= bx && x < bx + MODE_W) {
        int light = i == 0;
        if (light != (int)(g_theme_seen & 1)) {
          if (sys_theme_set(light) != 0)
            aui_error("No se pudo cambiar el modo", "El sistema no aplicó el modo claro/oscuro. Inténtalo de nuevo.");
        }
      }
    }
  } else if (g_sec == S_FONDO) {
    for (int i = 0; i < g_nwall; i++) {
      int wx, wy;
      wall_rect(i, &wx, &wy);
      if (x >= wx && x < wx + TH_W && y >= wy && y < wy + TH_H + 26)
        choose_wall(i);
    }
  } else if (g_sec == S_BT) {
    bt_click(x, y);
  } else if (g_sec == S_ACERCA && y >= HOST_Y && y < HOST_Y + 36) {
    if (!g_editing) {
      g_editing = 1;
      snprintf(g_edit, sizeof(g_edit), "%s", g_hostname);
      g_msg[0] = 0;
    }
  } else if (g_editing) {
    g_editing = 0;
  }
  g_dirty = 1;
}

static int g_esc_n;
static char g_esc[8];

static void on_byte(unsigned char c) {
  if (g_esc_n > 0) {
    g_esc[g_esc_n++] = (char)c;
    if (g_esc_n >= 3 && ((c >= 'A' && c <= 'Z') || c == '~')) {
      g_esc[g_esc_n] = 0;
      if (!g_editing && !g_pw_edit && !g_fw_editing) {
        if (!strcmp(g_esc + 1, "[A"))
          set_section(g_sec - 1);
        else if (!strcmp(g_esc + 1, "[B"))
          set_section(g_sec + 1);
      }
      g_esc_n = 0;
    } else if (g_esc_n >= (int)sizeof(g_esc) - 1 || (g_esc_n == 2 && c != '[' && c != 'O')) {
      g_esc_n = 0;
      if (g_editing) // Esc suelto: cancelar
        g_editing = 0;
      g_fw_editing = 0;
      if (g_pw_edit) {
        g_pw_edit = 0;
        g_wf_sel[0] = 0;
      }
      g_dirty = 1;
    }
    return;
  }
  if (c == 0x1B) {
    g_esc[0] = 0x1B;
    g_esc_n = 1;
    return;
  }
  if (c == 0x16) { // Ctrl+V en el campo abierto
    if (g_pw_edit || g_fw_editing || g_editing) {
      char t[256];
      int k = aui_clip_line(t, (int)sizeof(t));
      for (int i = 0; i < k; i++)
        on_byte((unsigned char)t[i]);
    }
    return;
  }
  if (g_pw_edit) {
    int pn = (int)strlen(g_pw);
    if (c == '\r' || c == '\n') {
      on_hit(H_WF_PWGO, 0);
    } else if (c == 0x7F || c == 0x08) {
      if (pn > 0)
        g_pw[pn - 1] = 0;
    } else if (c >= 0x20 && c < 0x7F && pn < 63) {
      g_pw[pn] = (char)c;
      g_pw[pn + 1] = 0;
    }
    g_dirty = 1;
    return;
  }
  if (g_fw_editing) {
    int fn = (int)strlen(g_fw_edit);
    if (c == '\r' || c == '\n') {
      fw_open_port();
    } else if (c == 0x7F || c == 0x08) {
      if (fn > 0)
        g_fw_edit[fn - 1] = 0;
    } else if (((c >= '0' && c <= '9') || c == '/' || c == 't' || c == 'c' || c == 'p' || c == 'u' || c == 'd') &&
               fn < 14) {
      g_fw_edit[fn] = (char)c;
      g_fw_edit[fn + 1] = 0;
    }
    g_dirty = 1;
    return;
  }
  if (!g_editing)
    return;
  int n = (int)strlen(g_edit);
  if (c == '\r' || c == '\n') {
    save_hostname();
  } else if (c == 0x7F || c == 0x08) {
    if (n > 0)
      g_edit[n - 1] = 0;
  } else if (host_char_ok(c) && n < 63) {
    g_edit[n] = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c);
    g_edit[n + 1] = 0;
  }
  g_dirty = 1;
}

// configuracion --admin fw ORDEN | nombre NOMBRE (lo llama admin_self con sudo).
static int admin_main(const char *what, const char *arg) {
  if (!strcmp(what, "fw"))
    return fw_cmd(arg) == 0 ? 0 : 1;
  if (!strcmp(what, "nombre")) {
    snprintf(g_edit, sizeof(g_edit), "%s", arg);
    for (char *c = g_edit; *c; c++)
      if (!(*c == '-' || (*c >= '0' && *c <= '9') || ((*c | 32) >= 'a' && (*c | 32) <= 'z')))
        return 1;
    size_t n = strlen(g_edit);
    if (!n || syscall(SYS_SETHOSTNAME_N, (uint64_t)g_edit, (uint64_t)n, 0, 0, 0) != 0)
      return 1;
    FILE *f = fopen("/data/aurora-hostname", "w");
    if (f) {
      fprintf(f, "%s\n", g_edit);
      fclose(f);
    }
    return 0;
  }
  return 1;
}

int main(int argc, char **argv) {
  if (argc > 3 && !strcmp(argv[1], "--admin"))
    return admin_main(argv[2], argv[3]);
  g_font = font_system_ui();
  if (!g_font)
    return 1;
  // configuracion --claro | --oscuro: cambia el modo sin abrir ventana.
  if (argc > 1 && (!strcmp(argv[1], "--claro") || !strcmp(argv[1], "--oscuro")))
    return sys_theme_set(!strcmp(argv[1], "--claro")) == 0 ? 0 : 1;
  // configuracion --hora-internet: pone el reloj en hora (lo lanza el servicio escritorio).
  if (argc > 1 && !strcmp(argv[1], "--hora-internet"))
    return hora_internet();
  // configuracion --fondo [RUTA.bmp]: pone ese fondo (sin ruta: el del modo).
  if (argc > 1 && !strcmp(argv[1], "--fondo"))
    return sys_wallpaper_set(argc > 2 ? argv[2] : "") == 0 ? 0 : 1;
  if (argc > 1) {
    for (int i = 0; i < S_COUNT; i++)
      if (!strcmp(argv[1], k_sections[i]) || (argv[1][0] == '0' + i && !argv[1][1]))
        g_sec = i;
  }
  // configuracion Wi-Fi --ssid RED: abre la página con esa red lista para escribir su clave
  for (int i = 2; i + 1 < argc; i++)
    if (!strcmp(argv[i], "--ssid")) {
      snprintf(g_wf_sel, sizeof(g_wf_sel), "%s", argv[i + 1]);
      g_pw_edit = 1;
      g_sec = S_WIFI;
    }
  load_static_info();
  load_hostname();
  uip_load(&g_uip);
  if (g_sec == S_FONDO)
    load_walls();
  refresh_live();

  uint32_t ss = sys_screen_size();
  int sw = (int)(ss >> 16), sh = (int)(ss & 0xFFFF);
  g_vh = sh > 0 && sh < 860 ? sh - 170 : 680;
  if (!aui_canvas_resize(&cv, sw > 0 && sw < 1000 ? sw - 40 : 960, g_vh + EXTRA_H))
    return 1;
  g_win = sys_win_create(170, sh > 0 && sh < 860 ? 50 : 90, WIN_W, g_vh + TITLEBAR_H, "Configuración");
  sys_win_set_min_size(g_win, 840, 420);
  if (g_win < 0)
    return 1;
  sys_win_set_icon(g_win, "/system/icons/app-configuracion.bmp");
  g_theme_seen = sys_theme_get();
  P = (g_theme_seen & 1) ? &PAL_LIGHT : &PAL_DARK;

  uint64_t last_refresh = now_ms(), last_levels = 0;
  int blink = 0;
  for (;;) {
    winsrv_event_t ev;
    while (sys_win_poll_event(g_win, &ev, 0) > 0) {
      if (ev.type == WINSRV_EV_CLOSE) {
        sys_win_destroy(g_win);
        _exit(0);
      } else if (ev.type == WINSRV_EV_TTY_INPUT) {
        on_byte((unsigned char)ev.x);
      } else if (ev.type == WINSRV_EV_MOUSE) {
        int btn = (int)(ev.data & 0xFF);
        int released = (ev.data >> 8) & 1;
        int motion = (int)((ev.data >> 9) & 1);
        ev.y += g_pscroll;
        if (btn == 64 || btn == 65) {
          int d = btn == 64 ? -60 : 60;
          if (ev.x < SIDE_W)
            g_sscroll += d;
          else
            g_pscroll = g_pscroll + d < 0 ? 0 : g_pscroll + d > g_pmax ? g_pmax : g_pscroll + d;
          g_dirty = 1;
          continue;
        }
        if (motion && !g_sl_drag) {
          int hs = -1, ho = -1, hn = -1;
          for (int i = 0; ev.x < SIDE_W && i < S_COUNT; i++)
            if (ev.y - g_pscroll + g_sscroll >= side_y(i) && ev.y - g_pscroll + g_sscroll < side_y(i) + 33)
              hs = i;
          for (int i = 0; i < g_nhit; i++) {
            const hit_t *h = &g_hit[i];
            if (g_mx >= h->x && g_mx < h->x + h->w && g_my >= h->y && g_my < h->y + h->h)
              ho = i;
            if (ev.x >= h->x && ev.x < h->x + h->w && ev.y >= h->y && ev.y < h->y + h->h)
              hn = i;
          }
          g_dirty |= hs != g_side_hover || ho != hn;
          g_side_hover = hs;
          g_mx = ev.x;
          g_my = ev.y;
        }
        if (btn == 0 && !released && !motion)
          on_click(ev.x, ev.y);
        else if (g_sl_drag && motion)
          slider_to(g_sl_drag, ev.x);
        else if (g_sl_drag && released)
          g_sl_drag = 0;
      } else if (ev.type == WINSRV_EV_RESIZE) {
        if (aui_canvas_resize(&cv, ev.x, ev.y + EXTRA_H))
          g_vh = ev.y;
        g_dirty = 1;
      } else if (ev.type == WINSRV_EV_FOCUS || ev.type == WINSRV_EV_BLUR) {
        g_dirty = 1;
      }
    }
    uint32_t th = sys_theme_get();
    if (th != g_theme_seen) {
      g_theme_seen = th;
      P = (th & 1) ? &PAL_LIGHT : &PAL_DARK;
      g_dirty = 1;
    }
    uint64_t t = now_ms();
    if (uir_check())
      g_dirty = 1;
    if ((g_sec == S_SONIDO || g_sec == S_PANTALLA) && t - last_levels >= 150) {
      last_levels = t; // al día con las teclas y el Centro de control
      if (load_levels())
        g_dirty = 1;
    }
    int period = g_sec == S_HORA ? 1000 : (g_sec == S_WIFI && wf_busy() ? 700 : 2000);
    if (t - last_refresh >= (uint64_t)period && (g_sec >= S_RED || g_sec == S_FONDO || g_sec == S_BARRA)) {
      last_refresh = t;
      refresh_live();
      g_dirty = 1;
    }
    if ((g_editing || g_pw_edit || g_fw_editing) && (int)((t / 500) & 1) != blink) {
      blink = (int)((t / 500) & 1);
      g_dirty = 1;
    }
    if (g_sec == S_FONDO && wall_thumb_step()) {
      redraw(); // una miniatura más; seguir sin esperar
      continue;
    }
    if (g_dirty)
      redraw();
    struct pollfd pfd = {-1, 0, 0};
    poll(&pfd, 1, 30);
  }
  return 0;
}
