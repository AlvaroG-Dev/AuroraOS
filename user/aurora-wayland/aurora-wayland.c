// aurora-wayland: servidor Wayland nativo de Aurora.
//
// Proceso de usuario (ABI Linux/glibc) enlazado con la libwayland-server de la
// distro, sin tocar. Cada xdg_toplevel se convierte en una ventana mas del
// compositor de Aurora (winsrv): barra de titulo, sombras, animaciones, Dock y
// foco son los nativos. Aqui solo se traduce:
//
//   wl_surface.commit  ->  sys_win_blit() al content_buffer de la ventana
//   WINSRV_EV_*        ->  eventos wl_pointer / wl_keyboard / xdg_toplevel
//   /dev/input/event0  ->  wl_keyboard (teclas con release y mapa xkb)
//
// No es Weston ni un escritorio aparte: no hay scanout propio (no toca DRM).
#define _GNU_SOURCE
#include <poll.h>
#include <dirent.h>
#include <pwd.h>
#include <errno.h>
#include <fnmatch.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <linux/input.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <drm/drm.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include "gpuimp.h"
#include <sys/un.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server.h>
#include <xcb/composite.h>
#include <xcb/sync.h>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>
#include <xkbcommon/xkbcommon.h>

#include "icons.h"
#include "cursor-shape-v1-server-protocol.h"
#include "fractional-scale-v1-server-protocol.h"
#include "org-kde-kwin-server-decoration-server-protocol.h"
#include "primary-selection-unstable-v1-server-protocol.h"
#include "viewporter-server-protocol.h"
#include "idle-inhibit-unstable-v1-server-protocol.h"
#include "linux-dmabuf-unstable-v1-server-protocol.h"
#include "linux-drm-syncobj-v1-server-protocol.h"
#include "presentation-time-server-protocol.h"
#include "xdg-activation-v1-server-protocol.h"
#include "xdg-dialog-v1-server-protocol.h"
#include "xdg-foreign-unstable-v1-server-protocol.h"
#include "xdg-foreign-unstable-v2-server-protocol.h"
#include "xdg-output-unstable-v1-server-protocol.h"
#include "xdg-decoration-unstable-v1-server-protocol.h"
#include "xdg-shell-server-protocol.h"

// ---------------------------------------------------------------------------
// ABI de winsrv (ver kernel/gfx/winsrv.h y user/syscall.h)
// ---------------------------------------------------------------------------
#define ASYS_BASE 0x1000
#define ASYS_SCREEN_SIZE (ASYS_BASE + 0x73)
#define ASYS_WIN_CREATE (ASYS_BASE + 0x10)
#define ASYS_WIN_DESTROY (ASYS_BASE + 0x11)
#define ASYS_WIN_BLIT (ASYS_BASE + 0x12)
#define ASYS_WIN_POLL_EVENT (ASYS_BASE + 0x13)
#define ASYS_WIN_SET_RAW_INPUT (ASYS_BASE + 0x16)

#define WINSRV_EV_CLOSE 1
#define WINSRV_EV_FOCUS 2
#define WINSRV_EV_BLUR 3
#define WINSRV_EV_MOVE 4
#define WINSRV_EV_RESIZE 9
#define WINSRV_EV_PTR 10
#define WINSRV_EV_PTR_LEAVE 11

// AW_MOCK=1: sin winsrv (host de desarrollo). Las ventanas viven en memoria y
// SIGUSR1 las vuelca a /tmp/aw-mock-<id>.ppm; sirve para depurar clientes
// Wayland reales (GTK, Qt...) en el PC de desarrollo con WAYLAND_DEBUG=1.
static int g_mock;
#define MOCK_MAX_WIN 32
static struct { int used, w, h; uint32_t *px; char title[64]; } g_mw[MOCK_MAX_WIN];
static int mock_dump(int sig, void *data);

/* AURORA_TITLEBAR_HEIGHT de kernel/gfx/theme.h. Si no coincide, el contenido de
 * todas las ventanas sale con menos filas de las que dibuja el cliente. */
#define TITLEBAR_H 38
#define WIN_MIN 64
#define WIN_MAX 4096 /* WINDOW_MAX_DIM del kernel */

typedef struct {
  uint32_t type;
  int32_t x, y;
  uint32_t data;
} winsrv_event_t;

typedef struct {
  int32_t win_id;
  int32_t x, y, w, h;
  int32_t src_x, src_y, src_stride;
  uint32_t *pixels;
} winsrv_blit_args_t;

#define WIN_FLAGS_NODECORATION (1 << 2)
#define WIN_FLAGS_FIXED_SIZE (1 << 5)
#define WIN_FLAGS_RAW_INPUT (1 << 6)
#define WIN_FLAGS_POPUP (1 << 7)
#define WIN_FLAGS_ALPHA (1 << 10)    /* el contenido lleva alfa (kernel/gfx/window.h) */
#define WIN_FLAGS_NOSHADOW (1 << 11) /* ya trae su sombra */
#define WIN_FLAGS_NOANIM (1 << 12)   /* aparece sin animacion */
#define ASYS_WIN_CREATE_EX (ASYS_BASE + 0x17)
static int win_create_ex(int x, int y, int w, int h, const char *title,
                         uint32_t flags) {
  struct {
    uint32_t flags;
    char title[64];
  } req;
  memset(&req, 0, sizeof(req));
  req.flags = flags;
  snprintf(req.title, sizeof(req.title), "%s", title);
  if (g_mock) {
    if (!(flags & WIN_FLAGS_NODECORATION))
      h -= TITLEBAR_H; /* solo se guarda el contenido */
    for (int i = 0; i < MOCK_MAX_WIN; i++)
      if (!g_mw[i].used) {
        g_mw[i].used = 1;
        g_mw[i].w = w;
        g_mw[i].h = h;
        g_mw[i].px = calloc((size_t)w * h, 4);
        snprintf(g_mw[i].title, sizeof(g_mw[i].title), "%s", title);
        return i;
      }
    return -1;
  }
  return (int)syscall(ASYS_WIN_CREATE_EX, (long)x, (long)y, (long)w, (long)h,
                      &req);
}
#define ASYS_WIN_SET_TITLE (ASYS_BASE + 0x18)
#define ASYS_WIN_SET_STATE (ASYS_BASE + 0x19)
#define WINSRV_STATE_MINIMIZE 1
#define WINSRV_STATE_MAXIMIZE 2
#define WINSRV_STATE_RESTORE 3
#define WINSRV_STATE_EXPORT 4 /* otros procesos pueden colgar dialogos de ella */
#define WINSRV_STATE_PARENT (1 << 27)   /* | modal << 8 | id de la ventana padre */
#define WINSRV_PARENT_NONE 0xFF
#define WINSRV_STATE_MIN_SIZE (1 << 28) /* | ancho << 14 | alto del contenido */
#define ASYS_DOCK_PIN (ASYS_BASE + 0x1A)
#define ASYS_DOCK_POLL_LAUNCH (ASYS_BASE + 0x1B)
#define ASYS_THEME_GET (ASYS_BASE + 0x70)
#define ASYS_WIN_SET_APP_ID (ASYS_BASE + 0x1C)
#define ASYS_WIN_BEGIN_GRAB (ASYS_BASE + 0x1D)
#define ASYS_WIN_RESIZE (ASYS_BASE + 0x1E)
#define ASYS_WIN_SET_CURSOR (ASYS_BASE + 0x1F)
#define ASYS_WIN_SET_ICON (ASYS_BASE + 0x15)
#define ASYS_WIN_SET_MENU (ASYS_BASE + 0x77)
#define ASYS_CLIP_SET (ASYS_BASE + 0x78)
#define ASYS_CLIP_GET (ASYS_BASE + 0x79)
#define WINSRV_EV_MENU 13 /* x = orden de Edición (MENU_CMD_* del kernel) */
enum { MCMD_UNDO = 1, MCMD_CUT, MCMD_COPY, MCMD_PASTE, MCMD_SELALL, MCMD_SAVE };
#define WINSRV_EV_STATE 12 /* x = 1: la ventana quedo maximizada */
// Bordes para ASYS_WIN_BEGIN_GRAB (RESIZE_EDGE_* del compositor); 0 = mover.
// Tamano exterior pedido por el cliente (con la barra de titulo de Aurora).
static void mock_resize(int id, int w, int h, int live);
static int win_request_resize(int id, int w, int h) {
  if (g_mock) {
    mock_resize(id, w, h - TITLEBAR_H, 0);
    return 0;
  }
  return (int)syscall(ASYS_WIN_RESIZE, (long)id, (long)w, (long)h);
}
static int win_begin_grab(int id, int edges) {
  if (g_mock)
    return 0;
  return (int)syscall(ASYS_WIN_BEGIN_GRAB, (long)id, (long)edges);
}
static int win_set_app_id(int id, const char *app_id) {
  if (g_mock)
    return 0;
  return (int)syscall(ASYS_WIN_SET_APP_ID, (long)id, app_id);
}
// Formas de cursor de Aurora (cursor_shape_t de kernel/gfx/cursor.h).
enum {
  AUR_CURSOR_ARROW = 0,
  AUR_CURSOR_RESIZE_EW,
  AUR_CURSOR_RESIZE_NS,
  AUR_CURSOR_RESIZE_NWSE,
  AUR_CURSOR_RESIZE_NESW,
  AUR_CURSOR_POINTER,
  AUR_CURSOR_NOT_ALLOWED,
  AUR_CURSOR_TEXT,
  AUR_CURSOR_GRABBING,
  AUR_CURSOR_WAIT,
};
static int win_set_cursor(int id, int shape) {
  if (g_mock)
    return 0;
  return (int)syscall(ASYS_WIN_SET_CURSOR, (long)id, (long)shape);
}
static int win_set_title(int id, const char *title) {
  if (g_mock)
    return 0;
  return (int)syscall(ASYS_WIN_SET_TITLE, (long)id, title);
}
static int win_set_state(int id, int state) {
  if (g_mock) {
    if (state & WINSRV_STATE_MIN_SIZE)
      fprintf(stderr, "[mock] ventana %d minimo %dx%d\n", id, (state >> 14) & 0x3FFF, state & 0x3FFF);
    else if (state & WINSRV_STATE_PARENT)
      fprintf(stderr, "[mock] ventana %d padre %d modal %d\n", id, state & 0xFF, (state >> 8) & 1);
    return 0;
  }
  return (int)syscall(ASYS_WIN_SET_STATE, (long)id, (long)state);
}
static int win_destroy(int id) {
  if (g_mock) {
    if (id >= 0 && id < MOCK_MAX_WIN) {
      free(g_mw[id].px);
      memset(&g_mw[id], 0, sizeof(g_mw[id]));
    }
    return 0;
  }
  return (int)syscall(ASYS_WIN_DESTROY, (long)id);
}
// Mock: eventos y portapapeles nativo que inyecta AW_MOCK_CTL (ver mock_ctl).
#define MOCK_MAX_EV 64
static struct { int id; winsrv_event_t ev; } g_mev[MOCK_MAX_EV];
static int g_nmev;
static char *g_mclip;
static size_t g_mclip_len;
static uint32_t g_mclip_gen;

static void mock_push(int id, uint32_t type, int x, int y, uint32_t data) {
  for (int i = 0; i < g_nmev; i++) /* como winsrv: del tamaño solo vale el ultimo */
    if (g_mev[i].id == id && type == WINSRV_EV_RESIZE && g_mev[i].ev.type == type) {
      g_mev[i].ev = (winsrv_event_t){type, x, y, data};
      return;
    }
  if (g_nmev < MOCK_MAX_EV) {
    g_mev[g_nmev].id = id;
    g_mev[g_nmev++].ev = (winsrv_event_t){type, x, y, data};
  }
}
// Como window_resize() del kernel, pero lo que se descubre queda en rojo: las
// pruebas buscan ese color para saber si algo se quedo sin pintar.
static void mock_resize(int id, int w, int h, int live) {
  if (id < 0 || id >= MOCK_MAX_WIN || !g_mw[id].used || w < 16 || h < 16)
    return;
  uint32_t *n = malloc((size_t)w * h * 4);
  if (!n)
    return;
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++)
      n[(size_t)y * w + x] = x < g_mw[id].w && y < g_mw[id].h
                                 ? g_mw[id].px[(size_t)y * g_mw[id].w + x]
                                 : 0xFFFF0000u;
  free(g_mw[id].px);
  g_mw[id].px = n;
  g_mw[id].w = w;
  g_mw[id].h = h;
  mock_push(id, WINSRV_EV_RESIZE, w, h, (uint32_t)live);
}

static int win_poll(int id, winsrv_event_t *ev) {
  if (g_mock) {
    for (int i = 0; i < g_nmev; i++)
      if (g_mev[i].id == id) {
        *ev = g_mev[i].ev;
        memmove(&g_mev[i], &g_mev[i + 1], (size_t)(--g_nmev - i) * sizeof(g_mev[0]));
        return 1;
      }
    return 0;
  }
  return (int)syscall(ASYS_WIN_POLL_EVENT, (long)id, ev, 0L);
}
// Portapapeles nativo (kernel): bytes totales / generacion nueva, o < 0.
static long clip_get(char *buf, size_t cap, uint32_t *gen) {
  if (g_mock) {
    if (cap)
      memcpy(buf, g_mclip, cap < g_mclip_len ? cap : g_mclip_len);
    if (gen)
      *gen = g_mclip_gen;
    return (long)g_mclip_len;
  }
  return syscall(ASYS_CLIP_GET, buf, (long)cap, gen);
}
static long clip_set(const char *buf, size_t len) {
  if (g_mock) {
    char *n = malloc(len + 1);
    if (!n)
      return -1;
    memcpy(n, buf, len);
    free(g_mclip);
    g_mclip = n;
    g_mclip_len = len;
    return (long)++g_mclip_gen;
  }
  return syscall(ASYS_CLIP_SET, buf, (long)len);
}
// Copia el rectangulo (sx, sy, w, h) del buffer `pixels` (ancho `stride`) a
// (dx, dy) del contenido de la ventana.
static int win_blit(int id, int dx, int dy, int sx, int sy, int w, int h,
                    int stride, uint32_t *pixels) {
  winsrv_blit_args_t a = {.win_id = id,
                          .x = dx,
                          .y = dy,
                          .w = w,
                          .h = h,
                          .src_x = sx,
                          .src_y = sy,
                          .src_stride = stride,
                          .pixels = pixels};
  if (g_mock) {
    if (id < 0 || id >= MOCK_MAX_WIN || !g_mw[id].used)
      return -1;
    for (int j = 0; j < h; j++)
      for (int i = 0; i < w; i++)
        if (dx + i >= 0 && dx + i < g_mw[id].w && dy + j >= 0 && dy + j < g_mw[id].h)
          g_mw[id].px[(size_t)(dy + j) * g_mw[id].w + dx + i] =
              pixels[(size_t)(sy + j) * stride + sx + i];
    return 0;
  }
  return (int)syscall(ASYS_WIN_BLIT, &a);
}

// ---------------------------------------------------------------------------
// Estado global
// ---------------------------------------------------------------------------
// Tamano real de la pantalla (ASYS_SCREEN_SIZE); 1280x800 si no se puede leer.
// Las ventanas nuevas se encajan en el: una que se sale de la pantalla deja
// botones (sobre todo los de la barra inferior) fuera del alcance del raton.
static int g_out_w = 1280, g_out_h = 800;
#define OUT_W g_out_w
#define OUT_H g_out_h
#define BAR_TOP 40    /* barra de menus de Aurora */
#define DOCK_RESERVE 96 /* Dock: no se colocan ventanas debajo */
// Zona util para el contenido de una ventana con barra de titulo.
#define AREA_W (OUT_W)
#define AREA_H (OUT_H - BAR_TOP - DOCK_RESERVE - TITLEBAR_H)
static int g_mock_screen; /* mock con pantalla (AW_MOCK_SCREEN=1366x768): se encaja como en Aurora */
#define NO_SCREEN (g_mock && !g_mock_screen)

struct surface;
struct toplevel;

// Rectangulo [x0,x1)x[y0,y1); vacio si x1<=x0.
typedef struct { int x0, y0, x1, y1; } rc_t;
static inline int rc_empty(rc_t r) { return r.x1 <= r.x0 || r.y1 <= r.y0; }
static inline void rc_union(rc_t *a, rc_t b) {
  if (rc_empty(b))
    return;
  if (rc_empty(*a)) {
    *a = b;
    return;
  }
  if (b.x0 < a->x0) a->x0 = b.x0;
  if (b.y0 < a->y0) a->y0 = b.y0;
  if (b.x1 > a->x1) a->x1 = b.x1;
  if (b.y1 > a->y1) a->y1 = b.y1;
}
static inline rc_t rc_move(rc_t r, int dx, int dy) {
  return (rc_t){r.x0 + dx, r.y0 + dy, r.x1 + dx, r.y1 + dy};
}
static inline rc_t rc_clip(rc_t r, rc_t c) {
  if (r.x0 < c.x0) r.x0 = c.x0;
  if (r.y0 < c.y0) r.y0 = c.y0;
  if (r.x1 > c.x1) r.x1 = c.x1;
  if (r.y1 > c.y1) r.y1 = c.y1;
  return r;
}

// Nodo de la pila de subsuperficies de un padre (de abajo a arriba). El padre
// se representa a si mismo con el nodo `self` (res == NULL).
struct subsurf {
  struct wl_resource *res;
  struct surface *surface;
  struct surface *parent;
  struct wl_list link; /* en parent->stack */
  int x, y;            /* posicion aplicada, respecto al padre */
  int px, py, pos_pending;
  int sync;
  rc_t pdmg; /* dano diferido (modo sync), en coordenadas de la subsuperficie */
};

static void xwin_bind_pending(struct wl_client *created_by);

static struct wl_display *g_display;
static struct wl_event_loop *g_loop;
static const char *g_sockname = "wayland-0";
static struct wl_event_source *g_pump_timer;
static struct wl_list g_toplevels;  /* struct toplevel.link */
static struct wl_list g_pointers;   /* struct seat_res.link */
static struct wl_list g_keyboards;  /* struct seat_res.link */
static struct wl_list g_datadevs;   /* struct seat_res.link */
static struct toplevel *g_kbd_focus;
static struct xsurf *g_ptr_focus;
static struct surface *g_ptr_surf; /* superficie (raiz o subsuperficie) con el foco de puntero */
static struct wl_list g_wins; /* struct xsurf.wlink: ventanas mapeadas */
static int g_win_count;
static int g_debug; /* AW_DEBUG=1: traza de eventos */

static struct xkb_context *g_xkb_ctx;
static struct xkb_keymap *g_xkb_map;
static struct xkb_state *g_xkb_state;
static int g_keymap_fd = -1;
static size_t g_keymap_size;

static struct data_source *g_selection;
struct data_source;
static void native_clip_pull(struct data_source *s);
static void selection_send_to_focus(void);
static void selection_set(struct data_source *s);
static struct wl_list g_offers; /* struct data_offer.link */
static void menu_cmd_to_keys(int cmd);
enum { XSEL_CLIPBOARD, XSEL_PRIMARY, XSEL_NCHAN };
static void xsel_wayland_changed(int chan); /* puente del portapapeles X11 */
static void xsel_request(int chan, const char *mime, int fd);
static struct data_source *g_primary; /* seleccion primaria (boton central) */
static struct wl_list g_psdevs;       /* struct seat_res.link: primary_selection_device */
static void primary_send_to(struct wl_client *client);
static void surface_send_presented(struct surface *s);
static struct wl_list g_frame_q;           /* superficies con frame callbacks pendientes */
static struct wl_event_source *g_frame_timer;
#define FRAME_MS 16                        /* ~60 Hz */

static uint32_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

struct seat_res {
  struct wl_resource *res;
  struct wl_list link;
};

struct region;
struct surface {
  struct wl_resource *res;
  struct region *in_reg;  /* region de entrada (NULL = toda la superficie) */
  struct wl_list pfb;     /* wp_presentation_feedback pendientes (del siguiente commit) */
  struct wl_list flink;   /* en g_frame_q mientras espera su "vsync" */
  uint64_t fq_us;         /* cuando se encolo (diagnostico de latencia de frame callbacks) */
  int fq;                 /* 1 = en g_frame_q */
  uint64_t gpu_hash;      /* huella de la ultima lectura de un dmabuf de GPU (diagnostico) */
  struct wl_resource *sync_res;           /* wp_linux_drm_syncobj_surface_v1 (explicit sync) */
  struct sync_tl *sync_acq, *sync_rel;    /* puntos pendientes del siguiente commit */
  uint64_t sync_acq_pt, sync_rel_pt;
  // Subsuperficies
  struct wl_list stack;   /* struct subsurf.link; incluye `self` */
  struct subsurf self;
  struct subsurf *sub;    /* rol wl_subsurface (NULL si no lo tiene) */
  int stack_dirty;        /* place_above/below desde el ultimo commit */
  // Contenido: `scratch` guarda el ultimo buffer (alfa respetado solo en
  // subsuperficies; la raiz se fuerza opaca).
  int has_content;
  int store_alpha;        /* scratch puede tener alfa */
  int scale, pend_scale;  /* wl_surface.set_buffer_scale */
  // wp_viewport (pendiente / aplicado); src en px de superficie
  struct wl_resource *vp;
  int vp_src_set, vp_sx, vp_sy, vp_sw, vp_sh;
  int vp_dst_w, vp_dst_h; /* -1 = sin destino */
  int pvp_src_set, pvp_sx, pvp_sy, pvp_sw, pvp_sh;
  int pvp_dst_w, pvp_dst_h;
  int dw, dh;             /* tamano de la superficie (coords de superficie) */
  // Composicion (solo raices con subsuperficies/escalado)
  uint32_t *canvas;
  size_t canvas_px;
  int canvas_valid;       /* el canvas tiene el ultimo compuesto */
  int pres_w, pres_h;     /* tamano de lo ultimo presentado a la ventana */
  struct wl_resource *buffer;     /* buffer pendiente (attach) */
  int has_attach;                 /* hubo attach desde el ultimo commit */
  int dmg_x0, dmg_y0, dmg_x1, dmg_y1; /* bbox de daño pendiente; x1<=x0 = ninguno */
  struct wl_list frames;          /* frame callbacks pendientes (wl_resource) */
  struct xsurf *xs;
  struct wl_listener buffer_destroy;
  uint32_t *scratch;              /* copia ARGB opaca del buffer */
  size_t scratch_px;
  int buf_w, buf_h;               /* tamaño del ultimo buffer volcado */
  int kde_ssd;                    /* org_kde_kwin_server_decoration creado */
};

struct xsurf {
  struct wl_resource *res;
  struct surface *surface;
  struct toplevel *tl;
  int is_popup;
  int configured_sent;
  uint32_t last_serial;
  int acked;
  int has_geom, gx, gy, gw, gh; /* set_window_geometry */
  int vx, vy; /* origen de la geometria visible dentro del buffer (ultimo commit) */
  // Ventana de Aurora que lo muestra (toplevel o popup).
  int win_id; /* -1 = aun no mapeada */
  struct wl_list wlink; /* en g_wins mientras esta mapeada */
  int cw, ch; /* tamano del contenido de la ventana */
  // Cambio de tamano (ver xs_resized)
  int resizing;     /* el usuario esta arrastrando un borde */
  int waiting;      /* configure enviado y el cliente aun no ha pintado ese tamano */
  int pend;         /* hay un tamano mas nuevo esperando a que conteste */
  uint32_t conf_ms; /* cuando se envio el ultimo configure */
  int last_gw, last_gh;       /* tamano visible del ultimo commit */
  int fill_w, fill_h, fill_gw, fill_gh; /* con que tamanos se relleno el borde */
  int grow_n;       /* respuestas seguidas mas grandes de lo pedido */
  // El cliente no puede hacerse tan pequeno como la zona util (su minimo es mayor):
  // se ensena reducido para que se vea entero (ver xs_fit). 0 = a su tamano.
  float fit;
  int fit_gw, fit_gh, fit_cw, fit_ch; /* cliente y ventana con los que se calculo */
  int wx, wy; /* origen del contenido en pantalla */
  int last_buttons;
  // Popups
  struct xsurf *parent;
  struct wl_resource *popup_res;
  int px, py;   /* posicion relativa a la geometria del padre */
  int pw, ph;   /* tamano pedido por el positioner */
  int grabbed;
  int remap;       /* recolocar: la ventana se rehace en el siguiente volcado */
  int own_margins; /* el contenido trae margen transparente (sombra del cliente) */
  int x_or; /* ventana X11 override-redirect (menus, tooltips): posicion absoluta */
};

struct toplevel {
  struct wl_resource *res; /* NULL en ventanas X11 (Xwayland) */
  struct wl_client *client; /* cliente Wayland dueno de la superficie */
  int is_x;                 /* ventana X11 gestionada por el WM interno */
  uint32_t xwin;            /* id de la ventana X11 */
  struct xsurf *xs;
  struct wl_list link;
  char title[64];
  int activated;
  int maximized;   /* estado anunciado en configure */
  int fullscreen;  /* set_fullscreen: se trata como maximizada */
  int pending_max; /* set_maximized antes de existir la ventana de Aurora */
  int pending_min; /* idem para set_minimized */
  char app_id[64];
  char icon[64]; /* BMP del icono propio (p. ej. _NET_WM_ICON de una ventana X11) */
  int min_w, min_h, max_w, max_h; /* set_min_size / set_max_size (0 = sin limite) */
  // Politica de decoraciones: la unica barra de titulo debe ser la de Aurora.
  int ssd;          /* el cliente negocio xdg-decoration / KDE server-decoration */
  int inset_state;  /* 0 sin decidir, 1 recorte CSD activo, 2 sin recorte */
  int in_l, in_t, in_r, in_b; /* recorte aplicado en el ultimo commit */
  const struct csd_rule *rule;
  struct toplevel *parent;        /* dialogo: ventana de la que cuelga */
  int modal;                      /* bloquea a su grupo mientras este abierto */
  struct wl_resource *dialog_res; /* xdg_dialog_v1 */
};

struct data_source {
  int x_origin; /* seleccion de un cliente X11 (puente en el xwm): res == NULL */
  int native;   /* portapapeles de las apps nativas de Aurora: res == NULL */
  uint32_t x_text; /* x_origin: átomo con el que se le pide el texto (0 = no tiene) */
  int chan;     /* XSEL_CLIPBOARD o XSEL_PRIMARY */
  struct wl_resource *res;
  struct wl_array mimes; /* cadenas contiguas separadas por NUL */
};

// Oferta viva de un cliente. Su fuente puede morir antes: entonces src = NULL.
struct data_offer {
  struct data_source *src;
  struct wl_list link; /* g_offers */
};

// ---------------------------------------------------------------------------
// Politica de decoraciones (CSD)
//
// Aurora siempre dibuja la barra de titulo, semaforos y sombras. Para los
// clientes que negocian xdg-decoration (o el protocolo de KDE) basta con
// contestar "server-side". Los que NO lo negocian (weston-terminal, GTK/Qt
// antiguos, SDL+libdecor, Electron...) dibujan su propio marco; contra eso hay
// tres capas, de menos a mas agresiva:
//   1. configure con estados TILED_*: los toolkits quitan sombras y esquinas
//      redondeadas y no pintan bordes de redimension.
//   2. set_window_geometry: lo que queda fuera (sombra) no se vuelca.
//   3. recorte ("inset") de la barra/bordes propios segun reglas por app_id o
//      nombre de proceso (csd-rules.conf), solo si el cliente muestra margenes
//      de CSD (geometria menor que el buffer).
// ---------------------------------------------------------------------------
#define CSD_RULES_PATH "/usr/share/aurora/csd-rules.conf"
struct csd_rule {
  struct wl_list link;
  char pat[64];
  int l, t, r, b;
};
static struct wl_list g_csd_rules; /* struct csd_rule.link */

static void csd_rule_add(const char *pat, int l, int t, int r, int b) {
  struct csd_rule *cr = calloc(1, sizeof(*cr));
  if (!cr)
    return;
  snprintf(cr->pat, sizeof(cr->pat), "%s", pat);
  cr->l = l; cr->t = t; cr->r = r; cr->b = b;
  wl_list_insert(g_csd_rules.prev, &cr->link);
}

// Formato: "patron [left=N] [top=N] [right=N] [bottom=N] [border=N]" (glob sobre
// app_id o nombre de proceso; '#' comenta). "none" desactiva el recorte.
static void csd_rules_load(void) {
  // Valores por defecto: toolkit de Weston (marco de 6 px y barra de 27 px).
  csd_rule_add("org.freedesktop.weston.*", 6, 27, 6, 6);
  csd_rule_add("weston-*", 6, 27, 6, 6);
  FILE *f = fopen(CSD_RULES_PATH, "r");
  if (!f)
    return;
  char line[256];
  while (fgets(line, sizeof(line), f)) {
    char *h = strchr(line, '#');
    if (h)
      *h = 0;
    char pat[64];
    int off = 0;
    if (sscanf(line, "%63s%n", pat, &off) < 1)
      continue;
    int l = 0, t = 0, r = 0, b = 0;
    for (char *tok = strtok(line + off, " \t\r\n"); tok;
         tok = strtok(NULL, " \t\r\n")) {
      int v;
      if (sscanf(tok, "left=%d", &v) == 1) l = v;
      else if (sscanf(tok, "top=%d", &v) == 1) t = v;
      else if (sscanf(tok, "right=%d", &v) == 1) r = v;
      else if (sscanf(tok, "bottom=%d", &v) == 1) b = v;
      else if (sscanf(tok, "border=%d", &v) == 1) l = r = b = v;
    }
    // Una regla del fichero va delante de las predeterminadas.
    struct csd_rule *cr = calloc(1, sizeof(*cr));
    if (!cr)
      continue;
    snprintf(cr->pat, sizeof(cr->pat), "%s", pat);
    cr->l = l; cr->t = t; cr->r = r; cr->b = b;
    wl_list_insert(&g_csd_rules, &cr->link);
  }
  fclose(f);
}

static const struct csd_rule *csd_rule_find(struct toplevel *tl) {
  char comm[32] = "";
  pid_t pid = 0;
  wl_client_get_credentials(tl->client, &pid, NULL, NULL);
  if (pid > 0) {
    char path[48];
    snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
    FILE *f = fopen(path, "r");
    if (f) {
      if (fgets(comm, sizeof(comm), f))
        comm[strcspn(comm, "\n")] = 0;
      fclose(f);
    }
  }
  struct csd_rule *cr;
  wl_list_for_each(cr, &g_csd_rules, link) {
    if ((tl->app_id[0] && !fnmatch(cr->pat, tl->app_id, 0)) ||
        (comm[0] && !fnmatch(cr->pat, comm, 0)))
      return cr;
  }
  return NULL;
}

static struct wl_client *xs_client(const struct xsurf *xs) {
  return xs->surface && xs->surface->res ? wl_resource_get_client(xs->surface->res)
                                         : NULL;
}
static void xwm_toplevel_configure(struct toplevel *tl, int w, int h);
static void xwm_close(struct toplevel *tl);
static void xwm_sync_pos(struct xsurf *xs);
static void xwm_raise(struct toplevel *tl);
static void xwm_reach(struct xsurf *xs, int rx, int ry);

static int tl_is_ssd(const struct toplevel *tl) {
  return tl->ssd || tl->is_x || (tl->xs && tl->xs->surface && tl->xs->surface->kde_ssd);
}

// Tamano que le toca al cliente cuando su ventana mide w x h.
static void xs_client_for(const struct xsurf *xs, int *w, int *h) {
  if (xs->fit <= 0)
    return;
  if (*w == xs->fit_cw && *h == xs->fit_ch) {
    *w = xs->fit_gw;
    *h = xs->fit_gh;
  } else {
    *w = (int)(*w / xs->fit + 0.5f);
    *h = (int)(*h / xs->fit + 0.5f);
  }
}

static void toplevel_send_configure(struct toplevel *tl, int w, int h) {
  if (w > 0 && h > 0 && tl->xs)
    xs_client_for(tl->xs, &w, &h);
  if (tl->is_x) { /* X11: se traduce a ConfigureWindow / SetInputFocus */
    xwm_toplevel_configure(tl, w, h);
    return;
  }
  // El cliente cuenta su propia decoracion dentro de la geometria: si se
  // recorta, hay que pedirle esa parte de mas.
  if (w > 0 && h > 0 && tl->inset_state == 1) {
    w += tl->in_l + tl->in_r;
    h += tl->in_t + tl->in_b;
  }
  struct wl_array states;
  wl_array_init(&states);
  // Firefox pide la decoracion por el protocolo de KDE (GTK3), pero sigue
  // redondeando el mismo las esquinas de arriba (browser.css) salvo que la
  // ventana este "tiled": con GPU salian negras o blancas bajo la barra de
  // Aurora. Solo con la ventana ya creada: GTK ignora los cambios de tamano que
  // pide la propia app mientras esta tiled, y Firefox fija el suyo al abrir.
  int ff = !tl->ssd && tl->xs->win_id >= 0 && !tl->xs->is_popup &&
           strcasestr(tl->app_id, "firefox") != NULL;
  if ((!tl_is_ssd(tl) || ff) && wl_resource_get_version(tl->res) >= 2) {
    static const uint32_t edges[4] = {
        XDG_TOPLEVEL_STATE_TILED_LEFT, XDG_TOPLEVEL_STATE_TILED_RIGHT,
        XDG_TOPLEVEL_STATE_TILED_TOP, XDG_TOPLEVEL_STATE_TILED_BOTTOM};
    for (int i = 0; i < 4; i++) {
      uint32_t *e = wl_array_add(&states, sizeof(uint32_t));
      if (e)
        *e = edges[i];
    }
  }
  if (tl->activated) {
    uint32_t *s = wl_array_add(&states, sizeof(uint32_t));
    *s = XDG_TOPLEVEL_STATE_ACTIVATED;
  }
  if (tl->maximized) {
    uint32_t *s = wl_array_add(&states, sizeof(uint32_t));
    *s = XDG_TOPLEVEL_STATE_MAXIMIZED;
  }
  if (tl->fullscreen) {
    uint32_t *s = wl_array_add(&states, sizeof(uint32_t));
    *s = XDG_TOPLEVEL_STATE_FULLSCREEN;
  }
  // Limite para las ventanas que aun no han elegido tamano (GTK4, Qt6...).
  if (!NO_SCREEN && wl_resource_get_version(tl->res) >= XDG_TOPLEVEL_CONFIGURE_BOUNDS_SINCE_VERSION)
    xdg_toplevel_send_configure_bounds(tl->res, AREA_W, AREA_H);
  xdg_toplevel_send_configure(tl->res, w, h, &states);
  wl_array_release(&states);
  uint32_t serial = wl_display_next_serial(g_display);
  tl->xs->last_serial = serial;
  tl->xs->acked = 0;
  xdg_surface_send_configure(tl->xs->res, serial);
  tl->xs->configured_sent = 1;
}

// ---------------------------------------------------------------------------
// Portapapeles (wl_data_device_manager)
// ---------------------------------------------------------------------------
static void native_clip_write(int fd);
static void offers_forget(struct data_source *s) {
  struct data_offer *o;
  wl_list_for_each(o, &g_offers, link)
    if (o->src == s)
      o->src = NULL;
}
static void offer_resource_destroy(struct wl_resource *r) {
  struct data_offer *o = wl_resource_get_user_data(r);
  if (!o)
    return;
  wl_list_remove(&o->link);
  free(o);
}
static struct data_offer *offer_new(struct data_source *s) {
  struct data_offer *o = calloc(1, sizeof(*o));
  if (o) {
    o->src = s;
    wl_list_insert(&g_offers, &o->link);
  }
  return o;
}
// Un cliente quiere el dato `mime` de la oferta: va por `fd` (se cierra siempre).
static void offer_receive(struct wl_client *c, struct wl_resource *r,
                          const char *mime, int32_t fd) {
  (void)c;
  struct data_offer *o = wl_resource_get_user_data(r);
  struct data_source *src = o ? o->src : NULL;
  if (!src) {
    close(fd); /* la fuente ya no existe: fin de fichero */
  } else if (src->native) {
    native_clip_write(fd);
  } else if (src->x_origin) {
    xsel_request(src->chan, mime, fd); /* lo pide al cliente X11 */
  } else {
    if (src->chan == XSEL_PRIMARY)
      zwp_primary_selection_source_v1_send_send(src->res, mime, fd);
    else
      wl_data_source_send_send(src->res, mime, fd);
    close(fd);
  }
}
static void noop_destroy(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  wl_resource_destroy(r);
}
static void offer_accept(struct wl_client *c, struct wl_resource *r,
                         uint32_t serial, const char *mime) {
  (void)c; (void)r; (void)serial; (void)mime;
}
static void offer_finish(struct wl_client *c, struct wl_resource *r) {
  (void)c; (void)r;
}
static void offer_set_actions(struct wl_client *c, struct wl_resource *r,
                              uint32_t a, uint32_t p) {
  (void)c; (void)r; (void)a; (void)p;
}
static const struct wl_data_offer_interface offer_impl = {
    .accept = offer_accept,
    .receive = offer_receive,
    .destroy = noop_destroy,
    .finish = offer_finish,
    .set_actions = offer_set_actions,
};

// ---------------------------------------------------------------------------
// Puente con el portapapeles de las apps nativas (ASYS_CLIP_*): lo que copia un
// cliente Wayland o X11 se lee por un pipe y se guarda en el kernel; lo que
// copia una app nativa se ofrece a los clientes como fuente "native".
// ---------------------------------------------------------------------------
#define NCLIP_MAX (4 * 1024 * 1024) /* CLIP_MAX del kernel */
static uint32_t g_nclip_gen; /* última generación vista o escrita por nosotros */
static uint32_t g_sel_serial;   /* sube cada vez que alguien copia */
static uint32_t g_nclip_serial; /* copia (g_sel_serial) que ya está entera en el kernel */
static struct data_source g_native_src = {.native = 1};
struct nclip_io {
  int fd;
  char *buf;
  size_t len, off;
  uint32_t serial; /* g_sel_serial de la copia que se está leyendo */
  struct wl_event_source *src;
};
static void native_clip_poll(void);
static struct data_source *native_source(void);

static void nclip_io_end(struct nclip_io *io) {
  if (io->src)
    wl_event_source_remove(io->src);
  close(io->fd);
  free(io->buf);
  free(io);
}

static int nclip_read_cb(int fd, uint32_t mask, void *data) {
  struct nclip_io *io = data;
  for (;;) {
    if (io->len == NCLIP_MAX)
      break;
    ssize_t n = read(fd, io->buf + io->len, NCLIP_MAX - io->len);
    if (n > 0) {
      io->len += (size_t)n;
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EINTR) && !(mask & WL_EVENT_HANGUP))
      return 0;
    break;
  }
  native_clip_poll(); /* ¿copió antes una app nativa? Entonces manda la suya */
  if (io->len > 0 && io->serial == g_sel_serial) {
    int whole = io->len < NCLIP_MAX;
    if (!whole) /* cortado: que no quede medio carácter UTF-8 */
      while (io->len > 0 && ((unsigned char)io->buf[--io->len] & 0xC0) == 0x80)
        ;
    long g = clip_set(io->buf, io->len);
    if (g > 0) {
      g_nclip_gen = (uint32_t)g;
      if (whole)
        g_nclip_serial = io->serial;
      if (whole && !g_selection) { /* la app se cerró mientras se leía */
        g_selection = native_source();
        selection_send_to_focus();
        xsel_wayland_changed(XSEL_CLIPBOARD);
      }
    }
  }
  nclip_io_end(io);
  return 0;
}

static const char *text_mime(struct data_source *s) {
  static const char *pref[] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain",
                               "STRING", "TEXT"};
  for (size_t i = 0; i < sizeof(pref) / sizeof(pref[0]); i++) {
    const char *p = s->mimes.data;
    size_t left = s->mimes.size;
    while (left > 0) {
      size_t n = strnlen(p, left);
      if (!strcmp(p, pref[i]))
        return pref[i];
      p += n + 1;
      left -= (n + 1 > left) ? left : n + 1;
    }
  }
  return NULL;
}

// Copia al portapapeles nativo el texto de la fuente `s` (Wayland o X11).
static void native_clip_pull(struct data_source *s) {
  if (!s || s->native)
    return;
  const char *mime = text_mime(s);
  int pfd[2];
  if (!mime || pipe2(pfd, O_CLOEXEC) < 0)
    return;
  struct nclip_io *io = calloc(1, sizeof(*io));
  char *buf = io ? malloc(NCLIP_MAX) : NULL;
  if (!buf) {
    free(io);
    close(pfd[0]);
    close(pfd[1]);
    return;
  }
  io->fd = pfd[0];
  io->buf = buf;
  io->serial = g_sel_serial;
  fcntl(pfd[0], F_SETFL, fcntl(pfd[0], F_GETFL) | O_NONBLOCK);
  if (s->x_origin) {
    xsel_request(XSEL_CLIPBOARD, mime, pfd[1]); /* cierra pfd[1] */
  } else {
    wl_data_source_send_send(s->res, mime, pfd[1]);
    wl_client_flush(wl_resource_get_client(s->res));
    close(pfd[1]);
  }
  io->src = wl_event_loop_add_fd(g_loop, io->fd, WL_EVENT_READABLE, nclip_read_cb, io);
  if (!io->src)
    nclip_io_end(io);
}

static int nclip_write_cb(int fd, uint32_t mask, void *data) {
  struct nclip_io *io = data;
  while (io->off < io->len && !(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))) {
    ssize_t n = write(fd, io->buf + io->off, io->len - io->off);
    if (n > 0) {
      io->off += (size_t)n;
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EINTR))
      return 0;
    break;
  }
  nclip_io_end(io);
  return 0;
}

// Vuelca el portapapeles nativo a `fd` sin bloquear el bucle (lo cierra).
static void native_clip_write(int fd) {
  long total = clip_get(NULL, 0, NULL);
  struct nclip_io *io = total > 0 ? calloc(1, sizeof(*io)) : NULL;
  if (io)
    io->buf = malloc((size_t)total);
  if (!io || !io->buf) {
    if (io)
      free(io);
    close(fd);
    return;
  }
  long got = clip_get(io->buf, (size_t)total, NULL);
  io->len = got < total ? (size_t)(got > 0 ? got : 0) : (size_t)total;
  io->fd = fd;
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
  io->src = wl_event_loop_add_fd(g_loop, fd, WL_EVENT_WRITABLE, nclip_write_cb, io);
  if (!io->src)
    nclip_io_end(io);
}

static struct data_source *native_source(void) {
  if (!g_native_src.mimes.size) {
    wl_array_init(&g_native_src.mimes);
    static const char *ms[] = {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING"};
    for (size_t i = 0; i < 3; i++) {
      size_t n = strlen(ms[i]) + 1;
      char *p = wl_array_add(&g_native_src.mimes, n);
      if (p)
        memcpy(p, ms[i], n);
    }
  }
  return &g_native_src;
}

// ¿Copió algo una app nativa? Entonces pasa a ser la selección de Wayland/X11.
static void native_clip_poll(void) {
  uint32_t gen = 0;
  long total = clip_get(NULL, 0, &gen);
  if (total < 0 || gen == g_nclip_gen)
    return;
  g_nclip_gen = gen;
  selection_set(total > 0 ? native_source() : NULL);
}

// Alguien copió: `s` pasa a ser el portapapeles. A la fuente anterior hay que
// decirle que ya no lo es (cancelled); si no, GTK, Firefox, Qt... creen que
// siguen siendo los dueños y al pegar usan su última copia, no la nueva.
static void selection_set(struct data_source *s) {
  struct data_source *old = g_selection;
  g_sel_serial++;
  g_selection = s;
  if (old && old != s && old->res)
    wl_data_source_send_cancelled(old->res);
  selection_send_to_focus();
  xsel_wayland_changed(XSEL_CLIPBOARD);
}

// La app que copió se ha cerrado: queda el texto que se guardó en el kernel.
static void selection_lost(void) {
  g_selection = g_nclip_serial == g_sel_serial ? native_source() : NULL;
  selection_send_to_focus();
  xsel_wayland_changed(XSEL_CLIPBOARD);
}

// Envia la seleccion actual a los data_device del cliente `client`.
static void selection_send_to(struct wl_client *client) {
  struct seat_res *d;
  if (g_debug)
    fprintf(stderr, "[aurora-wayland] seleccion -> cliente %p (%s)\n", (void *)client,
            g_selection ? "con fuente" : "vacia");
  wl_list_for_each(d, &g_datadevs, link) {
    if (wl_resource_get_client(d->res) != client)
      continue;
    if (!g_selection) {
      wl_data_device_send_selection(d->res, NULL);
      continue;
    }
    struct wl_resource *offer = wl_resource_create(
        client, &wl_data_offer_interface, wl_resource_get_version(d->res), 0);
    if (!offer)
      continue;
    wl_resource_set_implementation(offer, &offer_impl, offer_new(g_selection),
                                   offer_resource_destroy);
    wl_data_device_send_data_offer(d->res, offer);
    const char *p = g_selection->mimes.data;
    size_t left = g_selection->mimes.size;
    while (left > 0) {
      size_t n = strnlen(p, left);
      wl_data_offer_send_offer(offer, p);
      p += n + 1;
      left -= (n + 1 > left) ? left : n + 1;
    }
    wl_data_device_send_selection(d->res, offer);
  }
}
static void selection_send_to_focus(void) {
  if (g_kbd_focus)
    selection_send_to(g_kbd_focus->client);
}

static void ds_offer(struct wl_client *c, struct wl_resource *r,
                     const char *mime) {
  (void)c;
  struct data_source *s = wl_resource_get_user_data(r);
  size_t n = strlen(mime) + 1;
  char *p = wl_array_add(&s->mimes, n);
  if (p)
    memcpy(p, mime, n);
}
static void ds_set_actions(struct wl_client *c, struct wl_resource *r,
                           uint32_t a) {
  (void)c; (void)r; (void)a;
}
static const struct wl_data_source_interface ds_impl = {
    .offer = ds_offer,
    .destroy = noop_destroy,
    .set_actions = ds_set_actions,
};
static void ds_resource_destroy(struct wl_resource *r) {
  struct data_source *s = wl_resource_get_user_data(r);
  offers_forget(s);
  if (g_selection == s)
    selection_lost();
  wl_array_release(&s->mimes);
  free(s);
}
static void dm_create_source(struct wl_client *c, struct wl_resource *r,
                             uint32_t id) {
  struct data_source *s = calloc(1, sizeof(*s));
  if (!s) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_array_init(&s->mimes);
  s->res = wl_resource_create(c, &wl_data_source_interface,
                              wl_resource_get_version(r), id);
  if (!s->res) {
    free(s);
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(s->res, &ds_impl, s, ds_resource_destroy);
}
static void dd_start_drag(struct wl_client *c, struct wl_resource *r,
                          struct wl_resource *src, struct wl_resource *origin,
                          struct wl_resource *icon, uint32_t serial) {
  (void)c; (void)r; (void)src; (void)origin; (void)icon; (void)serial;
}
static void dd_set_selection(struct wl_client *c, struct wl_resource *r,
                             struct wl_resource *src, uint32_t serial) {
  (void)r; (void)serial;
  struct data_source *s = src ? wl_resource_get_user_data(src) : NULL;
  native_clip_poll(); /* lo copiado antes por una app nativa, primero */
  if (g_debug)
    fprintf(stderr, "[aurora-wayland] set_selection de cliente %p (fuente %p, foco kbd %p)\n",
            (void *)c, (void *)s, g_kbd_focus ? (void *)g_kbd_focus->client : NULL);
  selection_set(s);
  if (s) {
    native_clip_pull(s);
  } else { /* vaciar a propósito (wl-copy --clear, gestor de contraseñas) */
    long g = clip_set("", 0);
    if (g > 0)
      g_nclip_gen = (uint32_t)g;
  }
}
static const struct wl_data_device_interface dd_impl = {
    .start_drag = dd_start_drag,
    .set_selection = dd_set_selection,
    .release = noop_destroy,
};
static void seat_res_destroy(struct wl_resource *r) {
  struct seat_res *s = wl_resource_get_user_data(r);
  wl_list_remove(&s->link);
  free(s);
}
static struct seat_res *seat_res_add(struct wl_list *list,
                                     struct wl_resource *r) {
  struct seat_res *s = calloc(1, sizeof(*s));
  if (!s)
    return NULL;
  s->res = r;
  wl_list_insert(list, &s->link);
  return s;
}
static void dm_get_device(struct wl_client *c, struct wl_resource *r,
                          uint32_t id, struct wl_resource *seat) {
  (void)seat;
  struct wl_resource *dd = wl_resource_create(
      c, &wl_data_device_interface, wl_resource_get_version(r), id);
  if (!dd) {
    wl_client_post_no_memory(c);
    return;
  }
  struct seat_res *s = seat_res_add(&g_datadevs, dd);
  wl_resource_set_implementation(dd, &dd_impl, s, seat_res_destroy);
  if (g_kbd_focus && g_kbd_focus->client == c)
    selection_send_to(c);
}
static const struct wl_data_device_manager_interface dm_impl = {
    .create_data_source = dm_create_source,
    .get_data_device = dm_get_device,
};
static void dm_bind(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
  (void)d;
  struct wl_resource *r =
      wl_resource_create(c, &wl_data_device_manager_interface, v, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &dm_impl, NULL, NULL);
}

// ---------------------------------------------------------------------------
// wl_region: lista de operaciones add/subtract evaluadas en orden. Solo se usa
// la region de entrada (hit-test del puntero); la opaca se ignora.
// ---------------------------------------------------------------------------
#define REGION_MAX_OPS 64
struct region {
  int n;
  struct { int x, y, w, h, add; } op[REGION_MAX_OPS];
};
static void region_op(struct wl_resource *r, int add, int x, int y, int w, int h) {
  struct region *rg = wl_resource_get_user_data(r);
  if (rg->n >= REGION_MAX_OPS)
    return;
  rg->op[rg->n].x = x; rg->op[rg->n].y = y;
  rg->op[rg->n].w = w; rg->op[rg->n].h = h;
  rg->op[rg->n].add = add;
  rg->n++;
}
static void region_add(struct wl_client *c, struct wl_resource *r, int32_t x,
                       int32_t y, int32_t w, int32_t h) {
  (void)c;
  region_op(r, 1, x, y, w, h);
}
static void region_sub(struct wl_client *c, struct wl_resource *r, int32_t x,
                       int32_t y, int32_t w, int32_t h) {
  (void)c;
  region_op(r, 0, x, y, w, h);
}
static int region_contains(const struct region *rg, int x, int y) {
  if (!rg)
    return 1;
  int in = 0;
  for (int i = 0; i < rg->n; i++)
    if (x >= rg->op[i].x && y >= rg->op[i].y && x < rg->op[i].x + rg->op[i].w &&
        y < rg->op[i].y + rg->op[i].h)
      in = rg->op[i].add;
  return in;
}
static const struct wl_region_interface region_impl = {
    .destroy = noop_destroy,
    .add = region_add,
    .subtract = region_sub,
};
static void region_resource_destroy(struct wl_resource *r) {
  free(wl_resource_get_user_data(r));
}

// ---------------------------------------------------------------------------
// wl_surface
// ---------------------------------------------------------------------------
static void surface_clear_buffer(struct surface *s) {
  if (s->buffer) {
    wl_list_remove(&s->buffer_destroy.link);
    wl_list_init(&s->buffer_destroy.link);
    s->buffer = NULL;
  }
}
static void surface_buffer_gone(struct wl_listener *l, void *data) {
  (void)data;
  struct surface *s = wl_container_of(l, s, buffer_destroy);
  wl_list_remove(&s->buffer_destroy.link);
  wl_list_init(&s->buffer_destroy.link);
  s->buffer = NULL;
}
static void surface_destroy_req(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  wl_resource_destroy(r);
}
static void surface_attach(struct wl_client *c, struct wl_resource *r,
                           struct wl_resource *buf, int32_t x, int32_t y) {
  (void)c; (void)x; (void)y;
  struct surface *s = wl_resource_get_user_data(r);
  surface_clear_buffer(s);
  s->buffer = buf;
  s->has_attach = 1;
  if (buf) {
    s->buffer_destroy.notify = surface_buffer_gone;
    wl_resource_add_destroy_listener(buf, &s->buffer_destroy);
  }
}
static void surface_add_damage(struct surface *s, int x, int y, int w, int h) {
  if (w <= 0 || h <= 0)
    return;
  if (s->dmg_x1 <= s->dmg_x0) {
    s->dmg_x0 = x; s->dmg_y0 = y; s->dmg_x1 = x + w; s->dmg_y1 = y + h;
    return;
  }
  if (x < s->dmg_x0) s->dmg_x0 = x;
  if (y < s->dmg_y0) s->dmg_y0 = y;
  if (x + w > s->dmg_x1) s->dmg_x1 = x + w;
  if (y + h > s->dmg_y1) s->dmg_y1 = y + h;
}
static void surface_damage(struct wl_client *c, struct wl_resource *r,
                           int32_t x, int32_t y, int32_t w, int32_t h) {
  (void)c;
  surface_add_damage(wl_resource_get_user_data(r), x, y, w, h);
}
static void surface_damage_buffer(struct wl_client *c, struct wl_resource *r,
                                  int32_t x, int32_t y, int32_t w, int32_t h) {
  (void)c;
  surface_add_damage(wl_resource_get_user_data(r), x, y, w, h);
}
static void callback_destroy(struct wl_resource *r) {
  wl_list_remove(wl_resource_get_link(r));
}
static void surface_frame(struct wl_client *c, struct wl_resource *r,
                          uint32_t id) {
  struct surface *s = wl_resource_get_user_data(r);
  struct wl_resource *cb = wl_resource_create(c, &wl_callback_interface, 1, id);
  if (!cb) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(cb, NULL, NULL, callback_destroy);
  wl_list_insert(s->frames.prev, wl_resource_get_link(cb));
}
static void surface_noop_region(struct wl_client *c, struct wl_resource *r,
                                struct wl_resource *region) {
  (void)c; (void)r; (void)region;
}
static void surface_set_input_region(struct wl_client *c, struct wl_resource *r,
                                     struct wl_resource *region) {
  (void)c;
  struct surface *s = wl_resource_get_user_data(r);
  free(s->in_reg);
  s->in_reg = NULL;
  if (region) {
    struct region *src = wl_resource_get_user_data(region);
    s->in_reg = malloc(sizeof(*src));
    if (s->in_reg)
      memcpy(s->in_reg, src, sizeof(*src));
  }
}
static void surface_set_transform(struct wl_client *c, struct wl_resource *r,
                                  int32_t t) {
  (void)c; (void)r; (void)t;
}
static void surface_set_scale(struct wl_client *c, struct wl_resource *r,
                              int32_t sc) {
  (void)c;
  struct surface *s = wl_resource_get_user_data(r);
  s->pend_scale = sc > 0 ? sc : 1;
}
static void surface_offset(struct wl_client *c, struct wl_resource *r,
                           int32_t x, int32_t y) {
  (void)c; (void)r; (void)x; (void)y;
}

static int has_launcher(const char *app_id);
static void foreign_mapped(struct xsurf *xs);
static void xwm_export(struct xsurf *xs);

static void xs_unmap(struct xsurf *xs) {
  if (xs->win_id < 0)
    return;
  if (g_ptr_focus == xs) {
    g_ptr_focus = NULL;
    g_ptr_surf = NULL;
  }
  win_destroy(xs->win_id);
  xs->win_id = -1;
  wl_list_remove(&xs->wlink);
}

// Los popups de Wayland (menus y paneles de Firefox, GTK, Qt) conservan su alfa:
// las esquinas redondeadas y el margen de la sombra son transparentes. Los menus
// X11 (override-redirect) siguen siendo opacos.
static int popup_has_alpha(const struct xsurf *xs) {
  return xs && xs->is_popup && !xs->x_or;
}

// ---------------------------------------------------------------------------
// Cambio de tamano
//
// La ventana de Aurora sigue al raton en cada fotograma; el cliente tarda lo que
// tarde en pintar cada tamano. Mientras se arrastra no se le manda otro tamano
// hasta que conteste al anterior (o pasen CONF_WAIT_MS): si se acumulan, va
// pintando los atrasados. Lo que aun no cubre se rellena repitiendo su borde.
// ---------------------------------------------------------------------------
#define CONF_WAIT_MS 150
static void root_update(struct surface *root, rc_t d);
static int xwm_resize_busy(const struct toplevel *tl);

static void xs_configure_now(struct xsurf *xs) {
  xs->pend = 0;
  // Si ya tiene ese tamano (lo ha pedido el) no va a pintar nada nuevo: esperar
  // haria pasar por respuesta su siguiente cambio de tamano propio.
  int w = xs->cw, h = xs->ch;
  xs_client_for(xs, &w, &h);
  xs->waiting = xs->last_gw != w || xs->last_gh != h;
  xs->conf_ms = now_ms();
  toplevel_send_configure(xs->tl, xs->cw, xs->ch);
}

static int xs_can_configure(const struct xsurf *xs) {
  if (!xs->waiting)
    return 1;
  if (xs->tl->is_x && xwm_resize_busy(xs->tl))
    return 0;
  return now_ms() - xs->conf_ms >= CONF_WAIT_MS;
}

// La ventana de Aurora tiene un tamano nuevo (live: con el borde agarrado).
static void xs_resized(struct xsurf *xs, int w, int h, int live) {
  int grew = w > xs->cw || h > xs->ch, changed = w != xs->cw || h != xs->ch;
  xs->cw = w;
  xs->ch = h;
  xs->resizing = live;
  if (live)
    xs->grow_n = 0;
  if (!changed && !xs->pend)
    return;
  if (live && !xs_can_configure(xs))
    xs->pend = 1;
  else
    xs_configure_now(xs);
  // Si el cliente ya habia pintado ese tamano (lo pidio el), esa parte se
  // recorto al volcarla y nadie la va a repintar.
  struct surface *s = xs->surface;
  if (grew && s && s->has_content)
    root_update(s, (rc_t){0, 0, s->dw, s->dh});
}

// El cliente acaba de pintar gw x gh: ¿es la respuesta al ultimo configure, o ha
// cambiado de tamano por su cuenta (un dialogo que se despliega)?
static void xs_client_size(struct xsurf *xs, int gw, int gh) {
  struct toplevel *tl = xs->tl;
  int reply = xs->waiting, ew = xs->cw, eh = xs->ch;
  xs_client_for(xs, &ew, &eh);
  if (tl->is_x ? (gw == ew && gh == eh) : xs->acked)
    xs->waiting = 0;
  if (xs->fit > 0) {
    // Ya ha contestado y sigue sin caber: la ventana toma su proporcion.
    if (!xs->waiting && !xs->pend && !xs->resizing && !tl->maximized && !tl->fullscreen &&
        (xs->fit_cw != xs->cw || xs->fit_ch != xs->ch))
      win_request_resize(xs->win_id, xs->fit_cw, xs->fit_ch + TITLEBAR_H);
    if (xs->pend && !xs->waiting)
      xs_configure_now(xs);
    xs->last_gw = gw;
    xs->last_gh = gh;
    return;
  }
  if (xs->pend && !xs->waiting) {
    xs_configure_now(xs);
  } else if (!tl->is_x && !xs->waiting && !xs->pend && !xs->resizing &&
             !tl->maximized && !tl->fullscreen && (gw != xs->cw || gh != xs->ch)) {
    // X11 ya lo pide con ConfigureRequest. Si contesta con algo menor no se
    // encoge la ventana (los terminales redondean a celdas enteras); si es
    // mayor es que ese es su minimo.
    int grow = gw > xs->cw || gh > xs->ch;
    int own = !reply && (gw != xs->last_gw || gh != xs->last_gh);
    if (own)
      xs->grow_n = 0;
    if (own || (reply && grow && xs->grow_n++ < 3)) {
      int mw = AREA_W, mh = AREA_H;
      int nw = gw < mw ? gw : mw, nh = gh < mh ? gh : mh;
      if (nw < WIN_MIN) nw = WIN_MIN;
      if (nh < WIN_MIN - TITLEBAR_H) nh = WIN_MIN - TITLEBAR_H;
      if (nw != xs->cw || nh != xs->ch)
        win_request_resize(xs->win_id, nw, nh + TITLEBAR_H);
    }
  }
  xs->last_gw = gw;
  xs->last_gh = gh;
}

// Rellena lo que la ventana tiene de mas respecto al cliente (gw x gh, que
// empieza en `px`) repitiendo su ultima columna y su ultima fila.
static void xs_fill_rest(struct xsurf *xs, const uint32_t *px, int stride, int gw, int gh) {
  int ew = xs->cw - gw, eh = xs->ch - gh;
  xs->fill_w = xs->cw; xs->fill_h = xs->ch;
  xs->fill_gw = gw; xs->fill_gh = gh;
  if (ew > 0) {
    uint32_t *t = malloc((size_t)ew * xs->ch * 4);
    if (t) {
      for (int y = 0; y < xs->ch; y++) {
        uint32_t c = px[(size_t)(y < gh ? y : gh - 1) * stride + gw - 1];
        for (int x = 0; x < ew; x++)
          t[(size_t)y * ew + x] = c;
      }
      win_blit(xs->win_id, gw, 0, 0, 0, ew, xs->ch, ew, t);
      free(t);
    }
  }
  if (eh > 0) {
    int w = gw < xs->cw ? gw : xs->cw;
    uint32_t *t = malloc((size_t)w * eh * 4);
    if (t) {
      for (int y = 0; y < eh; y++)
        memcpy(t + (size_t)y * w, px + (size_t)(gh - 1) * stride, (size_t)w * 4);
      win_blit(xs->win_id, 0, gh, 0, 0, w, eh, w, t);
      free(t);
    }
  }
}

// ---------------------------------------------------------------------------
// Ventanas que no caben en la pantalla
//
// Primero se le pide al cliente que se encoja (configure). Si su minimo es mayor
// que la zona util (dialogos altos en un portatil de 1366x768, ventanas de tamano
// fijo), antes se cortaba por abajo, justo donde estan los botones. Ahora se
// ensena entero, reducido lo justo, y el raton se traduce a sus coordenadas.
// ---------------------------------------------------------------------------
static float fit_scale(int gw, int gh, int w, int h) {
  float sx = (float)w / gw, sy = (float)h / gh, f = sx < sy ? sx : sy;
  return f < 1 ? f : 1;
}

// Decide si el contenido gw x gh hay que reducirlo y calcula la escala.
static void xs_fit(struct xsurf *xs, int gw, int gh) {
  struct toplevel *tl = xs->tl;
  int full = tl && (tl->maximized || tl->fullscreen);
  int lw = full ? xs->cw : AREA_W, lh = full ? xs->ch : AREA_H;
  if (!tl || NO_SCREEN || (gw <= lw && gh <= lh)) {
    xs->fit = 0;
    return;
  }
  // La ventana toma la proporcion del cliente, sin pasar de lo que mide ahora mas
  // de lo que pida la zona util.
  float area = fit_scale(gw, gh, lw, lh);
  float f = full || xs->resizing ? fit_scale(gw, gh, xs->cw, xs->ch) : area;
  if (xs->fit > 0 && !full && !xs->resizing && gw == xs->fit_gw && gh == xs->fit_gh &&
      xs->cw == xs->fit_cw && xs->ch == xs->fit_ch)
    return; /* ya esta ajustada */
  if (!full && !xs->resizing) { /* el usuario la dejo mas pequena: se respeta */
    float now = fit_scale(gw, gh, xs->cw, xs->ch);
    if (xs->fit > 0 && now < f)
      f = now;
  }
  if (f < 0.25f)
    f = 0.25f;
  xs->fit = f;
  xs->fit_gw = gw;
  xs->fit_gh = gh;
  xs->fit_cw = (int)(gw * f + 0.5f);
  xs->fit_ch = (int)(gh * f + 0.5f);
  if (xs->fit_cw < WIN_MIN) xs->fit_cw = WIN_MIN;
  if (xs->fit_ch < WIN_MIN - TITLEBAR_H) xs->fit_ch = WIN_MIN - TITLEBAR_H;
}

// Vuelca reducido (bilineal) lo que cambia con el dano `r` (relativo al contenido
// gw x gh que empieza en `px`). Lo que sobre de la ventana repite el borde.
static void xs_blit_fit(struct xsurf *xs, const uint32_t *px, int stride, int gw, int gh, rc_t r) {
  float f = xs->fit;
  rc_t d = {(int)(r.x0 * f) - 1, (int)(r.y0 * f) - 1, (int)(r.x1 * f) + 2, (int)(r.y1 * f) + 2};
  if (r.x1 >= gw) d.x1 = xs->cw;
  if (r.y1 >= gh) d.y1 = xs->ch;
  d = rc_clip(d, (rc_t){0, 0, xs->cw, xs->ch});
  if (rc_empty(d))
    return;
  int w = d.x1 - d.x0, h = d.y1 - d.y0;
  uint32_t *out = malloc((size_t)w * h * 4);
  int *sx = malloc((size_t)w * 2 * sizeof(int));
  if (out && sx) {
    for (int x = 0; x < w; x++) {
      float u = (d.x0 + x + 0.5f) / f - 0.5f;
      if (u < 0) u = 0;
      if (u > gw - 1) u = (float)(gw - 1);
      sx[x * 2] = (int)u;
      sx[x * 2 + 1] = (int)((u - (int)u) * 256);
    }
    for (int y = 0; y < h; y++) {
      float v = (d.y0 + y + 0.5f) / f - 0.5f;
      if (v < 0) v = 0;
      if (v > gh - 1) v = (float)(gh - 1);
      int y0 = (int)v, y1 = y0 + 1 < gh ? y0 + 1 : y0;
      uint32_t fy = (uint32_t)((v - y0) * 256);
      const uint32_t *a = px + (size_t)y0 * stride, *b = px + (size_t)y1 * stride;
      for (int x = 0; x < w; x++) {
        int x0 = sx[x * 2], x1 = x0 + 1 < gw ? x0 + 1 : x0;
        uint32_t fx = (uint32_t)sx[x * 2 + 1];
        uint32_t w00 = (256 - fx) * (256 - fy), w10 = fx * (256 - fy);
        uint32_t w01 = (256 - fx) * fy, w11 = fx * fy;
        uint32_t p = a[x0], q = a[x1], s = b[x0], t = b[x1], o = 0xFF000000u;
        for (int c = 0; c < 24; c += 8)
          o |= ((((p >> c) & 255) * w00 + ((q >> c) & 255) * w10 + ((s >> c) & 255) * w01 +
                 ((t >> c) & 255) * w11) >> 16) << c;
        out[(size_t)y * w + x] = o;
      }
    }
    win_blit(xs->win_id, d.x0, d.y0, 0, 0, w, h, w, out);
  }
  free(sx);
  free(out);
}

// Minimo del cliente (en contenido de la ventana de Aurora) para el kernel: el
// borde se para ahi al arrastrar.
static void tl_push_min(struct toplevel *tl) {
  struct xsurf *xs = tl->xs;
  if (!xs || xs->win_id < 0 || xs->is_popup)
    return;
  int w = tl->min_w, h = tl->min_h;
  if (tl->inset_state == 1) {
    w -= tl->in_l + tl->in_r;
    h -= tl->in_t + tl->in_b;
  }
  if (w < 0) w = 0;
  if (h < 0) h = 0;
  if (w > 0 && h > 0 && (w > AREA_W || h > AREA_H)) { /* se ensenara reducida */
    float f = fit_scale(w, h, AREA_W, AREA_H);
    w = (int)(w * f);
    h = (int)(h * f);
  }
  if (w > AREA_W) w = AREA_W;
  if (h > AREA_H) h = AREA_H;
  win_set_state(xs->win_id, WINSRV_STATE_MIN_SIZE | (w << 14) | h);
}

// Le dice al kernel de que ventana cuelga esta: siempre encima de ella, y si es
// modal la de debajo queda bloqueada.
static void tl_push_parent(struct toplevel *tl) {
  if (!tl->xs || tl->xs->win_id < 0)
    return;
  int pid = tl->parent && tl->parent->xs && tl->parent->xs->win_id >= 0
                ? tl->parent->xs->win_id : WINSRV_PARENT_NONE;
  win_set_state(tl->xs->win_id, WINSRV_STATE_PARENT | (tl->modal ? 1 << 8 : 0) | pid);
}

static void tl_set_parent_modal(struct toplevel *tl, struct toplevel *parent, int modal) {
  for (struct toplevel *p = parent; p; p = p->parent)
    if (p == tl)
      parent = NULL; /* haria un bucle */
  if (tl->parent == parent && tl->modal == modal)
    return;
  tl->parent = parent;
  tl->modal = modal;
  tl_push_parent(tl);
}

// `tl` desaparece: nadie debe seguir apuntando a ella.
static void tl_forget(struct toplevel *tl) {
  struct toplevel *o;
  wl_list_for_each(o, &g_toplevels, link)
    if (o->parent == tl)
      o->parent = tl->parent; /* igual que hace el kernel */
  if (tl->dialog_res)
    wl_resource_set_user_data(tl->dialog_res, NULL);
}

// ¿Un contenido de w x h no cabe y se sabe que no puede encogerse? Los limites de
// Wayland y de GTK/Qt en X11 son de fiar; un dialogo X11 que no dice su minimo
// (Tk, Motif...) tampoco: si se encoge, simplemente se corta.
static int xs_rigid(const struct toplevel *tl, int w, int h) {
  if (!tl || (w <= AREA_W && h <= AREA_H))
    return 0;
  if (tl->is_x && tl->min_w <= 1 && tl->min_h <= 1 && (tl->parent || tl->modal))
    return 1;
  int mw = tl->min_w, mh = tl->min_h;
  if (tl->inset_state == 1) {
    mw -= tl->in_l + tl->in_r;
    mh -= tl->in_t + tl->in_b;
  }
  return mw > AREA_W || mh > AREA_H;
}

// Crea la ventana de Aurora de un toplevel (ventana normal con barra de
// titulo) o de un popup (sin decoracion, sin Dock, sin foco).
static void xs_map(struct xsurf *xs, int w, int h) {
  int id, shrunk = 0;
  if (xs->is_popup) {
    if (w < 8) w = 8;
    if (h < 8) h = 8;
    if (xs->x_or) {
      /* override-redirect X11: wx/wy son sus coordenadas absolutas */
    } else if (!xs->parent || xs->parent->win_id < 0) {
      return;
    } else {
      float f = xs->parent->fit > 0 ? xs->parent->fit : 1;
      xs->wx = xs->parent->wx + (int)(xs->px * f);
      xs->wy = xs->parent->wy + (int)(xs->py * f);
    }
    // La posicion del popup se limita a la pantalla (slide).
    if (xs->wx + w > OUT_W) xs->wx = OUT_W - w;
    if (xs->wy + h > OUT_H) xs->wy = OUT_H - h;
    if (xs->wx < 0) xs->wx = 0;
    if (xs->wy < 0) xs->wy = 0;
    id = win_create_ex(xs->wx, xs->wy, w, h, "popup",
                       WIN_FLAGS_NODECORATION | WIN_FLAGS_FIXED_SIZE |
                           WIN_FLAGS_POPUP | WIN_FLAGS_RAW_INPUT |
                           (popup_has_alpha(xs) ? WIN_FLAGS_ALPHA : 0) |
                           (xs->own_margins ? WIN_FLAGS_NOSHADOW : 0) |
                           (xs->remap ? WIN_FLAGS_NOANIM : 0));
  } else {
    if (xs->tl && !xs->tl->is_x && w < xs->tl->min_w) w = xs->tl->min_w;
    if (xs->tl && !xs->tl->is_x && h < xs->tl->min_h) h = xs->tl->min_h;
    if (w < WIN_MIN) w = WIN_MIN;
    if (h < WIN_MIN - TITLEBAR_H) h = WIN_MIN - TITLEBAR_H;
    if (w > WIN_MAX || h + TITLEBAR_H > WIN_MAX) {
      fprintf(stderr, "[aurora-wayland] ventana demasiado grande (%dx%d)\n", w, h);
      return;
    }
    // Mas grande que la zona util (pantalla menos barra de menus y Dock): se
    // reduce y, tras crearla, se le manda un configure para que se redibuje. Si se
    // sabe que no puede (su minimo es mayor), ya nace reducida a escala.
    if (!NO_SCREEN) {
      if (xs_rigid(xs->tl, w, h)) {
        xs_fit(xs, w, h);
        w = xs->fit_cw;
        h = xs->fit_ch;
      } else if (w > AREA_W || h > AREA_H) {
        if (w > AREA_W) w = AREA_W;
        if (h > AREA_H) h = AREA_H;
        shrunk = 1;
      }
    }
    // Cascada ancha: las barras de titulo de las ventanas que se van abriendo
    // quedan a la vista (y se distingue cada app).
    int n = g_win_count % 5;
    xs->wx = 80 + 260 * n;
    xs->wy = 60 + 50 * n + TITLEBAR_H;
    struct xsurf *px = xs->tl && xs->tl->parent ? xs->tl->parent->xs : NULL;
    int child = px && px->win_id >= 0;
    if (child) { /* un dialogo sale centrado sobre su ventana */
      xs->wx = px->wx + (px->cw - w) / 2;
      xs->wy = px->wy + (px->ch - h) / 2;
    }
    if (!NO_SCREEN) {
      // Entera dentro de la pantalla y por encima del Dock.
      if (xs->wx + w > OUT_W) xs->wx = OUT_W - w;
      if (xs->wx < 0) xs->wx = 0;
      if (xs->wy + h > OUT_H - DOCK_RESERVE) xs->wy = OUT_H - DOCK_RESERVE - h;
      if (xs->wy < BAR_TOP + TITLEBAR_H) xs->wy = BAR_TOP + TITLEBAR_H;
    }
    const char *title = xs->tl && xs->tl->title[0] ? xs->tl->title : "Wayland";
    struct toplevel *t = xs->tl;
    // min == max: el cliente no admite redimensionar (dialogos, calculadoras).
    int fixed = t && t->min_w > 0 && t->min_w == t->max_w && t->min_h > 0 &&
                t->min_h == t->max_h;
    id = win_create_ex(xs->wx, xs->wy - TITLEBAR_H, w, h + TITLEBAR_H, title,
                       WIN_FLAGS_RAW_INPUT | (fixed ? WIN_FLAGS_FIXED_SIZE : 0));
    g_win_count++;
  }
  if (id < 0) {
    fprintf(stderr, "[aurora-wayland] win_create fallo\n");
    return;
  }
  xs->win_id = id;
  if (xs->tl && xs->tl->app_id[0])
    win_set_app_id(id, xs->tl->app_id); /* agrupa la ventana en el Dock */
  if (xs->tl && !g_mock) /* Edición de la barra: se traduce a Ctrl+tecla */
    syscall(ASYS_WIN_SET_MENU, (long)id,
            (long)((1u << MCMD_UNDO) | (1u << MCMD_CUT) | (1u << MCMD_COPY) |
                   (1u << MCMD_PASTE) | (1u << MCMD_SELALL) | (1u << MCMD_SAVE)));
  if (xs->tl && !g_mock && !has_launcher(xs->tl->app_id)) {
    // Icono propio de la app: el que trae la ventana (_NET_WM_ICON) o el que
    // dice su app_id en los temas instalados; si no hay, el generico de Aurora.
    char ip[64];
    const char *icon = "/system/icons/app-generic.bmp";
    if (xs->tl->icon[0]) {
      icon = xs->tl->icon;
    } else if (xs->tl->app_id[0]) {
      const char *names[2] = {xs->tl->app_id, NULL};
      const char *dot = strrchr(xs->tl->app_id, '.');
      int nn = 1;
      if (dot && dot[1])
        names[nn++] = dot + 1; /* org.gnome.Foo -> Foo */
      char key[80];
      snprintf(key, sizeof(key), "app-%s", xs->tl->app_id);
      if (aw_icon_for(key, names, nn, ip, sizeof(ip)))
        icon = ip;
    }
    if (icon[0] == '/' && !strcmp(icon, "/system/icons/app-generic.bmp") &&
        xs->tl->title[0]) {
      // Sin icono por app_id: el titulo (en minusculas, con guiones) suele
      // coincidir con el nombre del icono (p. ej. "Hello GTK" -> hello-gtk).
      char tn[64];
      size_t k = 0;
      for (const char *c = xs->tl->title; *c && k < sizeof(tn) - 1; c++)
        tn[k++] = (*c == ' ') ? '-' : (char)((*c >= 'A' && *c <= 'Z') ? *c + 32 : *c);
      tn[k] = 0;
      const char *names[1] = {tn};
      char key[80];
      snprintf(key, sizeof(key), "title-%s", tn);
      if (aw_icon_for(key, names, 1, ip, sizeof(ip)))
        icon = ip;
    }
    syscall(ASYS_WIN_SET_ICON, (long)id, icon);
  }
  xs->cw = w;
  xs->ch = h;
  xs->resizing = xs->waiting = xs->pend = xs->grow_n = 0;
  xs->last_gw = xs->fit > 0 ? xs->fit_gw : w;
  xs->last_gh = xs->fit > 0 ? xs->fit_gh : h;
  xs->fill_w = xs->fill_h = 0;
  wl_list_insert(&g_wins, &xs->wlink);
  if (xs->tl) {
    struct toplevel *o;
    tl_push_min(xs->tl);
    if (xs->tl->parent)
      tl_push_parent(xs->tl);
    wl_list_for_each(o, &g_toplevels, link)
      if (o->parent == xs->tl) /* el dialogo se abrio antes que su ventana */
        tl_push_parent(o);
  }
  if (shrunk && xs->tl)
    xs_configure_now(xs);
  if (xs->tl && xs->tl->is_x) {
    xwm_sync_pos(xs);
    xwm_export(xs);
  }
  foreign_mapped(xs);
  wl_event_source_timer_update(g_pump_timer, 4);
  fprintf(stderr, "[aurora-wayland] %s '%s' -> ventana %d (%dx%d)\n",
          xs->is_popup ? "popup" : "toplevel",
          xs->tl ? xs->tl->title : "", id, w, h);
  if (xs->tl) {
    // Peticiones del cliente anteriores a la ventana.
    if (xs->tl->pending_max) {
      xs->tl->pending_max = 0;
      xs->tl->maximized = 1;
      int rc = win_set_state(id, WINSRV_STATE_MAXIMIZE);
      fprintf(stderr, "[aurora-wayland] maximize pendiente -> rc=%d\n", rc);
    }
    if (xs->tl->pending_min) {
      xs->tl->pending_min = 0;
      win_set_state(id, WINSRV_STATE_MINIMIZE);
    }
  }
}

// ---------------------------------------------------------------------------
// Arbol de superficies, composicion y presentacion en la ventana de Aurora
//
// Una superficie "plana" (sin subsuperficies, sin viewport ni escala) se vuelca
// tal cual a la ventana. Si la raiz tiene subsuperficies mapeadas (o escala /
// viewport) se compone en un canvas del tamano de la superficie raiz, en el
// orden de la pila de subsuperficies, y ese canvas es lo que se vuelca.
// ---------------------------------------------------------------------------
static void surface_calc_size(struct surface *s) {
  int sc = s->scale > 0 ? s->scale : 1;
  if (!s->has_content) {
    s->dw = s->dh = 0;
  } else if (s->vp_dst_w > 0 && s->vp_dst_h > 0) {
    s->dw = s->vp_dst_w;
    s->dh = s->vp_dst_h;
  } else if (s->vp_src_set) {
    s->dw = s->vp_sw;
    s->dh = s->vp_sh;
  } else {
    s->dw = s->buf_w / sc;
    s->dh = s->buf_h / sc;
  }
  if (s->has_content && (s->dw < 1 || s->dh < 1))
    s->dw = s->dh = 1;
}

// Rectangulo del buffer (px) que muestra la superficie.
static void surface_src_rect(const struct surface *s, int *sx, int *sy, int *sw,
                             int *sh) {
  int sc = s->scale > 0 ? s->scale : 1;
  *sx = 0; *sy = 0; *sw = s->buf_w; *sh = s->buf_h;
  if (s->vp_src_set) {
    *sx = s->vp_sx * sc; *sy = s->vp_sy * sc;
    *sw = s->vp_sw * sc; *sh = s->vp_sh * sc;
  }
  if (*sx < 0) *sx = 0;
  if (*sy < 0) *sy = 0;
  if (*sx >= s->buf_w) *sx = s->buf_w - 1;
  if (*sy >= s->buf_h) *sy = s->buf_h - 1;
  if (*sw < 1 || *sx + *sw > s->buf_w) *sw = s->buf_w - *sx;
  if (*sh < 1 || *sy + *sh > s->buf_h) *sh = s->buf_h - *sy;
}

static int surface_is_plain(const struct surface *s) {
  return s->dw == s->buf_w && s->dh == s->buf_h && !s->vp_src_set;
}

static struct surface *tree_root(struct surface *s) {
  while (s->sub && s->sub->parent)
    s = s->sub->parent;
  return s;
}

static void surface_origin(const struct surface *s, int *ox, int *oy) {
  int x = 0, y = 0;
  while (s->sub && s->sub->parent) {
    x += s->sub->x;
    y += s->sub->y;
    s = s->sub->parent;
  }
  *ox = x;
  *oy = y;
}

static int tree_has_subs(const struct surface *s) {
  const struct subsurf *n;
  wl_list_for_each(n, &s->stack, link)
    if (n != &s->self && n->surface && n->surface->has_content)
      return 1;
  return 0;
}

static void sub_unlink(struct subsurf *sb) {
  if (!sb->parent)
    return;
  wl_list_remove(&sb->link);
  wl_list_init(&sb->link);
  sb->parent = NULL;
}

// Mezcla `s` (ARGB premultiplicado) sobre `d`.
static inline uint32_t blend_premul(uint32_t s, uint32_t d) {
  uint32_t ia = 255 - (s >> 24), out = 0;
  for (int sh = 0; sh < 32; sh += 8) {
    uint32_t v = ((s >> sh) & 255) + ((((d >> sh) & 255) * ia + 127) / 255);
    if (v > 255)
      v = 255;
    out |= v << sh;
  }
  return out;
}

// ARGB premultiplicado -> alfa normal.
static inline uint32_t unpremul(uint32_t p) {
  uint32_t a = p >> 24;
  if (a == 255)
    return p;
  if (!a)
    return 0;
  uint32_t out = a << 24;
  for (int sh = 0; sh < 24; sh += 8) {
    uint32_t v = (((p >> sh) & 255) * 255 + a / 2) / a;
    out |= (v > 255 ? 255 : v) << sh;
  }
  return out;
}

// Pinta la superficie `s` (origen (ox,oy) en el canvas de la raiz) en `clip`.
static void draw_surface(struct surface *root, struct surface *s, int ox, int oy,
                         rc_t clip) {
  if (!s->has_content || !s->scratch || s->dw <= 0 || s->dh <= 0)
    return;
  rc_t r = rc_clip((rc_t){ox, oy, ox + s->dw, oy + s->dh}, clip);
  if (rc_empty(r))
    return;
  int sx, sy, sw, sh;
  surface_src_rect(s, &sx, &sy, &sw, &sh);
  int plain = (sw == s->dw && sh == s->dh);
  int cw = root->dw;
  for (int y = r.y0; y < r.y1; y++) {
    uint32_t *dst = root->canvas + (size_t)y * cw;
    int ly = y - oy;
    int srow = sy + (plain ? ly : (int)((long)ly * sh / s->dh));
    const uint32_t *src = s->scratch + (size_t)srow * s->buf_w;
    if (plain && !s->store_alpha) {
      memcpy(dst + r.x0, src + sx + (r.x0 - ox), (size_t)(r.x1 - r.x0) * 4);
      continue;
    }
    for (int x = r.x0; x < r.x1; x++) {
      int lx = x - ox;
      uint32_t p = src[sx + (plain ? lx : (int)((long)lx * sw / s->dw))];
      if (!s->store_alpha || (p >> 24) == 255)
        dst[x] = p | (s->store_alpha ? 0 : 0xFF000000u);
      else if (p >> 24)
        dst[x] = blend_premul(p, dst[x]);
    }
  }
}

static void compose_node(struct surface *root, struct surface *s, int ox, int oy,
                         rc_t clip) {
  struct subsurf *n;
  wl_list_for_each(n, &s->stack, link) {
    if (n == &s->self)
      draw_surface(root, s, ox, oy, clip);
    else if (n->surface && n->surface->has_content)
      compose_node(root, n->surface, ox + n->x, oy + n->y, clip);
  }
}

static void popup_children_remap(struct xsurf *xs);

// Vuelca `d` de `px` (ancho `w`, alto `h`) a la ventana de Aurora de la raiz,
// con la politica de geometria/recorte de decoraciones CSD.
static void present(struct surface *s, const uint32_t *px, int w, int h, rc_t d) {
  struct xsurf *xs = s->xs;
  struct toplevel *tl = xs->tl;
  // Area visible: la geometria de ventana (sin sombras CSD) o el buffer.
  int gx = 0, gy = 0, gw = w, gh = h;
  if (xs->has_geom) {
    gx = xs->gx; gy = xs->gy; gw = xs->gw; gh = xs->gh;
    if (gx < 0) { gw += gx; gx = 0; }
    if (gy < 0) { gh += gy; gy = 0; }
    if (gx + gw > w) gw = w - gx;
    if (gy + gh > h) gh = h - gy;
    if (gw <= 0 || gh <= 0) { gx = gy = 0; gw = w; gh = h; }
  }
  if (tl && !tl_is_ssd(tl)) {
    // Cliente que dibuja su propio marco: recortar barra/bordes.
    if (tl->inset_state == 0 && xs->has_geom) {
      int margins = gx > 0 || gy > 0 || gw < w || gh < h;
      tl->rule = csd_rule_find(tl);
      tl->inset_state = (tl->rule && margins) ? 1 : 2;
      fprintf(stderr, "[aurora-wayland] '%s' (app_id '%s') sin xdg-decoration: %s\n",
              tl->title, tl->app_id,
              tl->inset_state == 1 ? "recorte de su marco" : "se deja tal cual");
    }
    if (tl->inset_state == 1) {
      // Maximizada, el toolkit quita bordes laterales/inferior pero deja la barra.
      int l = tl->maximized ? 0 : tl->rule->l, r = tl->maximized ? 0 : tl->rule->r;
      int b = tl->maximized ? 0 : tl->rule->b, t = tl->rule->t;
      if (gw - l - r >= WIN_MIN && gh - t - b >= WIN_MIN - TITLEBAR_H) {
        gx += l; gy += t; gw -= l + r; gh -= t + b;
        if (tl->in_l != l || tl->in_t != t || tl->in_r != r || tl->in_b != b) {
          tl->in_l = l; tl->in_t = t; tl->in_r = r; tl->in_b = b;
          tl_push_min(tl);
        }
      }
    }
  }
  xs->vx = gx;
  xs->vy = gy;
  int fresh = 0, old_id = -1;
  if (xs->win_id >= 0 && popup_has_alpha(xs) &&
      (xs->remap || xs->cw != (gw < 8 ? 8 : gw) || xs->ch != (gh < 8 ? 8 : gh))) {
    // El popup crecio o se movio (los paneles de Firefox crecen al rellenarse): la
    // ventana de Aurora tiene tamano fijo, asi que se cambia por otra. La vieja se
    // cierra despues de pintar la nueva para que no parpadee.
    old_id = xs->win_id;
    wl_list_remove(&xs->wlink);
    xs->win_id = -1;
    xs->remap = 1;
  }
  if (xs->win_id < 0) {
    if (popup_has_alpha(xs)) {
      // Bordes (centro de cada lado) transparentes: el cliente ya dibuja su sombra.
      const uint32_t *o = px + (size_t)gy * w + gx;
      xs->own_margins = (o[gw / 2] >> 24) < 128 && (o[(size_t)(gh / 2) * w] >> 24) < 128;
    }
    xs_map(xs, gw, gh);
    fresh = 1;
    xs->remap = 0;
  }
  if (xs->win_id < 0) {
    if (old_id >= 0)
      win_destroy(old_id);
    return;
  }
  rc_t r = fresh ? (rc_t){0, 0, w, h} : d;
  r = rc_clip(r, (rc_t){gx, gy, gx + gw, gy + gh});
  if (rc_empty(r)) {
    if (tl)
      xs_client_size(xs, gw, gh);
    return;
  }
  if (popup_has_alpha(xs)) {
    // Wayland entrega el color premultiplicado; el compositor lo espera sin
    // premultiplicar.
    int rw = r.x1 - r.x0, rh = r.y1 - r.y0;
    uint32_t *tmp = malloc((size_t)rw * rh * 4);
    if (!tmp) {
      if (old_id >= 0)
        win_destroy(old_id);
      return;
    }
    for (int y = 0; y < rh; y++) {
      const uint32_t *src = px + (size_t)(r.y0 + y) * w + r.x0;
      uint32_t *dst = tmp + (size_t)y * rw;
      for (int x = 0; x < rw; x++)
        dst[x] = unpremul(src[x]);
    }
    win_blit(xs->win_id, r.x0 - gx, r.y0 - gy, 0, 0, rw, rh, rw, tmp);
    free(tmp);
    if (old_id >= 0) {
      win_destroy(old_id);
      popup_children_remap(xs);
    }
    return;
  }
  float was = xs->fit;
  int was_w = xs->fit_cw, was_h = xs->fit_ch;
  xs_fit(xs, gw, gh);
  if (xs->fit > 0) {
    if (xs->fit != was || xs->fit_cw != was_w || xs->fit_ch != was_h || xs->fill_w != xs->cw ||
        xs->fill_h != xs->ch)
      r = (rc_t){gx, gy, gx + gw, gy + gh};
    xs->fill_w = xs->cw;
    xs->fill_h = xs->ch;
    xs_blit_fit(xs, px + (size_t)gy * w + gx, w, gw, gh, rc_move(r, -gx, -gy));
    if (!fresh)
      xs_client_size(xs, gw, gh);
    return;
  }
  if (was > 0) /* vuelve a su tamano real: entero */
    r = (rc_t){gx, gy, gx + gw, gy + gh};
  win_blit(xs->win_id, r.x0 - gx, r.y0 - gy, r.x0, r.y0, r.x1 - r.x0,
           r.y1 - r.y0, w, (uint32_t *)px);
  if (!tl)
    return;
  if ((gw < xs->cw || gh < xs->ch) &&
      (r.x1 == gx + gw || r.y1 == gy + gh || xs->fill_w != xs->cw ||
       xs->fill_h != xs->ch || xs->fill_gw != gw || xs->fill_gh != gh))
    xs_fill_rest(xs, px + (size_t)gy * w + gx, w, gw, gh);
  if (!fresh)
    xs_client_size(xs, gw, gh);
}

// `d` (coordenadas de la superficie raiz) ha cambiado: componer y presentar.
static void root_update(struct surface *root, rc_t d) {
  struct xsurf *xs = root->xs;
  if (!xs || !(xs->tl || xs->is_popup) || !root->has_content)
    return;
  rc_t all = {0, 0, root->dw, root->dh};
  if (root->pres_w != root->dw || root->pres_h != root->dh)
    d = all;
  d = rc_clip(d, all);
  if (rc_empty(d))
    return;
  if (surface_is_plain(root) && !tree_has_subs(root)) {
    root->canvas_valid = 0;
    present(root, root->scratch, root->dw, root->dh, d);
  } else {
    size_t need = (size_t)root->dw * root->dh;
    if (root->canvas_px < need) {
      free(root->canvas);
      root->canvas = malloc(need * 4);
      root->canvas_px = root->canvas ? need : 0;
      root->canvas_valid = 0;
    }
    if (!root->canvas)
      return;
    if (!root->canvas_valid)
      d = all;
    const uint32_t bg = popup_has_alpha(xs) ? 0 : 0xFF000000u;
    for (int y = d.y0; y < d.y1; y++) {
      uint32_t *row = root->canvas + (size_t)y * root->dw;
      for (int x = d.x0; x < d.x1; x++)
        row[x] = bg;
    }
    compose_node(root, root, 0, 0, d);
    root->canvas_valid = 1;
    present(root, root->canvas, root->dw, root->dh, d);
  }
  root->pres_w = root->dw;
  root->pres_h = root->dh;
}

// Los submenus de un popup cuya ventana se acaba de rehacer: se rehacen tambien,
// para que sigan por encima y en su sitio.
static void popup_children_remap(struct xsurf *xs) {
  struct xsurf *kids[8], *o;
  int n = 0;
  wl_list_for_each(o, &g_wins, wlink)
    if (o->parent == xs && popup_has_alpha(o) && o->surface && n < 8)
      kids[n++] = o;
  for (int i = 0; i < n; i++) {
    kids[i]->remap = 1;
    root_update(kids[i]->surface,
                (rc_t){0, 0, kids[i]->surface->dw, kids[i]->surface->dh});
  }
}

// El dano `d` (coords de `s`) sube por el arbol hasta la raiz. Una
// subsuperficie en modo sync retiene el dano hasta el commit de su padre.
static void surface_damage_up(struct surface *s, rc_t d) {
  while (s->sub && s->sub->parent) {
    struct subsurf *sb = s->sub;
    if (sb->sync) {
      rc_union(&sb->pdmg, d);
      return;
    }
    d = rc_move(d, sb->x, sb->y);
    s = sb->parent;
  }
  root_update(s, d);
}

// ---------------------------------------------------------------------------
// zwp_linux_dmabuf_v1: buffers dma-buf lineales XRGB8888/ARGB8888 de un plano
// (los que crean Mesa/GBM, Xwayland o los clientes con PRIME). El fd se mapea
// una vez (las paginas son las del GEM exportado: sin copia) y cada commit lo
// vuelca al almacen de la superficie igual que un wl_shm.
// ---------------------------------------------------------------------------
#define DRM_FMT_XRGB8888 0x34325258u
#define DRM_FMT_ARGB8888 0x34325241u

#define DRM_MOD_LINEAR 0ull

struct dmabuf_buf {
  void *gh; /* import de GPU cacheado (gpuimp) */
  int gpu; /* modificador no lineal: la CPU no puede leerlo (vidmem) */
  uint64_t modifier;
  int fd;
  int w, h, stride, offset;
  uint32_t format;
  uint8_t *map;
  size_t map_len;
};

struct dmabuf_params {
  uint64_t modifier;
  int fd; /* -1 = plano 0 sin anadir */
  uint32_t offset, stride;
  int used;
};

static void dmabuf_buf_destroy_res(struct wl_resource *r);
static void dmabuf_buffer_destroy(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  wl_resource_destroy(r);
}
static const struct wl_buffer_interface dmabuf_buffer_impl = {
    .destroy = dmabuf_buffer_destroy,
};
static struct dmabuf_buf *dmabuf_buf_from(struct wl_resource *buf) {
  if (!buf || !wl_resource_instance_of(buf, &wl_buffer_interface,
                                       &dmabuf_buffer_impl))
    return NULL;
  return wl_resource_get_user_data(buf);
}
static int dmabuf_buf_map(struct dmabuf_buf *b) {
  if (b->map)
    return 1;
  if (b->gpu)
    return 0;
  off_t len = lseek(b->fd, 0, SEEK_END);
  size_t need = (size_t)b->offset + (size_t)b->stride * b->h;
  if (len < 0 || (size_t)len < need)
    return 0;
  void *m = mmap(NULL, (size_t)len, PROT_READ, MAP_SHARED, b->fd, 0);
  if (m == MAP_FAILED)
    return 0;
  b->map = m;
  b->map_len = (size_t)len;
  return 1;
}
static void dmabuf_buf_destroy_res(struct wl_resource *r) {
  struct dmabuf_buf *b = wl_resource_get_user_data(r);
  if (!b)
    return;
  if (b->map)
    munmap(b->map, b->map_len);
  gpuimp_release(b->gh);
  close(b->fd);
  free(b);
}

static struct wl_resource *dmabuf_make_buffer(struct wl_client *c,
                                              struct wl_resource *pr, uint32_t id,
                                              int w, int h, uint32_t format,
                                              uint32_t flags, int immed) {
  struct dmabuf_params *p = wl_resource_get_user_data(pr);
  static int dbg_n;
  if (dbg_n++ < 40)
    fprintf(stderr, "[aurora-wayland] dmabuf create%s %dx%d fmt=0x%x flags=%u mod=0x%llx stride=%u fd=%d\n",
            immed ? "_immed" : "", w, h, format, flags, (unsigned long long)p->modifier,
            p->stride, p->fd);
  if (p->used) {
    wl_resource_post_error(pr, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                           "params ya usado");
    return NULL;
  }
  p->used = 1;
  int ok = p->fd >= 0 && w > 0 && h > 0 && w <= 8192 && h <= 8192 &&
           flags == 0 && (format == DRM_FMT_XRGB8888 || format == DRM_FMT_ARGB8888) &&
           p->stride >= (uint32_t)w * 4;
  if (p->fd < 0) {
    wl_resource_post_error(pr, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
                           "falta el plano 0");
    return NULL;
  }
  struct dmabuf_buf *b = ok ? calloc(1, sizeof(*b)) : NULL;
  if (b) {
    b->fd = p->fd;
    p->fd = -1;
    b->w = w;
    b->h = h;
    b->stride = (int)p->stride;
    b->offset = (int)p->offset;
    b->format = format;
    b->modifier = p->modifier;
    b->gpu = p->modifier != DRM_MOD_LINEAR;
    if (!b->gpu && !dmabuf_buf_map(b)) {
      if (*gpuimp_driver()) {
        b->gpu = 1; /* sin mmap: se lee por EGL como un tiled */
      } else {
        close(b->fd);
        free(b);
        b = NULL;
      }
    }
  }
  if (!b) {
    fprintf(stderr, "[aurora-wayland] dmabuf rechazado (%dx%d fmt=0x%x flags=%u mod=0x%llx)\n", w, h,
            format, flags, (unsigned long long)p->modifier);
    if (immed)
      wl_resource_post_error(pr, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                             "dmabuf no soportado");
    else
      zwp_linux_buffer_params_v1_send_failed(pr);
    return NULL;
  }
  struct wl_resource *buf = wl_resource_create(c, &wl_buffer_interface, 1, id);
  if (!buf) {
    if (b->map)
      munmap(b->map, b->map_len);
    close(b->fd);
    free(b);
    wl_client_post_no_memory(c);
    return NULL;
  }
  wl_resource_set_implementation(buf, &dmabuf_buffer_impl, b, dmabuf_buf_destroy_res);
  if (!immed)
    zwp_linux_buffer_params_v1_send_created(pr, buf);
  return buf;
}

static int dmabuf_mod_ok(uint64_t mod);
static void dparams_destroy(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  wl_resource_destroy(r);
}
static void dparams_add(struct wl_client *c, struct wl_resource *r, int32_t fd,
                        uint32_t plane, uint32_t offset, uint32_t stride,
                        uint32_t mod_hi, uint32_t mod_lo) {
  (void)c;
  struct dmabuf_params *p = wl_resource_get_user_data(r);
  if (p->used) {
    close(fd);
    wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                           "params ya usado");
    return;
  }
  if (plane != 0) {
    close(fd);
    wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX,
                           "solo hay un plano");
    return;
  }
  if (p->fd >= 0) {
    close(fd);
    wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET,
                           "plano 0 ya anadido");
    return;
  }
  uint64_t mod = ((uint64_t)mod_hi << 32) | mod_lo;
  if (!dmabuf_mod_ok(mod)) {
    fprintf(stderr, "[aurora-wayland] dmabuf add: modificador 0x%llx no soportado\n",
            (unsigned long long)mod);
    close(fd);
    return; /* el create posterior fallara por plano ausente */
  }
  p->modifier = mod;
  p->fd = fd;
  p->offset = offset;
  p->stride = stride;
}
static void dparams_create(struct wl_client *c, struct wl_resource *r, int32_t w,
                           int32_t h, uint32_t format, uint32_t flags) {
  dmabuf_make_buffer(c, r, 0, w, h, format, flags, 0);
}
static void dparams_create_immed(struct wl_client *c, struct wl_resource *r,
                                 uint32_t id, int32_t w, int32_t h,
                                 uint32_t format, uint32_t flags) {
  dmabuf_make_buffer(c, r, id, w, h, format, flags, 1);
}
static const struct zwp_linux_buffer_params_v1_interface dparams_impl = {
    .destroy = dparams_destroy,
    .add = dparams_add,
    .create = dparams_create,
    .create_immed = dparams_create_immed,
};
static void dparams_free(struct wl_resource *r) {
  struct dmabuf_params *p = wl_resource_get_user_data(r);
  if (p && p->fd >= 0)
    close(p->fd);
  free(p);
}
static void dmabuf_create_params(struct wl_client *c, struct wl_resource *r,
                                 uint32_t id) {
  struct dmabuf_params *p = calloc(1, sizeof(*p));
  struct wl_resource *pr =
      p ? wl_resource_create(c, &zwp_linux_buffer_params_v1_interface,
                             wl_resource_get_version(r), id)
        : NULL;
  if (!pr) {
    free(p);
    wl_client_post_no_memory(c);
    return;
  }
  p->fd = -1;
  wl_resource_set_implementation(pr, &dparams_impl, p, dparams_free);
}
// Feedback v4: nodo de render de la GPU + tabla de (formato, modificador).
// Tabla de (formato, modificador): LINEAR (lo lee la CPU) + los modificadores de render que
// reporta el EGL de la GPU (NVIDIA: block-linear con varias alturas/kinds). Se construye una vez.
static struct { uint32_t fmt; uint64_t mod; } g_dmabuf_tab[2 + 2 * 64];
static int g_dmabuf_tab_n;
static uint64_t g_gpu_mods[64];
static int g_gpu_mods_n;
static int g_dmabuf_tab_built;
static int g_dmabuf_tab_fd = -1;

/* Sin lectura de vuelta (iGPU Intel con LLC, memoria compartida con la CPU): solo se
 * anuncia LINEAR, asi Mesa (crocus/iris) y glamor dibujan en buffers que la CPU lee
 * tal cual por mmap del dma-buf. Se copia solo el dano, sin import EGL ni glReadPixels
 * ni glFinish por fotograma. Los tiled que algun cliente mande igualmente se siguen
 * aceptando (lectura por EGL). Se desactiva con /usr/share/aurora/gpu-readback o
 * AW_GPU_READBACK=1. */
static int g_gpu_direct = -1;
static int gpu_direct(void) {
  if (g_gpu_direct < 0) {
    const char *d = gpuimp_driver();
    g_gpu_direct = (!strcmp(d, "i915") || !strcmp(d, "xe")) && !getenv("AW_GPU_READBACK") &&
                   access("/usr/share/aurora/gpu-readback", F_OK) != 0;
    fprintf(stderr, "[aurora-wayland] GPU %s: %s\n", *d ? d : "?",
            g_gpu_direct ? "buffers LINEAR leidos directamente (sin lectura de vuelta)"
                         : "lectura de vuelta por EGL");
  }
  return g_gpu_direct;
}

static void dmabuf_tab_build(void) {
  if (g_dmabuf_tab_built)
    return;
  g_dmabuf_tab_built = 1;
  g_gpu_mods_n = gpuimp_query_modifiers(DRM_FMT_XRGB8888, g_gpu_mods, 64);
  static const uint32_t fmts[] = {DRM_FMT_XRGB8888, DRM_FMT_ARGB8888};
  for (int f = 0; f < 2; f++) {
    g_dmabuf_tab[g_dmabuf_tab_n].fmt = fmts[f];
    g_dmabuf_tab[g_dmabuf_tab_n++].mod = DRM_MOD_LINEAR;
    for (int m = 0; m < g_gpu_mods_n && !gpu_direct(); m++) {
      if (g_gpu_mods[m] == DRM_MOD_LINEAR)
        continue;
      g_dmabuf_tab[g_dmabuf_tab_n].fmt = fmts[f];
      g_dmabuf_tab[g_dmabuf_tab_n++].mod = g_gpu_mods[m];
    }
  }
  fprintf(stderr, "[aurora-wayland] dmabuf: %d entradas en la tabla (%d modificadores de GPU)\n",
          g_dmabuf_tab_n, g_gpu_mods_n);
}
static int dmabuf_mod_ok(uint64_t mod) {
  dmabuf_tab_build();
  for (int i = 0; i < g_dmabuf_tab_n; i++)
    if (g_dmabuf_tab[i].mod == mod)
      return 1;
  for (int i = 0; i < g_gpu_mods_n; i++) /* no anunciados, pero legibles por EGL */
    if (g_gpu_mods[i] == mod)
      return 1;
  return 0;
}

static dev_t dmabuf_main_device(void) {
  struct stat st;
  if (stat("/dev/dri/renderD128", &st) == 0)
    return st.st_rdev;
  if (stat("/dev/dri/card0", &st) == 0)
    return st.st_rdev;
  return 0;
}

static int dmabuf_table_fd(void) {
  dmabuf_tab_build();
  if (g_dmabuf_tab_fd >= 0)
    return g_dmabuf_tab_fd;
  char path[] = "/tmp/aw-dmabuf-tab-XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0)
    return -1;
  unlink(path);
  for (int i = 0; i < g_dmabuf_tab_n; i++) {
    struct { uint32_t fmt, pad; uint64_t mod; } e = {g_dmabuf_tab[i].fmt, 0,
                                                      g_dmabuf_tab[i].mod};
    if (write(fd, &e, sizeof(e)) != (ssize_t)sizeof(e)) {
      close(fd);
      return -1;
    }
  }
  g_dmabuf_tab_fd = fd;
  return fd;
}

static void dfb_destroy(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  wl_resource_destroy(r);
}
static const struct zwp_linux_dmabuf_feedback_v1_interface dfb_impl = {
    .destroy = dfb_destroy,
};
static void dmabuf_send_feedback(struct wl_client *c, struct wl_resource *dm,
                                 uint32_t id) {
  struct wl_resource *fb = wl_resource_create(
      c, &zwp_linux_dmabuf_feedback_v1_interface, wl_resource_get_version(dm), id);
  if (!fb) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(fb, &dfb_impl, NULL, NULL);
  dev_t dev = dmabuf_main_device();
  struct wl_array darr;
  wl_array_init(&darr);
  dev_t *dp = wl_array_add(&darr, sizeof(dev));
  if (dp)
    *dp = dev;
  zwp_linux_dmabuf_feedback_v1_send_main_device(fb, &darr);
  int tfd = dmabuf_table_fd();
  if (tfd >= 0)
    zwp_linux_dmabuf_feedback_v1_send_format_table(
        fb, tfd, (uint32_t)(g_dmabuf_tab_n * 16));
  zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(fb, &darr);
  zwp_linux_dmabuf_feedback_v1_send_tranche_flags(fb, 0);
  struct wl_array idx;
  wl_array_init(&idx);
  for (uint16_t i = 0; i < g_dmabuf_tab_n; i++) {
    uint16_t *ip = wl_array_add(&idx, sizeof(*ip));
    if (ip)
      *ip = i;
  }
  zwp_linux_dmabuf_feedback_v1_send_tranche_formats(fb, &idx);
  zwp_linux_dmabuf_feedback_v1_send_tranche_done(fb);
  zwp_linux_dmabuf_feedback_v1_send_done(fb);
  wl_array_release(&idx);
  wl_array_release(&darr);
  fprintf(stderr, "[aurora-wayland] dmabuf feedback v%d: main_device=%u:%u\n",
          wl_resource_get_version(dm), (unsigned)major(dev), (unsigned)minor(dev));
}
static void dmabuf_get_default_feedback(struct wl_client *c, struct wl_resource *r,
                                        uint32_t id) {
  dmabuf_send_feedback(c, r, id);
}
static void dmabuf_get_surface_feedback(struct wl_client *c, struct wl_resource *r,
                                        uint32_t id, struct wl_resource *surf) {
  (void)surf;
  dmabuf_send_feedback(c, r, id);
}
static const struct zwp_linux_dmabuf_v1_interface dmabuf_impl = {
    .destroy = noop_destroy,
    .create_params = dmabuf_create_params,
    .get_default_feedback = dmabuf_get_default_feedback,
    .get_surface_feedback = dmabuf_get_surface_feedback,
};
static void dmabuf_bind(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
  (void)d;
  struct wl_resource *r = wl_resource_create(c, &zwp_linux_dmabuf_v1_interface, v, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &dmabuf_impl, NULL, NULL);
  if (v >= 4) /* v4: todo va por feedback */
    return;
  static const uint32_t fmts[] = {DRM_FMT_XRGB8888, DRM_FMT_ARGB8888};
  for (unsigned i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++) {
    if (v >= 3) {
      dmabuf_tab_build();
      for (int t = 0; t < g_dmabuf_tab_n; t++)
        if (g_dmabuf_tab[t].fmt == fmts[i])
          zwp_linux_dmabuf_v1_send_modifier(r, fmts[i], (uint32_t)(g_dmabuf_tab[t].mod >> 32),
                                            (uint32_t)g_dmabuf_tab[t].mod);
    } else
      zwp_linux_dmabuf_v1_send_format(r, fmts[i]);
  }
}

// Copia el buffer shm al almacen de la superficie; devuelve el dano en px de
// buffer. En subsuperficies y popups se conserva el alfa; la raiz de una ventana
// normal se fuerza opaca.
static rc_t surface_ingest(struct surface *s, const uint8_t *src, int w, int h,
                           int stride, int argb) {
  int keep_alpha = argb && (s->sub != NULL || popup_has_alpha(s->xs));
  rc_t all = {0, 0, w, h};
  rc_t d = all;
  if (w == s->buf_w && h == s->buf_h && s->has_content &&
      s->store_alpha == keep_alpha && s->dmg_x1 > s->dmg_x0)
    d = rc_clip((rc_t){s->dmg_x0, s->dmg_y0, s->dmg_x1, s->dmg_y1}, all);
  size_t need = (size_t)w * h;
  if (s->scratch_px < need) {
    free(s->scratch);
    s->scratch = malloc(need * 4);
    s->scratch_px = s->scratch ? need : 0;
    d = all;
  }
  if (!s->scratch) {
    s->has_content = 0;
    return (rc_t){0, 0, 0, 0};
  }
  uint32_t force = keep_alpha ? 0 : 0xFF000000u;
  for (int y = d.y0; y < d.y1; y++) {
    const uint32_t *row = (const uint32_t *)(src + (size_t)y * stride);
    uint32_t *dst = s->scratch + (size_t)y * w;
    for (int x = d.x0; x < d.x1; x++)
      dst[x] = row[x] | force;
  }
  s->store_alpha = keep_alpha;
  s->buf_w = w;
  s->buf_h = h;
  s->has_content = 1;
  return d;
}


/* ---- wp_linux_drm_syncobj_v1 (explicit sync) ----
 * Opt-in: solo se anuncia con /usr/share/aurora/explicit-sync o AW_EXPLICIT_SYNC (los clientes que lo
 * ven lo usan, y el camino de fences de la GPU no esta verificado en todo el hardware).
 * Acquire: se espera el punto (TIMELINE_WAIT, WAIT_FOR_SUBMIT, 100 ms) antes de leer el buffer.
 * Release: se senala el punto cuando la copia termino (wl_buffer.release se sigue enviando). */
static int g_sync_fd = -1;
struct sync_tl {
  uint32_t handle;
  int refs;
};
static int sync_open(void) {
  if (g_sync_fd < 0)
    g_sync_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
  return g_sync_fd;
}
static struct sync_tl *sync_tl_ref(struct sync_tl *t) {
  if (t)
    t->refs++;
  return t;
}
static void sync_tl_unref(struct sync_tl *t) {
  if (!t || --t->refs > 0)
    return;
  struct drm_syncobj_destroy d = {.handle = t->handle};
  ioctl(g_sync_fd, DRM_IOCTL_SYNCOBJ_DESTROY, &d);
  free(t);
}
static void sync_wait_point(struct sync_tl *t, uint64_t pt) {
  static int logged;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  int64_t abs_ns = (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec + 100000000ll;
  struct drm_syncobj_timeline_wait w = {.handles = (uintptr_t)&t->handle, .points = (uintptr_t)&pt,
                                        .timeout_nsec = abs_ns, .count_handles = 1,
                                        .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT};
  int rc = ioctl(g_sync_fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &w);
  if (logged < 20 && (logged++ < 3 || rc != 0))
    fprintf(stderr, "[aurora-wayland] explicit sync: espera acquire h=%u pt=%llu -> %d (errno %d)\n",
            t->handle, (unsigned long long)pt, rc, rc ? errno : 0);
}
static void sync_signal_point(struct sync_tl *t, uint64_t pt) {
  static int logged;
  struct drm_syncobj_timeline_array a = {.handles = (uintptr_t)&t->handle, .points = (uintptr_t)&pt,
                                         .count_handles = 1};
  int rc = ioctl(g_sync_fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &a);
  if (logged < 20 && (logged++ < 3 || rc != 0))
    fprintf(stderr, "[aurora-wayland] explicit sync: release h=%u pt=%llu -> %d (errno %d)\n",
            t->handle, (unsigned long long)pt, rc, rc ? errno : 0);
}

static void sync_tl_destroy_req(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  wl_resource_destroy(r);
}
static void sync_tl_res_destroy(struct wl_resource *r) {
  sync_tl_unref(wl_resource_get_user_data(r));
}
static const struct wp_linux_drm_syncobj_timeline_v1_interface sync_tl_impl = {
    .destroy = sync_tl_destroy_req,
};

static void sync_surf_destroy_req(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  wl_resource_destroy(r);
}
static void sync_surf_set_point(struct wl_resource *r, struct wl_resource *tlr, uint32_t hi, uint32_t lo,
                                int acquire) {
  struct surface *s = wl_resource_get_user_data(r);
  if (!s) {
    wl_resource_post_error(r, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_SURFACE, "superficie destruida");
    return;
  }
  struct sync_tl *t = sync_tl_ref(wl_resource_get_user_data(tlr));
  uint64_t pt = ((uint64_t)hi << 32) | lo;
  if (acquire) {
    sync_tl_unref(s->sync_acq);
    s->sync_acq = t;
    s->sync_acq_pt = pt;
  } else {
    sync_tl_unref(s->sync_rel);
    s->sync_rel = t;
    s->sync_rel_pt = pt;
  }
}
static void sync_surf_set_acquire(struct wl_client *c, struct wl_resource *r, struct wl_resource *tl,
                                  uint32_t hi, uint32_t lo) {
  (void)c;
  sync_surf_set_point(r, tl, hi, lo, 1);
}
static void sync_surf_set_release(struct wl_client *c, struct wl_resource *r, struct wl_resource *tl,
                                  uint32_t hi, uint32_t lo) {
  (void)c;
  sync_surf_set_point(r, tl, hi, lo, 0);
}
static void sync_surf_res_destroy(struct wl_resource *r) {
  struct surface *s = wl_resource_get_user_data(r);
  if (!s)
    return;
  s->sync_res = NULL;
  sync_tl_unref(s->sync_acq);
  sync_tl_unref(s->sync_rel);
  s->sync_acq = s->sync_rel = NULL;
}
static const struct wp_linux_drm_syncobj_surface_v1_interface sync_surf_impl = {
    .destroy = sync_surf_destroy_req,
    .set_acquire_point = sync_surf_set_acquire,
    .set_release_point = sync_surf_set_release,
};

static void sync_mgr_destroy_req(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  wl_resource_destroy(r);
}
static void sync_mgr_get_surface(struct wl_client *c, struct wl_resource *mgr, uint32_t id,
                                 struct wl_resource *surf) {
  struct surface *s = wl_resource_get_user_data(surf);
  if (s->sync_res) {
    wl_resource_post_error(mgr, WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_SURFACE_EXISTS,
                           "la superficie ya tiene un wp_linux_drm_syncobj_surface_v1");
    return;
  }
  struct wl_resource *r = wl_resource_create(c, &wp_linux_drm_syncobj_surface_v1_interface,
                                             wl_resource_get_version(mgr), id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &sync_surf_impl, s, sync_surf_res_destroy);
  s->sync_res = r;
  fprintf(stderr, "[aurora-wayland] explicit sync: get_surface s=%p\n", (void *)s);
}
static void sync_mgr_import_timeline(struct wl_client *c, struct wl_resource *mgr, uint32_t id, int32_t fd) {
  struct drm_syncobj_handle a = {.fd = fd};
  int dfd = sync_open();
  int rc = dfd < 0 ? -1 : ioctl(dfd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &a);
  close(fd);
  if (rc != 0) {
    fprintf(stderr, "[aurora-wayland] explicit sync: import_timeline fallo (errno %d)\n", errno);
    wl_resource_post_error(mgr, WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_INVALID_TIMELINE,
                           "no se pudo importar la timeline");
    return;
  }
  struct sync_tl *t = calloc(1, sizeof(*t));
  struct wl_resource *r = t ? wl_resource_create(c, &wp_linux_drm_syncobj_timeline_v1_interface,
                                                 wl_resource_get_version(mgr), id) : NULL;
  if (!r) {
    free(t);
    wl_client_post_no_memory(c);
    return;
  }
  t->handle = a.handle;
  t->refs = 1;
  fprintf(stderr, "[aurora-wayland] explicit sync: timeline importada h=%u\n", a.handle);
  wl_resource_set_implementation(r, &sync_tl_impl, t, sync_tl_res_destroy);
}
static const struct wp_linux_drm_syncobj_manager_v1_interface sync_mgr_impl = {
    .destroy = sync_mgr_destroy_req,
    .get_surface = sync_mgr_get_surface,
    .import_timeline = sync_mgr_import_timeline,
};
static void sync_mgr_bind(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
  (void)data;
  struct wl_resource *r = wl_resource_create(c, &wp_linux_drm_syncobj_manager_v1_interface, 1, id);
  (void)ver;
  fprintf(stderr, "[aurora-wayland] explicit sync: un cliente enlazo el manager\n");
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &sync_mgr_impl, NULL, NULL);
}

static void surface_commit(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  struct surface *s = wl_resource_get_user_data(r);
  struct xsurf *xs = s->xs;
  struct toplevel *tl = xs ? xs->tl : NULL;

  // Primer commit de un xdg_surface: hay que configurar antes de aceptar buffer.
  if (xs && !xs->configured_sent) {
    if (tl)
      toplevel_send_configure(tl, 0, 0);
    else if (xs->is_popup)
      xs->configured_sent = 1;
  }

  if (g_debug)
    fprintf(stderr, "[aurora-wayland] commit s=%p xs=%p sub=%p attach=%d buf=%p dmg=(%d,%d)-(%d,%d)\n",
            (void *)s, (void *)xs, (void *)s->sub, s->has_attach, (void *)s->buffer,
            s->dmg_x0, s->dmg_y0, s->dmg_x1, s->dmg_y1);

  // Estado pendiente: escala y viewport.
  int need_all = 0;
  if (s->scale != s->pend_scale) {
    s->scale = s->pend_scale;
    need_all = 1;
  }
  if (s->vp_src_set != s->pvp_src_set || s->vp_sx != s->pvp_sx ||
      s->vp_sy != s->pvp_sy || s->vp_sw != s->pvp_sw || s->vp_sh != s->pvp_sh ||
      s->vp_dst_w != s->pvp_dst_w || s->vp_dst_h != s->pvp_dst_h) {
    s->vp_src_set = s->pvp_src_set;
    s->vp_sx = s->pvp_sx; s->vp_sy = s->pvp_sy;
    s->vp_sw = s->pvp_sw; s->vp_sh = s->pvp_sh;
    s->vp_dst_w = s->pvp_dst_w; s->vp_dst_h = s->pvp_dst_h;
    need_all = 1;
  }

  /* Explicit sync: validar y tomar los puntos pendientes de este commit. */
  struct sync_tl *sx_acq = NULL, *sx_rel = NULL;
  uint64_t sx_apt = 0, sx_rpt = 0;
  if (s->sync_res) {
    int has_buf = s->has_attach && s->buffer;
    if (has_buf && !dmabuf_buf_from(s->buffer)) {
      wl_resource_post_error(s->sync_res, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_UNSUPPORTED_BUFFER,
                             "buffer sin soporte de explicit sync");
      return;
    }
    if (!has_buf && (s->sync_acq || s->sync_rel)) {
      wl_resource_post_error(s->sync_res, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_BUFFER, "sin buffer");
      return;
    }
    if (has_buf && !s->sync_acq) {
      wl_resource_post_error(s->sync_res, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_ACQUIRE_POINT,
                             "falta el punto de acquire");
      return;
    }
    if (has_buf && !s->sync_rel) {
      wl_resource_post_error(s->sync_res, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_RELEASE_POINT,
                             "falta el punto de release");
      return;
    }
    if (has_buf && s->sync_acq->handle == s->sync_rel->handle && s->sync_acq_pt >= s->sync_rel_pt) {
      wl_resource_post_error(s->sync_res, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_CONFLICTING_POINTS,
                             "acquire >= release en la misma timeline");
      return;
    }
    sx_acq = s->sync_acq; sx_apt = s->sync_acq_pt;
    sx_rel = s->sync_rel; sx_rpt = s->sync_rel_pt;
    s->sync_acq = s->sync_rel = NULL;
  }
  int old_dw = s->dw, old_dh = s->dh;
  int tree_member = s->sub || (xs && (tl || xs->is_popup));
  int ingested = 0;
  rc_t ingest_dmg = {0, 0, 0, 0};
  if (s->has_attach) {
    s->has_attach = 0;
    if (s->buffer) {
      if (sx_acq)
        sync_wait_point(sx_acq, sx_apt);
      struct wl_shm_buffer *shm = wl_shm_buffer_get(s->buffer);
      struct dmabuf_buf *db = dmabuf_buf_from(s->buffer);
      if (shm && tree_member) {
        wl_shm_buffer_begin_access(shm);
        ingest_dmg = surface_ingest(s, wl_shm_buffer_get_data(shm),
                                    wl_shm_buffer_get_width(shm),
                                    wl_shm_buffer_get_height(shm),
                                    wl_shm_buffer_get_stride(shm),
                                    wl_shm_buffer_get_format(shm) ==
                                        WL_SHM_FORMAT_ARGB8888);
        wl_shm_buffer_end_access(shm);
        ingested = 1;
      } else if (db && db->gpu && tree_member) {
        /* Fence implicito: solo se cuenta si la GPU del cliente aun escribia el
         * buffer (POLLIN del dmabuf). No se espera aqui: el import por EGL en la
         * misma GPU ya ordena la lectura tras la escritura, y esperar en el hilo
         * del compositor (hasta 50 ms por commit) hacia ir a tirones el mover y
         * escribir en las ventanas de Wine (Portege, 2026-12-04). */
        static int n_wait, n_same, n_rd;
        struct pollfd pf = {.fd = db->fd, .events = POLLIN};
        if (poll(&pf, 1, 0) == 0)
          n_wait++;
        int dmg_cli = s->dmg_x1 > s->dmg_x0 && s->dmg_y1 > s->dmg_y0;
        static uint64_t rd_ns;
        struct timespec r0, r1;
        clock_gettime(CLOCK_MONOTONIC, &r0);
        const uint8_t *px = gpuimp_read(&db->gh, db->fd, db->w, db->h, (uint32_t)db->stride,
                                        (uint32_t)db->offset, db->format, db->modifier);
        clock_gettime(CLOCK_MONOTONIC, &r1);
        rd_ns += (uint64_t)((r1.tv_sec - r0.tv_sec) * 1000000000ll + (r1.tv_nsec - r0.tv_nsec));
        if (px) {
          /* Diagnostico: el cliente dice que cambio algo y leemos lo mismo que
           * la vez anterior = lectura desfasada (cache del import o sin sync). */
          uint64_t hsh = 1469598103934665603ull;
          const uint64_t *q = (const uint64_t *)px;
          size_t nq = (size_t)db->w * db->h / 2;
          for (size_t i = 0; i < nq; i++)
            hsh = (hsh ^ q[i]) * 1099511628211ull;
          n_rd++;
          if (dmg_cli && s->has_content && hsh == s->gpu_hash && db->w == s->buf_w &&
              db->h == s->buf_h && n_same++ < 1)
            fprintf(stderr, "[aurora-wayland] gpuimp: lectura igual a la anterior con dano del cliente "
                            "(%dx%d, dano %d,%d-%d,%d)\n", db->w, db->h, s->dmg_x0, s->dmg_y0, s->dmg_x1,
                    s->dmg_y1);
          s->gpu_hash = hsh;
          ingest_dmg = surface_ingest(s, px, db->w, db->h, db->w * 4,
                                      db->format == DRM_FMT_ARGB8888);
          ingested = 1;
        }
        if (n_rd && n_rd % 300 == 0)
          fprintf(stderr, "[aurora-wayland] gpuimp: %d lecturas (media %.2f ms), %d con la GPU aun "
                          "escribiendo, %d iguales a la anterior\n", n_rd, rd_ns / 1e6 / n_rd, n_wait, n_same);
      } else if (db && tree_member && dmabuf_buf_map(db)) {
        /* Buffer LINEAR de la GPU: hay que esperar a que acabe de dibujarlo (fence
         * implicito del dma-buf, POLLIN) antes de leerlo con la CPU. Tope 20 ms. */
        static int n_lin, n_lwait;
        static uint64_t lin_ns, lin_wait_ns;
        struct timespec t0, t1, t2;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        if (*gpuimp_driver()) {
          struct pollfd pf = {.fd = db->fd, .events = POLLIN};
          if (poll(&pf, 1, 0) == 0) {
            n_lwait++;
            /* La GPU aun dibuja este buffer: se avisa YA al cliente (frame done) para que
             * prepare el siguiente mientras esperamos. Antes el aviso salia tras la espera
             * mas la rejilla de 16,7 ms: render y espera iban en serie (~30 fps). */
            struct wl_resource *fcb, *ftmp;
            uint32_t ft = now_ms();
            wl_resource_for_each_safe(fcb, ftmp, &s->frames) {
              wl_callback_send_done(fcb, ft);
              wl_resource_destroy(fcb);
            }
            wl_display_flush_clients(g_display);
            poll(&pf, 1, 40); /* si vence, se lee un fotograma a medias (artefactos) */
          }
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        ingest_dmg = surface_ingest(s, db->map + db->offset, db->w, db->h,
                                    db->stride, db->format == DRM_FMT_ARGB8888);
        ingested = 1;
        clock_gettime(CLOCK_MONOTONIC, &t2);
        lin_wait_ns += (uint64_t)((t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec));
        lin_ns += (uint64_t)((t2.tv_sec - t1.tv_sec) * 1000000000ll + (t2.tv_nsec - t1.tv_nsec));
        if (++n_lin % 300 == 0) {
          fprintf(stderr, "[aurora-wayland] directo: %d fotogramas, copia media %.2f ms, espera GPU "
                          "media %.2f ms (%d esperaron)\n", n_lin, lin_ns / 1e6 / n_lin,
                  lin_wait_ns / 1e6 / n_lin, n_lwait);
        }
      }
      if (db) {
        static int dbg_c;
        if (dbg_c++ < 30)
          fprintf(stderr, "[aurora-wayland] commit dmabuf %dx%d gpu=%d ingested=%d tree=%d\n", db->w,
                  db->h, db->gpu, ingested, tree_member);
      }
      // Ya copiamos el contenido: el cliente puede reutilizar el buffer.
      wl_buffer_send_release(s->buffer);
    } else if (s->has_content) {
      s->has_content = 0; /* attach(NULL): la superficie se desmapea */
      need_all = 1;
    }
  }
  if (sx_rel)
    sync_signal_point(sx_rel, sx_rpt);
  sync_tl_unref(sx_acq);
  sync_tl_unref(sx_rel);
  surface_calc_size(s);
  if (s->dw != old_dw || s->dh != old_dh)
    need_all = 1;

  rc_t area = {0, 0, old_dw > s->dw ? old_dw : s->dw,
               old_dh > s->dh ? old_dh : s->dh};
  rc_t dmg = {0, 0, 0, 0};
  if (need_all || s->stack_dirty)
    dmg = area;
  else if (ingested)
    dmg = surface_is_plain(s) ? ingest_dmg : area;
  s->stack_dirty = 0;

  // Posiciones pendientes y dano diferido de las subsuperficies (modo sync).
  struct subsurf *n;
  wl_list_for_each(n, &s->stack, link) {
    if (n == &s->self)
      continue;
    struct surface *cs = n->surface;
    if (n->pos_pending) {
      n->pos_pending = 0;
      if (cs && cs->has_content)
        rc_union(&dmg, rc_move((rc_t){0, 0, cs->dw, cs->dh}, n->x, n->y));
      n->x = n->px;
      n->y = n->py;
      if (cs && cs->has_content)
        rc_union(&dmg, rc_move((rc_t){0, 0, cs->dw, cs->dh}, n->x, n->y));
    }
    if (!rc_empty(n->pdmg)) {
      rc_union(&dmg, rc_move(n->pdmg, n->x, n->y));
      n->pdmg = (rc_t){0, 0, 0, 0};
    }
  }
  if (!rc_empty(dmg))
    surface_damage_up(s, dmg);
  s->dmg_x0 = s->dmg_y0 = s->dmg_x1 = s->dmg_y1 = 0;

  // Frame callbacks y feedback de presentacion: como en un vsync a 60 Hz, no al
  // instante (un cliente que anima y repinta al recibir el frame saturaria la
  // CPU en un bucle commit -> frame -> commit sin fin).
  if (!s->fq && (!wl_list_empty(&s->frames) || !wl_list_empty(&s->pfb))) {
    int was_empty = wl_list_empty(&g_frame_q);
    s->fq = 1;
    {
      struct timespec tq;
      clock_gettime(CLOCK_MONOTONIC, &tq);
      s->fq_us = (uint64_t)tq.tv_sec * 1000000ull + tq.tv_nsec / 1000;
    }
    wl_list_insert(g_frame_q.prev, &s->flink);
    /* Rejilla fija de ~60 Hz: el siguiente tick cae en el siguiente multiplo de 16.67 ms y no
     * "16 ms despues del commit" (eso sumaba la latencia del cliente y dejaba el ritmo en ~55). */
    if (g_frame_timer && was_empty) {
      struct timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts);
      uint64_t us = (uint64_t)ts.tv_sec * 1000000ull + ts.tv_nsec / 1000;
      uint64_t period = 16667, next = (us / period + 1) * period;
      int delay = (int)((next - us + 999) / 1000);
      wl_event_source_timer_update(g_frame_timer, delay < 1 ? 1 : delay);
    }
  }
}

static int frame_tick(void *data) {
  (void)data;
  struct surface *s, *tmp;
  wl_list_for_each_safe(s, tmp, &g_frame_q, flink) {
    wl_list_remove(&s->flink);
    s->fq = 0;
    {
      /* Diagnostico: cada ~2 s, cuantos frame callbacks se entregan por segundo y
       * cuanto esperaron desde el commit (aurora-diag-lag busca "frame-cb"). */
      static uint64_t w0, n, sum, mx;
      struct timespec tn;
      clock_gettime(CLOCK_MONOTONIC, &tn);
      uint64_t nu = (uint64_t)tn.tv_sec * 1000000ull + tn.tv_nsec / 1000;
      uint64_t lat = nu > s->fq_us ? nu - s->fq_us : 0;
      if (!w0)
        w0 = nu;
      n++;
      sum += lat;
      if (lat > mx)
        mx = lat;
      if (nu - w0 >= 2000000ull) {
        fprintf(stderr, "[aurora-wayland] frame-cb: %.1f/s, espera media %.1f ms, max %.1f ms\n",
                n * 1e6 / (double)(nu - w0), sum / 1000.0 / (double)n, mx / 1000.0);
        w0 = nu;
        n = sum = mx = 0;
      }
    }
    surface_send_presented(s);
    uint32_t t = now_ms();
    struct wl_resource *cb, *ctmp;
    wl_resource_for_each_safe(cb, ctmp, &s->frames) {
      wl_callback_send_done(cb, t);
      wl_resource_destroy(cb);
    }
  }
  wl_display_flush_clients(g_display);
  return 0;
}

static const struct wl_surface_interface surface_impl = {
    .destroy = surface_destroy_req,
    .attach = surface_attach,
    .damage = surface_damage,
    .frame = surface_frame,
    .set_opaque_region = surface_noop_region,
    .set_input_region = surface_set_input_region,
    .commit = surface_commit,
    .set_buffer_transform = surface_set_transform,
    .set_buffer_scale = surface_set_scale,
    .damage_buffer = surface_damage_buffer,
    .offset = surface_offset,
};

static void surface_resource_destroy(struct wl_resource *r) {
  struct surface *s = wl_resource_get_user_data(r);
  if (s->sync_res) { /* el objeto de explicit sync sobrevive sin superficie */
    wl_resource_set_user_data(s->sync_res, NULL);
    sync_tl_unref(s->sync_acq);
    sync_tl_unref(s->sync_rel);
    s->sync_acq = s->sync_rel = NULL;
    s->sync_res = NULL;
  }
  if (s->fq) {
    wl_list_remove(&s->flink);
    s->fq = 0;
  }
  if (g_ptr_surf == s)
    g_ptr_surf = NULL;
  // Si era una subsuperficie, desaparece de su padre.
  if (s->sub) {
    struct surface *p = s->sub->parent;
    rc_t d = rc_move((rc_t){0, 0, s->dw, s->dh}, s->sub->x, s->sub->y);
    s->sub->surface = NULL;
    sub_unlink(s->sub);
    s->sub = NULL;
    if (p && !rc_empty(d))
      surface_damage_up(p, d);
  }
  // Sus hijas quedan huerfanas (los objetos wl_subsurface siguen existiendo).
  struct subsurf *n, *tmpn;
  wl_list_for_each_safe(n, tmpn, &s->stack, link) {
    if (n == &s->self)
      continue;
    wl_list_remove(&n->link);
    wl_list_init(&n->link);
    n->parent = NULL;
  }
  if (s->vp)
    wl_resource_set_user_data(s->vp, NULL);
  {
    struct wl_resource *fb, *ftmp;
    wl_resource_for_each_safe(fb, ftmp, &s->pfb) {
      wp_presentation_feedback_send_discarded(fb);
      wl_resource_destroy(fb);
    }
  }
  surface_clear_buffer(s);
  struct wl_resource *cb, *tmp;
  wl_resource_for_each_safe(cb, tmp, &s->frames) wl_resource_destroy(cb);
  if (s->xs)
    s->xs->surface = NULL;
  free(s->scratch);
  free(s->canvas);
  free(s->in_reg);
  free(s);
}

static void comp_create_surface(struct wl_client *c, struct wl_resource *r,
                                uint32_t id) {
  struct surface *s = calloc(1, sizeof(*s));
  if (!s) {
    wl_client_post_no_memory(c);
    return;
  }
  s->res = wl_resource_create(c, &wl_surface_interface,
                              wl_resource_get_version(r), id);
  if (!s->res) {
    free(s);
    wl_client_post_no_memory(c);
    return;
  }
  wl_list_init(&s->frames);
  wl_list_init(&s->pfb);
  wl_list_init(&s->buffer_destroy.link);
  wl_list_init(&s->stack);
  s->self.surface = s;
  wl_list_insert(&s->stack, &s->self.link);
  s->scale = s->pend_scale = 1;
  s->vp_dst_w = s->vp_dst_h = s->pvp_dst_w = s->pvp_dst_h = -1;
  wl_resource_set_implementation(s->res, &surface_impl, s,
                                 surface_resource_destroy);
  // Xwayland avisa del WL_SURFACE_ID por el socket X11, que puede llegar antes
  // que la creacion de la superficie por el socket Wayland: reintentar.
  xwin_bind_pending(c);
}
static void comp_create_region(struct wl_client *c, struct wl_resource *r,
                               uint32_t id) {
  struct wl_resource *reg = wl_resource_create(c, &wl_region_interface,
                                               wl_resource_get_version(r), id);
  if (!reg) {
    wl_client_post_no_memory(c);
    return;
  }
  struct region *rg = calloc(1, sizeof(*rg));
  if (!rg) {
    wl_resource_destroy(reg);
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(reg, &region_impl, rg, region_resource_destroy);
}
static const struct wl_compositor_interface comp_impl = {
    .create_surface = comp_create_surface,
    .create_region = comp_create_region,
};
static void comp_bind(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
  (void)d;
  struct wl_resource *r = wl_resource_create(c, &wl_compositor_interface, v, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &comp_impl, NULL, NULL);
}

// ---------------------------------------------------------------------------
// wl_subcompositor: las subsuperficies se componen dentro de la ventana de su
// superficie raiz (ver "Arbol de superficies"). Posicion y orden se aplican en
// el commit del padre; en modo sync el contenido tambien.
// ---------------------------------------------------------------------------
static void sub_set_position(struct wl_client *c, struct wl_resource *r,
                             int32_t x, int32_t y) {
  (void)c;
  struct subsurf *sb = wl_resource_get_user_data(r);
  sb->px = x;
  sb->py = y;
  sb->pos_pending = 1;
}
// Nodo de la pila de `sb->parent` que corresponde a la superficie `sibres`.
static struct subsurf *sub_sibling(struct subsurf *sb, struct wl_resource *sibres) {
  struct surface *sib = wl_resource_get_user_data(sibres);
  if (!sb->parent || !sib)
    return NULL;
  if (sib == sb->parent)
    return &sib->self;
  if (sib->sub && sib->sub->parent == sb->parent && sib->sub != sb)
    return sib->sub;
  return NULL;
}
static void sub_place_above(struct wl_client *c, struct wl_resource *r,
                            struct wl_resource *sibres) {
  (void)c;
  struct subsurf *sb = wl_resource_get_user_data(r);
  struct subsurf *sib = sub_sibling(sb, sibres);
  if (!sib) {
    wl_resource_post_error(r, WL_SUBSURFACE_ERROR_BAD_SURFACE,
                           "place_above: no es hermana ni padre");
    return;
  }
  wl_list_remove(&sb->link);
  wl_list_insert(&sib->link, &sb->link);
  sb->parent->stack_dirty = 1;
}
static void sub_place_below(struct wl_client *c, struct wl_resource *r,
                            struct wl_resource *sibres) {
  (void)c;
  struct subsurf *sb = wl_resource_get_user_data(r);
  struct subsurf *sib = sub_sibling(sb, sibres);
  if (!sib) {
    wl_resource_post_error(r, WL_SUBSURFACE_ERROR_BAD_SURFACE,
                           "place_below: no es hermana ni padre");
    return;
  }
  wl_list_remove(&sb->link);
  wl_list_insert(sib->link.prev, &sb->link);
  sb->parent->stack_dirty = 1;
}
static void sub_set_sync(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  ((struct subsurf *)wl_resource_get_user_data(r))->sync = 1;
}
static void sub_set_desync(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  struct subsurf *sb = wl_resource_get_user_data(r);
  sb->sync = 0;
  // El estado retenido pasa a ser efectivo.
  if (sb->surface && sb->parent && !rc_empty(sb->pdmg)) {
    rc_t d = sb->pdmg;
    sb->pdmg = (rc_t){0, 0, 0, 0};
    surface_damage_up(sb->surface, d);
  }
}
static const struct wl_subsurface_interface subsurface_impl = {
    .destroy = noop_destroy,
    .set_position = sub_set_position,
    .place_above = sub_place_above,
    .place_below = sub_place_below,
    .set_sync = sub_set_sync,
    .set_desync = sub_set_desync,
};
static void subsurface_resource_destroy(struct wl_resource *r) {
  struct subsurf *sb = wl_resource_get_user_data(r);
  struct surface *cs = sb->surface, *p = sb->parent;
  rc_t d = {0, 0, 0, 0};
  if (cs && p && cs->has_content)
    d = rc_move((rc_t){0, 0, cs->dw, cs->dh}, sb->x, sb->y);
  sub_unlink(sb);
  if (cs)
    cs->sub = NULL;
  if (p && !rc_empty(d))
    surface_damage_up(p, d);
  free(sb);
}
static void subc_get_subsurface(struct wl_client *c, struct wl_resource *r,
                                uint32_t id, struct wl_resource *surf,
                                struct wl_resource *parent) {
  struct surface *cs = wl_resource_get_user_data(surf);
  struct surface *ps = wl_resource_get_user_data(parent);
  if (cs == ps || cs->sub || cs->xs) {
    wl_resource_post_error(r, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                           "la superficie ya tiene rol o es su propio padre");
    return;
  }
  for (struct surface *a = ps; a; a = a->sub ? a->sub->parent : NULL)
    if (a == cs) {
      wl_resource_post_error(r, WL_SUBCOMPOSITOR_ERROR_BAD_PARENT,
                             "ciclo de subsuperficies");
      return;
    }
  struct subsurf *sb = calloc(1, sizeof(*sb));
  if (!sb) {
    wl_client_post_no_memory(c);
    return;
  }
  sb->res = wl_resource_create(c, &wl_subsurface_interface,
                               wl_resource_get_version(r), id);
  if (!sb->res) {
    free(sb);
    wl_client_post_no_memory(c);
    return;
  }
  sb->surface = cs;
  sb->parent = ps;
  sb->sync = 1; /* por defecto una subsuperficie nace en modo sync */
  wl_list_insert(ps->stack.prev, &sb->link); /* encima de las demas */
  cs->sub = sb;
  wl_resource_set_implementation(sb->res, &subsurface_impl, sb,
                                 subsurface_resource_destroy);
}
static const struct wl_subcompositor_interface subc_impl = {
    .destroy = noop_destroy,
    .get_subsurface = subc_get_subsurface,
};
static void subc_bind(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
  (void)d;
  struct wl_resource *r =
      wl_resource_create(c, &wl_subcompositor_interface, v, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &subc_impl, NULL, NULL);
}

// ---------------------------------------------------------------------------
// wl_output
// ---------------------------------------------------------------------------
static void output_release(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  wl_resource_destroy(r);
}
static const struct wl_output_interface output_impl = {.release = output_release};
static void output_bind(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
  (void)d;
  struct wl_resource *r = wl_resource_create(c, &wl_output_interface, v, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &output_impl, NULL, NULL);
  wl_output_send_geometry(r, 0, 0, 340, 210, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                          "Aurora", "Display", WL_OUTPUT_TRANSFORM_NORMAL);
  wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                      OUT_W, OUT_H, 60000);
  if (v >= 2) {
    wl_output_send_scale(r, 1);
    wl_output_send_done(r);
  }
}

// ---------------------------------------------------------------------------
// wl_seat: puntero y teclado
// ---------------------------------------------------------------------------
static void kbd_focus_set(struct toplevel *tl);

static void send_modifiers_to(struct wl_client *client) {
  uint32_t dep = xkb_state_serialize_mods(g_xkb_state, XKB_STATE_MODS_DEPRESSED);
  uint32_t lat = xkb_state_serialize_mods(g_xkb_state, XKB_STATE_MODS_LATCHED);
  uint32_t lck = xkb_state_serialize_mods(g_xkb_state, XKB_STATE_MODS_LOCKED);
  uint32_t grp = xkb_state_serialize_layout(g_xkb_state, XKB_STATE_LAYOUT_EFFECTIVE);
  uint32_t serial = wl_display_next_serial(g_display);
  struct seat_res *k;
  wl_list_for_each(k, &g_keyboards, link) {
    if (wl_resource_get_client(k->res) == client)
      wl_keyboard_send_modifiers(k->res, serial, dep, lat, lck, grp);
  }
}

static void kbd_focus_set(struct toplevel *tl) {
  if (g_debug)
    fprintf(stderr, "[aurora-wayland] kbd focus -> %s (kbds=%d)\n",
            tl ? tl->title : "(nadie)", wl_list_length(&g_keyboards));
  if (tl == g_kbd_focus)
    return;
  if (g_kbd_focus) {
    struct wl_client *oc = g_kbd_focus->client;
    struct wl_resource *surf = g_kbd_focus->xs->surface ? g_kbd_focus->xs->surface->res : NULL;
    uint32_t serial = wl_display_next_serial(g_display);
    struct seat_res *k;
    if (surf)
      wl_list_for_each(k, &g_keyboards, link)
        if (wl_resource_get_client(k->res) == oc)
          wl_keyboard_send_leave(k->res, serial, surf);
    g_kbd_focus->activated = 0;
    toplevel_send_configure(g_kbd_focus, g_kbd_focus->xs->cw, g_kbd_focus->xs->ch);
  }
  g_kbd_focus = tl;
  if (!tl)
    return;
  if (tl->is_x)
    xwm_raise(tl);
  struct wl_client *nc = tl->client;
  struct wl_resource *surf = tl->xs->surface ? tl->xs->surface->res : NULL;
  tl->activated = 1;
  toplevel_send_configure(tl, tl->xs->cw, tl->xs->ch);
  native_clip_poll(); /* copiar en el Terminal y cambiar de ventana en <100 ms */
  selection_send_to(nc); /* el protocolo la quiere antes que el enter */
  if (surf) {
    uint32_t serial = wl_display_next_serial(g_display);
    struct wl_array keys;
    wl_array_init(&keys);
    struct seat_res *k;
    wl_list_for_each(k, &g_keyboards, link)
      if (wl_resource_get_client(k->res) == nc)
        wl_keyboard_send_enter(k->res, serial, surf, &keys);
    wl_array_release(&keys);
    send_modifiers_to(nc);
  }
  // Después del enter, como wlroots y Mutter: GTK descarta la selección primaria
  // que le llega sin tener todavía el foco del teclado.
  primary_send_to(nc);
}

// El cursor visible es siempre uno de Aurora (cursor_shape_t del compositor).
// Las imagenes que mande el cliente (wl_pointer.set_cursor con superficie, o
// sin ella para ocultarlo) nunca se muestran: se descartan y queda la flecha.
// La forma solo puede pedirse con wp_cursor_shape_v1 (cursor_shape_apply).
// Se fija en la ventana bajo el puntero de ese cliente; el compositor la usa
// solo sobre el area de cliente (bordes y barra de titulo siguen siendo suyos).
static void cursor_shape_apply(struct wl_client *c, int shape) {
  if (g_ptr_focus && g_ptr_focus->win_id >= 0 &&
      xs_client(g_ptr_focus) == c)
    win_set_cursor(g_ptr_focus->win_id, shape);
}
static void ptr_set_cursor(struct wl_client *c, struct wl_resource *r,
                           uint32_t serial, struct wl_resource *surf,
                           int32_t hx, int32_t hy) {
  (void)r; (void)serial; (void)surf; (void)hx; (void)hy;
  cursor_shape_apply(c, AUR_CURSOR_ARROW);
}
static const struct wl_pointer_interface pointer_impl = {
    .set_cursor = ptr_set_cursor,
    .release = noop_destroy,
};
static const struct wl_keyboard_interface keyboard_impl = {
    .release = noop_destroy,
};
static void seat_get_pointer(struct wl_client *c, struct wl_resource *r,
                             uint32_t id) {
  struct wl_resource *p = wl_resource_create(c, &wl_pointer_interface,
                                             wl_resource_get_version(r), id);
  if (!p) {
    wl_client_post_no_memory(c);
    return;
  }
  struct seat_res *s = seat_res_add(&g_pointers, p);
  wl_resource_set_implementation(p, &pointer_impl, s, seat_res_destroy);
}
static void seat_get_keyboard(struct wl_client *c, struct wl_resource *r,
                              uint32_t id) {
  struct wl_resource *k = wl_resource_create(c, &wl_keyboard_interface,
                                             wl_resource_get_version(r), id);
  if (!k) {
    wl_client_post_no_memory(c);
    return;
  }
  struct seat_res *s = seat_res_add(&g_keyboards, k);
  wl_resource_set_implementation(k, &keyboard_impl, s, seat_res_destroy);
  if (g_keymap_fd >= 0)
    wl_keyboard_send_keymap(k, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, g_keymap_fd,
                            (uint32_t)g_keymap_size);
  if (wl_resource_get_version(k) >= 4)
    wl_keyboard_send_repeat_info(k, 25, 600);
  // Si ya habia foco en la ventana de este cliente, entra ahora tambien.
  if (g_kbd_focus && g_kbd_focus->client == c &&
      g_kbd_focus->xs->surface) {
    struct wl_array keys;
    wl_array_init(&keys);
    wl_keyboard_send_enter(k, wl_display_next_serial(g_display),
                           g_kbd_focus->xs->surface->res, &keys);
    wl_array_release(&keys);
    send_modifiers_to(c);
  }
}
static void seat_get_touch(struct wl_client *c, struct wl_resource *r,
                           uint32_t id) {
  (void)c; (void)r; (void)id;
  wl_resource_post_error(r, WL_SEAT_ERROR_MISSING_CAPABILITY, "sin touch");
}
static const struct wl_seat_interface seat_impl = {
    .get_pointer = seat_get_pointer,
    .get_keyboard = seat_get_keyboard,
    .get_touch = seat_get_touch,
    .release = noop_destroy,
};
static void seat_bind(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
  (void)d;
  struct wl_resource *r = wl_resource_create(c, &wl_seat_interface, v, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &seat_impl, NULL, NULL);
  wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_POINTER |
                                   WL_SEAT_CAPABILITY_KEYBOARD);
  if (v >= 2)
    wl_seat_send_name(r, "seat0");
}

// ---------------------------------------------------------------------------
// xdg-shell
// ---------------------------------------------------------------------------
struct positioner {
  int w, h;
  int ax, ay, aw, ah; /* anchor rect */
  int offx, offy;
  uint32_t anchor, gravity;
};
static void pos_destroy(struct wl_client *c, struct wl_resource *r) { noop_destroy(c, r); }
// Posicion del popup respecto a la geometria del padre (xdg_positioner).
static void popup_place(const struct positioner *p, int *x, int *y) {
  int ax, ay;
  switch (p->anchor) {
  case XDG_POSITIONER_ANCHOR_TOP_LEFT: case XDG_POSITIONER_ANCHOR_LEFT:
  case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT: ax = p->ax; break;
  case XDG_POSITIONER_ANCHOR_TOP_RIGHT: case XDG_POSITIONER_ANCHOR_RIGHT:
  case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT: ax = p->ax + p->aw; break;
  default: ax = p->ax + p->aw / 2; break;
  }
  switch (p->anchor) {
  case XDG_POSITIONER_ANCHOR_TOP_LEFT: case XDG_POSITIONER_ANCHOR_TOP:
  case XDG_POSITIONER_ANCHOR_TOP_RIGHT: ay = p->ay; break;
  case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT: case XDG_POSITIONER_ANCHOR_BOTTOM:
  case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT: ay = p->ay + p->ah; break;
  default: ay = p->ay + p->ah / 2; break;
  }
  int gx, gy;
  switch (p->gravity) {
  case XDG_POSITIONER_GRAVITY_TOP_LEFT: case XDG_POSITIONER_GRAVITY_LEFT:
  case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT: gx = ax - p->w; break;
  case XDG_POSITIONER_GRAVITY_TOP_RIGHT: case XDG_POSITIONER_GRAVITY_RIGHT:
  case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT: gx = ax; break;
  default: gx = ax - p->w / 2; break;
  }
  switch (p->gravity) {
  case XDG_POSITIONER_GRAVITY_TOP_LEFT: case XDG_POSITIONER_GRAVITY_TOP:
  case XDG_POSITIONER_GRAVITY_TOP_RIGHT: gy = ay - p->h; break;
  case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT: case XDG_POSITIONER_GRAVITY_BOTTOM:
  case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT: gy = ay; break;
  default: gy = ay - p->h / 2; break;
  }
  *x = gx + p->offx;
  *y = gy + p->offy;
}
static void pos_set_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {
  (void)c; struct positioner *p = wl_resource_get_user_data(r); p->w = w; p->h = h;
}
static void pos_set_anchor_rect(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
  (void)c; struct positioner *p = wl_resource_get_user_data(r);
  p->ax = x; p->ay = y; p->aw = w; p->ah = h;
}
static void pos_set_anchor(struct wl_client *c, struct wl_resource *r, uint32_t a) {
  (void)c; ((struct positioner *)wl_resource_get_user_data(r))->anchor = a;
}
static void pos_set_gravity(struct wl_client *c, struct wl_resource *r, uint32_t g) {
  (void)c; ((struct positioner *)wl_resource_get_user_data(r))->gravity = g;
}
static void pos_set_constraint(struct wl_client *c, struct wl_resource *r, uint32_t a) {
  (void)c; (void)r; (void)a;
}
static void pos_set_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y) {
  (void)c; struct positioner *p = wl_resource_get_user_data(r); p->offx = x; p->offy = y;
}
static void pos_set_reactive(struct wl_client *c, struct wl_resource *r) { (void)c; (void)r; }
static void pos_set_parent_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {
  (void)c; (void)r; (void)w; (void)h;
}
static void pos_set_parent_configure(struct wl_client *c, struct wl_resource *r, uint32_t s) {
  (void)c; (void)r; (void)s;
}
static const struct xdg_positioner_interface positioner_impl = {
    .destroy = pos_destroy,
    .set_size = pos_set_size,
    .set_anchor_rect = pos_set_anchor_rect,
    .set_anchor = pos_set_anchor,
    .set_gravity = pos_set_gravity,
    .set_constraint_adjustment = pos_set_constraint,
    .set_offset = pos_set_offset,
    .set_reactive = pos_set_reactive,
    .set_parent_size = pos_set_parent_size,
    .set_parent_configure = pos_set_parent_configure,
};
static void pos_resource_destroy(struct wl_resource *r) {
  free(wl_resource_get_user_data(r));
}

// xdg_toplevel
static void tl_set_title(struct wl_client *c, struct wl_resource *r, const char *t) {
  (void)c;
  struct toplevel *tl = wl_resource_get_user_data(r);
  snprintf(tl->title, sizeof(tl->title), "%s", t);
  if (tl->xs && tl->xs->win_id >= 0)
    win_set_title(tl->xs->win_id, tl->title);
}
static void tl_set_app_id(struct wl_client *c, struct wl_resource *r, const char *t) {
  (void)c;
  struct toplevel *tl = wl_resource_get_user_data(r);
  snprintf(tl->app_id, sizeof(tl->app_id), "%s", t);
  if (tl->xs && tl->xs->win_id >= 0)
    win_set_app_id(tl->xs->win_id, tl->app_id);
}
static void tl_set_parent(struct wl_client *c, struct wl_resource *r, struct wl_resource *p) {
  (void)c;
  struct toplevel *tl = wl_resource_get_user_data(r);
  tl_set_parent_modal(tl, p ? wl_resource_get_user_data(p) : NULL, tl->modal);
}

// xdg_dialog_v1 (GTK4, Qt 6): el cliente dice cuando un dialogo es modal.
static void dlg_destroy_req(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  wl_resource_destroy(r);
}
static void dlg_set_modal(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  struct toplevel *tl = wl_resource_get_user_data(r);
  if (tl)
    tl_set_parent_modal(tl, tl->parent, 1);
}
static void dlg_unset_modal(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  struct toplevel *tl = wl_resource_get_user_data(r);
  if (tl)
    tl_set_parent_modal(tl, tl->parent, 0);
}
static void dlg_resource_destroy(struct wl_resource *r) {
  struct toplevel *tl = wl_resource_get_user_data(r);
  if (tl) {
    tl->dialog_res = NULL;
    tl_set_parent_modal(tl, tl->parent, 0);
  }
}
static const struct xdg_dialog_v1_interface dlg_impl = {
    .destroy = dlg_destroy_req,
    .set_modal = dlg_set_modal,
    .unset_modal = dlg_unset_modal,
};
static void dlgm_get(struct wl_client *c, struct wl_resource *m, uint32_t id,
                     struct wl_resource *top) {
  struct toplevel *tl = wl_resource_get_user_data(top);
  if (tl->dialog_res) {
    wl_resource_post_error(m, XDG_WM_DIALOG_V1_ERROR_ALREADY_USED,
                           "el toplevel ya tiene un xdg_dialog_v1");
    return;
  }
  struct wl_resource *r = wl_resource_create(c, &xdg_dialog_v1_interface, 1, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &dlg_impl, tl, dlg_resource_destroy);
  tl->dialog_res = r;
}
static const struct xdg_wm_dialog_v1_interface dlgm_impl = {
    .destroy = dlg_destroy_req,
    .get_xdg_dialog = dlgm_get,
};
static void dlgm_bind(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
  (void)data; (void)ver;
  struct wl_resource *r = wl_resource_create(c, &xdg_wm_dialog_v1_interface, 1, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &dlgm_impl, NULL, NULL);
}

// xdg-foreign (v1: GTK3; v2: GTK4, Qt, Chromium): una app da permiso para que otro
// proceso cuelgue un dialogo de su ventana. El selector de archivos de Aurora es
// otro programa: con esto sale encima de la app que lo pide y la bloquea. El
// "handle" es "aurora:<id de ventana>"; lo entienden `selector` y aurora-portal.
struct foreign {
  struct wl_resource *res;
  struct xsurf *xs;
  struct wl_list link; /* g_exports */
  int v2, sent;
  struct wl_listener gone; /* la superficie exportada se destruye */
};
static struct wl_list g_exports;

static void foreign_send(struct foreign *f) {
  char h[32];
  if (f->sent || !f->xs || f->xs->win_id < 0)
    return;
  f->sent = 1;
  win_set_state(f->xs->win_id, WINSRV_STATE_EXPORT);
  snprintf(h, sizeof(h), "aurora:%d", f->xs->win_id);
  if (f->v2)
    zxdg_exported_v2_send_handle(f->res, h);
  else
    zxdg_exported_v1_send_handle(f->res, h);
}
// La ventana acaba de crearse: a quien pidio el handle antes ya se le puede dar.
static void foreign_mapped(struct xsurf *xs) {
  struct foreign *f;
  wl_list_for_each(f, &g_exports, link)
    if (f->xs == xs)
      foreign_send(f);
}
static void foreign_gone(struct wl_listener *l, void *data) {
  (void)data;
  struct foreign *f = wl_container_of(l, f, gone);
  f->xs = NULL;
  wl_list_remove(&l->link);
  wl_list_init(&l->link);
}
static void foreign_free(struct wl_resource *r) {
  struct foreign *f = wl_resource_get_user_data(r);
  wl_list_remove(&f->gone.link);
  wl_list_remove(&f->link);
  free(f);
}
static void foreign_export(struct wl_client *c, struct wl_resource *m, uint32_t id,
                           struct wl_resource *surf, int v2) {
  static const struct zxdg_exported_v1_interface i1 = {.destroy = noop_destroy};
  static const struct zxdg_exported_v2_interface i2 = {.destroy = noop_destroy};
  struct surface *s = wl_resource_get_user_data(surf);
  struct foreign *f = calloc(1, sizeof(*f));
  struct wl_resource *r = f ? wl_resource_create(c, v2 ? &zxdg_exported_v2_interface
                                                       : &zxdg_exported_v1_interface,
                                                 wl_resource_get_version(m), id)
                            : NULL;
  if (!r) {
    free(f);
    wl_client_post_no_memory(c);
    return;
  }
  f->res = r;
  f->v2 = v2;
  f->xs = s->xs;
  f->gone.notify = foreign_gone;
  if (f->xs && f->xs->res)
    wl_resource_add_destroy_listener(f->xs->res, &f->gone);
  else
    wl_list_init(&f->gone.link);
  wl_list_insert(&g_exports, &f->link);
  wl_resource_set_implementation(r, v2 ? (const void *)&i2 : (const void *)&i1, f, foreign_free);
  foreign_send(f);
}
static void foreign_export1(struct wl_client *c, struct wl_resource *m, uint32_t id, struct wl_resource *s) {
  foreign_export(c, m, id, s, 0);
}
static void foreign_export2(struct wl_client *c, struct wl_resource *m, uint32_t id, struct wl_resource *s) {
  foreign_export(c, m, id, s, 1);
}
// Importar: los portales de GTK/KDE que el usuario instale cuelgan asi lo suyo.
static void foreign_set_parent(struct wl_client *c, struct wl_resource *r, struct wl_resource *surf) {
  (void)c;
  struct surface *s = wl_resource_get_user_data(surf);
  int id = (int)(intptr_t)wl_resource_get_user_data(r);
  struct toplevel *o, *p = NULL;
  wl_list_for_each(o, &g_toplevels, link)
    if (o->xs && o->xs->win_id == id)
      p = o;
  if (p && s->xs && s->xs->tl)
    tl_set_parent_modal(s->xs->tl, p, 1);
}
static void foreign_import(struct wl_client *c, struct wl_resource *m, uint32_t id,
                           const char *handle, int v2) {
  static const struct zxdg_imported_v1_interface i1 = {.destroy = noop_destroy,
                                                       .set_parent_of = foreign_set_parent};
  static const struct zxdg_imported_v2_interface i2 = {.destroy = noop_destroy,
                                                       .set_parent_of = foreign_set_parent};
  int win = -1;
  sscanf(handle, "aurora:%d", &win);
  struct wl_resource *r = wl_resource_create(c, v2 ? &zxdg_imported_v2_interface
                                                   : &zxdg_imported_v1_interface,
                                             wl_resource_get_version(m), id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, v2 ? (const void *)&i2 : (const void *)&i1,
                                 (void *)(intptr_t)win, NULL);
}
static void foreign_import1(struct wl_client *c, struct wl_resource *m, uint32_t id, const char *h) {
  foreign_import(c, m, id, h, 0);
}
static void foreign_import2(struct wl_client *c, struct wl_resource *m, uint32_t id, const char *h) {
  foreign_import(c, m, id, h, 1);
}
static void foreign_bind(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
  static const struct zxdg_exporter_v1_interface e1 = {.destroy = noop_destroy, .export = foreign_export1};
  static const struct zxdg_exporter_v2_interface e2 = {.destroy = noop_destroy,
                                                       .export_toplevel = foreign_export2};
  static const struct zxdg_importer_v1_interface i1 = {.destroy = noop_destroy, .import = foreign_import1};
  static const struct zxdg_importer_v2_interface i2 = {.destroy = noop_destroy,
                                                       .import_toplevel = foreign_import2};
  static const void *const impl[4] = {&e1, &e2, &i1, &i2};
  static const struct wl_interface *const ifc[4] = {
      &zxdg_exporter_v1_interface, &zxdg_exporter_v2_interface, &zxdg_importer_v1_interface,
      &zxdg_importer_v2_interface};
  int k = (int)(intptr_t)data;
  struct wl_resource *r = wl_resource_create(c, ifc[k], (int)ver, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, impl[k], NULL, NULL);
}

static void tl_show_menu(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat, uint32_t serial, int32_t x, int32_t y) {
  (void)c; (void)r; (void)seat; (void)serial; (void)x; (void)y;
}
// El cliente pide mover/redimensionar su ventana (arrastre de su propia barra o
// borde). Aurora lo hace con su arrastre nativo, solo si el boton sigue pulsado.
static void tl_move(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat, uint32_t serial) {
  (void)c; (void)seat; (void)serial;
  struct toplevel *tl = wl_resource_get_user_data(r);
  if (tl->xs && tl->xs->win_id >= 0)
    win_begin_grab(tl->xs->win_id, 0);
}
static void tl_resize(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat, uint32_t serial, uint32_t edges) {
  (void)c; (void)seat; (void)serial;
  struct toplevel *tl = wl_resource_get_user_data(r);
  // xdg: top=1 bottom=2 left=4 right=8; compositor: right=1 bottom=2 left=4 top=8
  int e = 0;
  if (edges & XDG_TOPLEVEL_RESIZE_EDGE_TOP) e |= 8;
  if (edges & XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM) e |= 2;
  if (edges & XDG_TOPLEVEL_RESIZE_EDGE_LEFT) e |= 4;
  if (edges & XDG_TOPLEVEL_RESIZE_EDGE_RIGHT) e |= 1;
  if (e && tl->xs && tl->xs->win_id >= 0)
    win_begin_grab(tl->xs->win_id, e);
}
static void tl_set_min_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {
  (void)c;
  struct toplevel *tl = wl_resource_get_user_data(r);
  tl->min_w = w; tl->min_h = h;
  tl_push_min(tl);
  // Si la ventana ya existe y es mas pequena que el minimo del cliente, se
  // agranda (la geometria de ventana excluye las sombras CSD; el recorte de
  // marcos se suma tambien).
  struct xsurf *xs = tl->xs;
  if (xs && xs->win_id >= 0 && !xs->is_popup && w > 0 && h > 0) {
    int mw = w, mh = h;
    if (tl->inset_state == 1) {
      mw -= tl->in_l + tl->in_r;
      mh -= tl->in_t + tl->in_b;
    }
    if (mw > xs->cw || mh > xs->ch) {
      int nw = mw > xs->cw ? mw : xs->cw, nh = mh > xs->ch ? mh : xs->ch;
      if (!NO_SCREEN && nw > AREA_W) nw = AREA_W;
      if (!NO_SCREEN && nh > AREA_H) nh = AREA_H;
      if (xs->fit <= 0 && (nw != xs->cw || nh != xs->ch))
        win_request_resize(xs->win_id, nw, nh + TITLEBAR_H);
    }
  }
}
static void tl_set_max_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {
  (void)c;
  struct toplevel *tl = wl_resource_get_user_data(r);
  tl->max_w = w; tl->max_h = h;
}
static void tl_set_maximized(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  struct toplevel *tl = wl_resource_get_user_data(r);
  fprintf(stderr, "[aurora-wayland] set_maximized win=%d\n",
          tl->xs ? tl->xs->win_id : -2);
  if (tl->xs && tl->xs->win_id >= 0) {
    tl->maximized = 1;
    win_set_state(tl->xs->win_id, WINSRV_STATE_MAXIMIZE);
    // El configure con el nuevo tamano llega con WINSRV_EV_RESIZE; si la
    // ventana ya estaba maximizada no hay resize, asi que se anuncia ya.
    toplevel_send_configure(tl, tl->xs->cw, tl->xs->ch);
  } else {
    tl->pending_max = 1;
  }
}
static void tl_unset_maximized(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  struct toplevel *tl = wl_resource_get_user_data(r);
  tl->pending_max = 0;
  if (tl->xs && tl->xs->win_id >= 0 && tl->maximized) {
    tl->maximized = 0;
    win_set_state(tl->xs->win_id, WINSRV_STATE_RESTORE);
  }
}
static void tl_set_minimized(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  struct toplevel *tl = wl_resource_get_user_data(r);
  if (tl->xs && tl->xs->win_id >= 0)
    win_set_state(tl->xs->win_id, WINSRV_STATE_MINIMIZE);
  else
    tl->pending_min = 1;
}
// Pantalla completa = maximizada (Aurora conserva menubar y Dock); el estado
// `fullscreen` se anuncia para que el cliente adapte su interfaz.
static void tl_set_fullscreen(struct wl_client *c, struct wl_resource *r, struct wl_resource *o) {
  (void)o;
  struct toplevel *tl = wl_resource_get_user_data(r);
  tl->fullscreen = 1;
  tl_set_maximized(c, r);
}
static void tl_unset_fullscreen(struct wl_client *c, struct wl_resource *r) {
  struct toplevel *tl = wl_resource_get_user_data(r);
  if (!tl->fullscreen)
    return;
  tl->fullscreen = 0;
  tl_unset_maximized(c, r);
}
static const struct xdg_toplevel_interface toplevel_impl = {
    .destroy = noop_destroy,
    .set_parent = tl_set_parent,
    .set_title = tl_set_title,
    .set_app_id = tl_set_app_id,
    .show_window_menu = tl_show_menu,
    .move = tl_move,
    .resize = tl_resize,
    .set_max_size = tl_set_max_size,
    .set_min_size = tl_set_min_size,
    .set_maximized = tl_set_maximized,
    .unset_maximized = tl_unset_maximized,
    .set_fullscreen = tl_set_fullscreen,
    .unset_fullscreen = tl_unset_fullscreen,
    .set_minimized = tl_set_minimized,
};
static void toplevel_resource_destroy(struct wl_resource *r) {
  struct toplevel *tl = wl_resource_get_user_data(r);
  if (g_kbd_focus == tl)
    g_kbd_focus = NULL;
  if (tl->xs) {
    xs_unmap(tl->xs);
    tl->xs->tl = NULL;
  }
  tl_forget(tl);
  wl_list_remove(&tl->link);
  free(tl);
}

// xdg_popup: ventana sin decoracion de Aurora, posicionada sobre su padre.
static void popup_grab(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat, uint32_t serial) {
  (void)c; (void)seat; (void)serial;
  struct xsurf *xs = wl_resource_get_user_data(r);
  xs->grabbed = 1;
}
static void popup_resource_destroy(struct wl_resource *r) {
  struct xsurf *xs = wl_resource_get_user_data(r);
  xs->popup_res = NULL;
  xs->is_popup = 0;
  xs_unmap(xs);
}
static void popup_reposition(struct wl_client *c, struct wl_resource *r, struct wl_resource *pos, uint32_t token) {
  (void)c;
  struct xsurf *xs = wl_resource_get_user_data(r);
  struct positioner *p = wl_resource_get_user_data(pos);
  int ox = xs->px, oy = xs->py;
  popup_place(p, &xs->px, &xs->py);
  xs->pw = p->w;
  xs->ph = p->h;
  if (xs->win_id >= 0 && (ox != xs->px || oy != xs->py))
    xs->remap = 1;
  if (wl_resource_get_version(r) >= XDG_POPUP_REPOSITIONED_SINCE_VERSION)
    xdg_popup_send_repositioned(r, token);
  xdg_popup_send_configure(r, xs->px, xs->py, p->w, p->h);
  xs->last_serial = wl_display_next_serial(g_display);
  xdg_surface_send_configure(xs->res, xs->last_serial);
}
static const struct xdg_popup_interface popup_impl = {
    .destroy = noop_destroy,
    .grab = popup_grab,
    .reposition = popup_reposition,
};

// xdg_surface
static void xs_get_toplevel(struct wl_client *c, struct wl_resource *r, uint32_t id) {
  struct xsurf *xs = wl_resource_get_user_data(r);
  struct toplevel *tl = calloc(1, sizeof(*tl));
  if (!tl) {
    wl_client_post_no_memory(c);
    return;
  }
  tl->res = wl_resource_create(c, &xdg_toplevel_interface,
                               wl_resource_get_version(r), id);
  if (!tl->res) {
    free(tl);
    wl_client_post_no_memory(c);
    return;
  }
  tl->client = c;
  tl->xs = xs;
  xs->tl = tl;
  wl_list_insert(&g_toplevels, &tl->link);
  wl_resource_set_implementation(tl->res, &toplevel_impl, tl,
                                 toplevel_resource_destroy);
}
static void xs_get_popup(struct wl_client *c, struct wl_resource *r, uint32_t id,
                         struct wl_resource *parent, struct wl_resource *pos) {
  struct xsurf *xs = wl_resource_get_user_data(r);
  struct positioner *p = wl_resource_get_user_data(pos);
  struct wl_resource *pop = wl_resource_create(c, &xdg_popup_interface,
                                               wl_resource_get_version(r), id);
  if (!pop) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(pop, &popup_impl, xs, popup_resource_destroy);
  xs->is_popup = 1;
  xs->popup_res = pop;
  xs->parent = parent ? wl_resource_get_user_data(parent) : NULL;
  popup_place(p, &xs->px, &xs->py);
  xs->pw = p->w;
  xs->ph = p->h;
  xdg_popup_send_configure(pop, xs->px, xs->py, p->w, p->h);
  uint32_t serial = wl_display_next_serial(g_display);
  xs->last_serial = serial;
  xdg_surface_send_configure(r, serial);
  xs->configured_sent = 1;
}
static void xs_set_geometry(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
  (void)c;
  struct xsurf *xs = wl_resource_get_user_data(r);
  if (w <= 0 || h <= 0)
    return;
  xs->has_geom = 1;
  xs->gx = x; xs->gy = y; xs->gw = w; xs->gh = h;
}
static void xs_ack_configure(struct wl_client *c, struct wl_resource *r, uint32_t serial) {
  (void)c;
  struct xsurf *xs = wl_resource_get_user_data(r);
  if (serial == xs->last_serial)
    xs->acked = 1;
}
static const struct xdg_surface_interface xdg_surface_impl = {
    .destroy = noop_destroy,
    .get_toplevel = xs_get_toplevel,
    .get_popup = xs_get_popup,
    .set_window_geometry = xs_set_geometry,
    .ack_configure = xs_ack_configure,
};
static void xs_resource_destroy(struct wl_resource *r) {
  struct xsurf *xs = wl_resource_get_user_data(r);
  xs_unmap(xs);
  struct xsurf *o;
  wl_list_for_each(o, &g_wins, wlink)
    if (o->parent == xs)
      o->parent = NULL;
  if (xs->surface)
    xs->surface->xs = NULL;
  if (xs->tl)
    xs->tl->xs = NULL;
  free(xs);
}

// xdg_wm_base
static void wm_create_positioner(struct wl_client *c, struct wl_resource *r, uint32_t id) {
  struct positioner *p = calloc(1, sizeof(*p));
  struct wl_resource *pr = p ? wl_resource_create(c, &xdg_positioner_interface,
                                                  wl_resource_get_version(r), id)
                             : NULL;
  if (!pr) {
    free(p);
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(pr, &positioner_impl, p, pos_resource_destroy);
}
static void wm_get_xdg_surface(struct wl_client *c, struct wl_resource *r,
                               uint32_t id, struct wl_resource *surf) {
  struct surface *s = wl_resource_get_user_data(surf);
  struct xsurf *xs = calloc(1, sizeof(*xs));
  if (!xs) {
    wl_client_post_no_memory(c);
    return;
  }
  xs->res = wl_resource_create(c, &xdg_surface_interface,
                               wl_resource_get_version(r), id);
  if (!xs->res) {
    free(xs);
    wl_client_post_no_memory(c);
    return;
  }
  xs->surface = s;
  xs->win_id = -1;
  s->xs = xs;
  wl_resource_set_implementation(xs->res, &xdg_surface_impl, xs,
                                 xs_resource_destroy);
}
static void wm_pong(struct wl_client *c, struct wl_resource *r, uint32_t serial) {
  (void)c; (void)r; (void)serial;
}
static const struct xdg_wm_base_interface wm_impl = {
    .destroy = noop_destroy,
    .create_positioner = wm_create_positioner,
    .get_xdg_surface = wm_get_xdg_surface,
    .pong = wm_pong,
};
static void wm_bind(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
  (void)d;
  struct wl_resource *r = wl_resource_create(c, &xdg_wm_base_interface, v, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &wm_impl, NULL, NULL);
}

// xdg-decoration: siempre del lado del servidor (la decoracion es la de Aurora)
// El modo es siempre server-side. Se anuncia una sola vez por objeto: repetir
// el evento en cada peticion hace que algunos toolkits (GTK3) vuelvan a pedir
// el modo cliente en un bucle sin fin.
static void deco_set_mode(struct wl_client *c, struct wl_resource *r, uint32_t m) {
  (void)c; (void)m;
  (void)r; /* ya se anuncio al crear el objeto */
}
static void deco_unset_mode(struct wl_client *c, struct wl_resource *r) {
  (void)c; (void)r;
}
static const struct zxdg_toplevel_decoration_v1_interface deco_impl = {
    .destroy = noop_destroy,
    .set_mode = deco_set_mode,
    .unset_mode = deco_unset_mode,
};
static void dm2_get_toplevel_decoration(struct wl_client *c, struct wl_resource *r,
                                        uint32_t id, struct wl_resource *tlr) {
  struct toplevel *tl = wl_resource_get_user_data(tlr);
  if (tl)
    tl->ssd = 1;
  struct wl_resource *d = wl_resource_create(
      c, &zxdg_toplevel_decoration_v1_interface, wl_resource_get_version(r), id);
  if (!d) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(d, &deco_impl, NULL, NULL);
  zxdg_toplevel_decoration_v1_send_configure(
      d, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}
static const struct zxdg_decoration_manager_v1_interface deco_mgr_impl = {
    .destroy = noop_destroy,
    .get_toplevel_decoration = dm2_get_toplevel_decoration,
};
static void deco_mgr_bind(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
  (void)d;
  struct wl_resource *r =
      wl_resource_create(c, &zxdg_decoration_manager_v1_interface, v, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &deco_mgr_impl, NULL, NULL);
}

// La decoracion llega a veces despues del primer configure (GTK3 la pide tras su
// commit inicial), que ya salio "tiled" por no saberse aun. GTK no cambia de
// tamano por su cuenta mientras esta tiled: hay que corregirselo.
static void tl_became_ssd(struct toplevel *tl) {
  if (!tl || tl->is_x || !tl->xs || !tl->xs->configured_sent)
    return;
  int mapped = tl->xs->win_id >= 0;
  toplevel_send_configure(tl, mapped ? tl->xs->cw : 0, mapped ? tl->xs->ch : 0);
}

// org_kde_kwin_server_decoration: mismo efecto para toolkits que solo conocen
// el protocolo de KDE.
static void kde_release(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  wl_resource_destroy(r);
}
static void kde_request_mode(struct wl_client *c, struct wl_resource *r, uint32_t m) {
  (void)c; (void)r; (void)m;
  /* Siempre server; el modo ya se anuncio al crear (ver deco_set_mode). */
}
static const struct org_kde_kwin_server_decoration_interface kde_deco_impl = {
    .release = kde_release,
    .request_mode = kde_request_mode,
};
static void kde_mgr_create(struct wl_client *c, struct wl_resource *r,
                           uint32_t id, struct wl_resource *surf) {
  struct wl_resource *d = wl_resource_create(
      c, &org_kde_kwin_server_decoration_interface, wl_resource_get_version(r), id);
  if (!d) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(d, &kde_deco_impl, NULL, NULL);
  struct surface *s = wl_resource_get_user_data(surf);
  int was = s && s->kde_ssd;
  if (s)
    s->kde_ssd = 1;
  org_kde_kwin_server_decoration_send_mode(
      d, ORG_KDE_KWIN_SERVER_DECORATION_MANAGER_MODE_SERVER);
  if (s && !was && s->xs)
    tl_became_ssd(s->xs->tl);
}
static const struct org_kde_kwin_server_decoration_manager_interface kde_mgr_impl = {
    .create = kde_mgr_create,
};
static void kde_mgr_bind(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
  (void)d;
  struct wl_resource *r = wl_resource_create(
      c, &org_kde_kwin_server_decoration_manager_interface, v, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &kde_mgr_impl, NULL, NULL);
  org_kde_kwin_server_decoration_manager_send_default_mode(
      r, ORG_KDE_KWIN_SERVER_DECORATION_MANAGER_MODE_SERVER);
}

// ---------------------------------------------------------------------------
// Seleccion primaria (zwp_primary_selection_device_manager_v1): el texto
// seleccionado se pega con el boton central. Misma mecanica que el portapapeles.
// ---------------------------------------------------------------------------
static const struct zwp_primary_selection_offer_v1_interface psoffer_impl = {
    .receive = offer_receive,
    .destroy = noop_destroy,
};
static void primary_send_to(struct wl_client *client) {
  struct seat_res *d;
  wl_list_for_each(d, &g_psdevs, link) {
    if (wl_resource_get_client(d->res) != client)
      continue;
    if (!g_primary) {
      zwp_primary_selection_device_v1_send_selection(d->res, NULL);
      continue;
    }
    struct wl_resource *offer = wl_resource_create(
        client, &zwp_primary_selection_offer_v1_interface,
        wl_resource_get_version(d->res), 0);
    if (!offer)
      continue;
    wl_resource_set_implementation(offer, &psoffer_impl, offer_new(g_primary),
                                   offer_resource_destroy);
    zwp_primary_selection_device_v1_send_data_offer(d->res, offer);
    const char *p = g_primary->mimes.data;
    size_t left = g_primary->mimes.size;
    while (left > 0) {
      size_t n = strnlen(p, left);
      zwp_primary_selection_offer_v1_send_offer(offer, p);
      p += n + 1;
      left -= (n + 1 > left) ? left : n + 1;
    }
    zwp_primary_selection_device_v1_send_selection(d->res, offer);
  }
}
static void primary_send_to_focus(void) {
  if (g_kbd_focus)
    primary_send_to(g_kbd_focus->client);
}
static void pssrc_offer(struct wl_client *c, struct wl_resource *r, const char *mime) {
  ds_offer(c, r, mime);
}
static const struct zwp_primary_selection_source_v1_interface pssrc_impl = {
    .offer = pssrc_offer,
    .destroy = noop_destroy,
};
static void pssrc_resource_destroy(struct wl_resource *r) {
  struct data_source *s = wl_resource_get_user_data(r);
  offers_forget(s);
  if (g_primary == s) {
    g_primary = NULL;
    primary_send_to_focus();
    xsel_wayland_changed(XSEL_PRIMARY);
  }
  wl_array_release(&s->mimes);
  free(s);
}
static void psm_create_source(struct wl_client *c, struct wl_resource *r, uint32_t id) {
  struct data_source *s = calloc(1, sizeof(*s));
  if (!s) {
    wl_client_post_no_memory(c);
    return;
  }
  s->chan = XSEL_PRIMARY;
  wl_array_init(&s->mimes);
  s->res = wl_resource_create(c, &zwp_primary_selection_source_v1_interface,
                              wl_resource_get_version(r), id);
  if (!s->res) {
    free(s);
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(s->res, &pssrc_impl, s, pssrc_resource_destroy);
}
static void psdev_set_selection(struct wl_client *c, struct wl_resource *r,
                                struct wl_resource *src, uint32_t serial) {
  (void)c; (void)r; (void)serial;
  struct data_source *old = g_primary;
  g_primary = src ? wl_resource_get_user_data(src) : NULL;
  if (old && old != g_primary && old->res)
    zwp_primary_selection_source_v1_send_cancelled(old->res);
  primary_send_to_focus();
  xsel_wayland_changed(XSEL_PRIMARY);
}
static const struct zwp_primary_selection_device_v1_interface psdev_impl = {
    .set_selection = psdev_set_selection,
    .destroy = noop_destroy,
};
static void psm_get_device(struct wl_client *c, struct wl_resource *r, uint32_t id,
                           struct wl_resource *seat) {
  (void)seat;
  struct wl_resource *dd = wl_resource_create(
      c, &zwp_primary_selection_device_v1_interface, wl_resource_get_version(r), id);
  if (!dd) {
    wl_client_post_no_memory(c);
    return;
  }
  struct seat_res *sr = seat_res_add(&g_psdevs, dd);
  wl_resource_set_implementation(dd, &psdev_impl, sr, seat_res_destroy);
  if (g_kbd_focus && g_kbd_focus->client == c)
    primary_send_to(c);
}
static const struct zwp_primary_selection_device_manager_v1_interface psm_impl = {
    .create_source = psm_create_source,
    .get_device = psm_get_device,
    .destroy = noop_destroy,
};
static void psm_bind(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
  (void)d;
  struct wl_resource *r = wl_resource_create(
      c, &zwp_primary_selection_device_manager_v1_interface, v, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &psm_impl, NULL, NULL);
}

// ---------------------------------------------------------------------------
// wp_viewporter: recorte (set_source) y escalado (set_destination) del buffer.
// El estado es pendiente hasta el commit de la superficie.
// ---------------------------------------------------------------------------
static void vp_set_source(struct wl_client *c, struct wl_resource *r,
                          wl_fixed_t x, wl_fixed_t y, wl_fixed_t w, wl_fixed_t h) {
  (void)c;
  struct surface *s = wl_resource_get_user_data(r);
  if (!s) {
    wl_resource_post_error(r, WP_VIEWPORT_ERROR_NO_SURFACE, "superficie destruida");
    return;
  }
  if (x == wl_fixed_from_int(-1) && y == wl_fixed_from_int(-1) &&
      w == wl_fixed_from_int(-1) && h == wl_fixed_from_int(-1)) {
    s->pvp_src_set = 0;
    return;
  }
  if (x < 0 || y < 0 || w <= 0 || h <= 0) {
    wl_resource_post_error(r, WP_VIEWPORT_ERROR_BAD_VALUE, "origen/tamano invalidos");
    return;
  }
  s->pvp_src_set = 1;
  s->pvp_sx = wl_fixed_to_int(x);
  s->pvp_sy = wl_fixed_to_int(y);
  s->pvp_sw = (wl_fixed_to_int(w) < 1) ? 1 : wl_fixed_to_int(w);
  s->pvp_sh = (wl_fixed_to_int(h) < 1) ? 1 : wl_fixed_to_int(h);
}
static void vp_set_destination(struct wl_client *c, struct wl_resource *r,
                               int32_t w, int32_t h) {
  (void)c;
  struct surface *s = wl_resource_get_user_data(r);
  if (!s) {
    wl_resource_post_error(r, WP_VIEWPORT_ERROR_NO_SURFACE, "superficie destruida");
    return;
  }
  if (w == -1 && h == -1) {
    s->pvp_dst_w = s->pvp_dst_h = -1;
    return;
  }
  if (w <= 0 || h <= 0) {
    wl_resource_post_error(r, WP_VIEWPORT_ERROR_BAD_VALUE, "destino invalido");
    return;
  }
  s->pvp_dst_w = w;
  s->pvp_dst_h = h;
}
static const struct wp_viewport_interface viewport_impl = {
    .destroy = noop_destroy,
    .set_source = vp_set_source,
    .set_destination = vp_set_destination,
};
static void viewport_resource_destroy(struct wl_resource *r) {
  struct surface *s = wl_resource_get_user_data(r);
  if (!s)
    return;
  s->vp = NULL;
  s->pvp_src_set = 0; /* sin viewport: el siguiente commit lo deshace */
  s->pvp_dst_w = s->pvp_dst_h = -1;
}
static void vpm_get_viewport(struct wl_client *c, struct wl_resource *r,
                             uint32_t id, struct wl_resource *surf) {
  struct surface *s = wl_resource_get_user_data(surf);
  if (s->vp) {
    wl_resource_post_error(r, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS,
                           "la superficie ya tiene un viewport");
    return;
  }
  struct wl_resource *vp = wl_resource_create(c, &wp_viewport_interface,
                                              wl_resource_get_version(r), id);
  if (!vp) {
    wl_client_post_no_memory(c);
    return;
  }
  s->vp = vp;
  wl_resource_set_implementation(vp, &viewport_impl, s, viewport_resource_destroy);
}
static const struct wp_viewporter_interface viewporter_impl = {
    .destroy = noop_destroy,
    .get_viewport = vpm_get_viewport,
};
static void viewporter_bind(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
  (void)d;
  struct wl_resource *r = wl_resource_create(c, &wp_viewporter_interface, v, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &viewporter_impl, NULL, NULL);
}

// ---------------------------------------------------------------------------
// wp_fractional_scale: la salida es 1.0x (120/120).
// ---------------------------------------------------------------------------
static const struct wp_fractional_scale_v1_interface fscale_impl = {
    .destroy = noop_destroy,
};
static void fsm_get_fractional_scale(struct wl_client *c, struct wl_resource *r,
                                     uint32_t id, struct wl_resource *surf) {
  (void)surf;
  struct wl_resource *f = wl_resource_create(c, &wp_fractional_scale_v1_interface,
                                             wl_resource_get_version(r), id);
  if (!f) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(f, &fscale_impl, NULL, NULL);
  wp_fractional_scale_v1_send_preferred_scale(f, 120);
}
static const struct wp_fractional_scale_manager_v1_interface fsm_impl = {
    .destroy = noop_destroy,
    .get_fractional_scale = fsm_get_fractional_scale,
};
static void fsm_bind(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
  (void)d;
  struct wl_resource *r =
      wl_resource_create(c, &wp_fractional_scale_manager_v1_interface, v, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &fsm_impl, NULL, NULL);
}

// ---------------------------------------------------------------------------
// wp_cursor_shape_v1: cada forma estandar se traduce a la forma de Aurora mas
// parecida (cursor.c); lo que no tiene equivalente queda como flecha.
// ---------------------------------------------------------------------------
static int aur_cursor_for_shape(uint32_t shape) {
  switch (shape) {
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER:
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALIAS:
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB:
    return AUR_CURSOR_POINTER;
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING:
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE:
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_SCROLL:
    return AUR_CURSOR_GRABBING;
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT:
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_VERTICAL_TEXT:
    return AUR_CURSOR_TEXT;
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_WAIT:
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_PROGRESS:
    return AUR_CURSOR_WAIT;
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NOT_ALLOWED:
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NO_DROP:
    return AUR_CURSOR_NOT_ALLOWED;
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE:
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE:
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE:
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COL_RESIZE:
    return AUR_CURSOR_RESIZE_EW;
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE:
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE:
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE:
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ROW_RESIZE:
    return AUR_CURSOR_RESIZE_NS;
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE:
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE:
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE:
    return AUR_CURSOR_RESIZE_NESW;
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE:
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE:
  case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE:
    return AUR_CURSOR_RESIZE_NWSE;
  default:
    return AUR_CURSOR_ARROW;
  }
}
static void csdev_set_shape(struct wl_client *c, struct wl_resource *r,
                            uint32_t serial, uint32_t shape) {
  (void)serial;
  if (shape < WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT ||
      shape > WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT) {
    wl_resource_post_error(r, WP_CURSOR_SHAPE_DEVICE_V1_ERROR_INVALID_SHAPE,
                           "forma de cursor %u invalida", shape);
    return;
  }
  cursor_shape_apply(c, aur_cursor_for_shape(shape));
}
static const struct wp_cursor_shape_device_v1_interface csdev_impl = {
    .destroy = noop_destroy,
    .set_shape = csdev_set_shape,
};
static void csm_new_device(struct wl_client *c, struct wl_resource *r, uint32_t id) {
  struct wl_resource *d = wl_resource_create(c, &wp_cursor_shape_device_v1_interface,
                                             wl_resource_get_version(r), id);
  if (!d) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(d, &csdev_impl, NULL, NULL);
}
static void csm_get_pointer(struct wl_client *c, struct wl_resource *r, uint32_t id,
                            struct wl_resource *pointer) {
  (void)pointer;
  csm_new_device(c, r, id);
}
static void csm_get_tablet_tool(struct wl_client *c, struct wl_resource *r,
                                uint32_t id, struct wl_resource *tool) {
  (void)tool;
  csm_new_device(c, r, id);
}
static const struct wp_cursor_shape_manager_v1_interface csm_impl = {
    .destroy = noop_destroy,
    .get_pointer = csm_get_pointer,
    .get_tablet_tool_v2 = csm_get_tablet_tool,
};
static void csm_bind(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
  (void)d;
  struct wl_resource *r =
      wl_resource_create(c, &wp_cursor_shape_manager_v1_interface, v, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &csm_impl, NULL, NULL);
}

// ---------------------------------------------------------------------------
// zxdg_output_manager_v1: tamano logico de la salida.
// ---------------------------------------------------------------------------
static const struct zxdg_output_v1_interface xdgout_impl = {.destroy = noop_destroy};
static void xom_get_xdg_output(struct wl_client *c, struct wl_resource *r,
                               uint32_t id, struct wl_resource *output) {
  (void)output;
  struct wl_resource *o = wl_resource_create(c, &zxdg_output_v1_interface,
                                             wl_resource_get_version(r), id);
  if (!o) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(o, &xdgout_impl, NULL, NULL);
  zxdg_output_v1_send_logical_position(o, 0, 0);
  zxdg_output_v1_send_logical_size(o, OUT_W, OUT_H);
  if (wl_resource_get_version(o) >= 2) {
    zxdg_output_v1_send_name(o, "Aurora-1");
    zxdg_output_v1_send_description(o, "Pantalla de Aurora");
  }
  zxdg_output_v1_send_done(o);
}
static const struct zxdg_output_manager_v1_interface xom_impl = {
    .destroy = noop_destroy,
    .get_xdg_output = xom_get_xdg_output,
};
static void xom_bind(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
  (void)d;
  struct wl_resource *r = wl_resource_create(c, &zxdg_output_manager_v1_interface, v, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &xom_impl, NULL, NULL);
}

// ---------------------------------------------------------------------------
// wp_presentation: la "presentacion" ocurre en el commit (se vuelca a la
// ventana de forma sincrona), a 60 Hz nominales.
// ---------------------------------------------------------------------------
static void pfb_destroy(struct wl_resource *r) {
  wl_list_remove(wl_resource_get_link(r));
}
static void pres_feedback(struct wl_client *c, struct wl_resource *r,
                          struct wl_resource *surf, uint32_t id) {
  struct surface *s = wl_resource_get_user_data(surf);
  struct wl_resource *fb = wl_resource_create(c, &wp_presentation_feedback_interface,
                                              wl_resource_get_version(r), id);
  if (!fb) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(fb, NULL, NULL, pfb_destroy);
  wl_list_insert(s->pfb.prev, wl_resource_get_link(fb));
}
static const struct wp_presentation_interface pres_impl = {
    .destroy = noop_destroy,
    .feedback = pres_feedback,
};
static void pres_bind(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
  (void)d;
  struct wl_resource *r = wl_resource_create(c, &wp_presentation_interface, v, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &pres_impl, NULL, NULL);
  wp_presentation_send_clock_id(r, CLOCK_MONOTONIC);
}
static void surface_send_presented(struct surface *s) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  static uint64_t seq;
  seq++;
  struct wl_resource *fb, *tmp;
  wl_resource_for_each_safe(fb, tmp, &s->pfb) {
    wp_presentation_feedback_send_presented(
        fb, (uint32_t)((uint64_t)ts.tv_sec >> 32), (uint32_t)ts.tv_sec,
        (uint32_t)ts.tv_nsec, 16666667, (uint32_t)(seq >> 32), (uint32_t)seq, 0);
    wl_resource_destroy(fb);
  }
}

// ---------------------------------------------------------------------------
// zwp_idle_inhibit_manager_v1 y xdg_activation_v1: se aceptan (no hay
// salvapantallas; la activacion de ventanas ajenas no se concede).
// ---------------------------------------------------------------------------
static const struct zwp_idle_inhibitor_v1_interface inhibitor_impl = {.destroy = noop_destroy};
static void iim_create(struct wl_client *c, struct wl_resource *r, uint32_t id,
                       struct wl_resource *surf) {
  (void)surf;
  struct wl_resource *i = wl_resource_create(c, &zwp_idle_inhibitor_v1_interface,
                                             wl_resource_get_version(r), id);
  if (!i) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(i, &inhibitor_impl, NULL, NULL);
}
static const struct zwp_idle_inhibit_manager_v1_interface iim_impl = {
    .destroy = noop_destroy,
    .create_inhibitor = iim_create,
};
static void iim_bind(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
  (void)d;
  struct wl_resource *r = wl_resource_create(c, &zwp_idle_inhibit_manager_v1_interface, v, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &iim_impl, NULL, NULL);
}

static void act_tok_set_serial(struct wl_client *c, struct wl_resource *r, uint32_t s, struct wl_resource *seat) {
  (void)c; (void)r; (void)s; (void)seat;
}
static void act_tok_set_app_id(struct wl_client *c, struct wl_resource *r, const char *a) {
  (void)c; (void)r; (void)a;
}
static void act_tok_set_surface(struct wl_client *c, struct wl_resource *r, struct wl_resource *s) {
  (void)c; (void)r; (void)s;
}
static void act_tok_commit(struct wl_client *c, struct wl_resource *r) {
  (void)c;
  static unsigned n;
  char tok[32];
  snprintf(tok, sizeof(tok), "aurora-%u", ++n);
  xdg_activation_token_v1_send_done(r, tok);
}
static const struct xdg_activation_token_v1_interface act_tok_impl = {
    .set_serial = act_tok_set_serial,
    .set_app_id = act_tok_set_app_id,
    .set_surface = act_tok_set_surface,
    .commit = act_tok_commit,
    .destroy = noop_destroy,
};
static void act_get_token(struct wl_client *c, struct wl_resource *r, uint32_t id) {
  struct wl_resource *t = wl_resource_create(c, &xdg_activation_token_v1_interface,
                                             wl_resource_get_version(r), id);
  if (!t) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(t, &act_tok_impl, NULL, NULL);
}
static void act_activate(struct wl_client *c, struct wl_resource *r, const char *tok, struct wl_resource *surf) {
  (void)c; (void)r; (void)tok; (void)surf;
}
static const struct xdg_activation_v1_interface act_impl = {
    .destroy = noop_destroy,
    .get_activation_token = act_get_token,
    .activate = act_activate,
};
static void act_bind(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
  (void)d;
  struct wl_resource *r = wl_resource_create(c, &xdg_activation_v1_interface, v, id);
  if (!r) {
    wl_client_post_no_memory(c);
    return;
  }
  wl_resource_set_implementation(r, &act_impl, NULL, NULL);
}

// ---------------------------------------------------------------------------
// Eventos de Aurora -> Wayland
// ---------------------------------------------------------------------------
static void ptr_send_to(struct wl_client *c, void (*fn)(struct wl_resource *, void *), void *arg) {
  struct seat_res *p;
  wl_list_for_each(p, &g_pointers, link)
    if (wl_resource_get_client(p->res) == c)
      fn(p->res, arg);
}

struct ptr_ev { struct surface *surf; int x, y; uint32_t serial; uint32_t time; uint32_t button; uint32_t state; };
static void do_enter(struct wl_resource *p, void *a) {
  struct ptr_ev *e = a;
  wl_pointer_send_enter(p, e->serial, e->surf->res, wl_fixed_from_int(e->x),
                        wl_fixed_from_int(e->y));
}
static void do_leave(struct wl_resource *p, void *a) {
  struct ptr_ev *e = a;
  wl_pointer_send_leave(p, e->serial, e->surf->res);
}
static void do_motion(struct wl_resource *p, void *a) {
  struct ptr_ev *e = a;
  wl_pointer_send_motion(p, e->time, wl_fixed_from_int(e->x), wl_fixed_from_int(e->y));
}
static void do_button(struct wl_resource *p, void *a) {
  struct ptr_ev *e = a;
  wl_pointer_send_button(p, e->serial, e->time, e->button, e->state);
}
static void do_frame(struct wl_resource *p, void *a) {
  (void)a;
  if (wl_resource_get_version(p) >= 5)
    wl_pointer_send_frame(p);
}

// El puntero sale de la superficie con foco (sin tocar g_ptr_focus).
static void pointer_surf_leave(void) {
  if (!g_ptr_surf)
    return;
  struct ptr_ev e = {.surf = g_ptr_surf, .serial = wl_display_next_serial(g_display)};
  struct wl_client *c = wl_resource_get_client(g_ptr_surf->res);
  ptr_send_to(c, do_leave, &e);
  ptr_send_to(c, do_frame, &e);
  g_ptr_surf = NULL;
}

static void pointer_leave(struct xsurf *xs) {
  if (g_ptr_focus != xs)
    return;
  pointer_surf_leave();
  g_ptr_focus = NULL;
  xs->last_buttons = 0;
}

// Superficie (raiz o subsuperficie) mas alta bajo (px,py), coordenadas de la
// superficie raiz. Las regiones de entrada no se tienen en cuenta.
static struct surface *surface_at(struct surface *s, int ox, int oy, int px, int py) {
  struct subsurf *n;
  wl_list_for_each_reverse(n, &s->stack, link) {
    if (n == &s->self) {
      if (s->has_content && px >= ox && py >= oy && px < ox + s->dw &&
          py < oy + s->dh && region_contains(s->in_reg, px - ox, py - oy))
        return s;
    } else if (n->surface && n->surface->has_content) {
      struct surface *r = surface_at(n->surface, ox + n->x, oy + n->y, px, py);
      if (r)
        return r;
    }
  }
  return NULL;
}

// Raiz (toplevel) de la cadena de padres de un popup.
static struct xsurf *xs_root(struct xsurf *xs) {
  while (xs && xs->is_popup && xs->parent)
    xs = xs->parent;
  return xs;
}

// Cierra los popups con grab de la ventana `root` (clic fuera / perdida de foco).
static void popups_dismiss(struct xsurf *root, struct xsurf *except) {
  struct xsurf *o;
  wl_list_for_each(o, &g_wins, wlink)
    if (o != except && o->is_popup && o->grabbed && o->popup_res &&
        xs_root(o) == root)
      xdg_popup_send_popup_done(o->popup_res);
}

static void pointer_event(struct xsurf *xs, int x, int y, uint32_t buttons) {
  // Aurora da coordenadas de la ventana (= geometria); Wayland, de la superficie.
  if (xs->fit > 0) { /* ventana reducida: se deshace la escala */
    x = (int)(x / xs->fit);
    y = (int)(y / xs->fit);
    if (xs->tl && xs->tl->is_x)
      xwm_reach(xs, x, y);
  }
  int rx = x + xs->vx, ry = y + xs->vy;
  struct ptr_ev e = {.time = now_ms()};
  if (g_debug)
    fprintf(stderr, "[aurora-wayland] ptr win=%d (%d,%d) btn=%u\n", xs->win_id,
            x, y, buttons);
  if (!xs->surface)
    return;
  if (g_ptr_focus != xs) {
    if (g_ptr_focus)
      pointer_leave(g_ptr_focus);
    pointer_surf_leave();
    g_ptr_focus = xs;
    xs->last_buttons = 0;
  }
  // Con un boton pulsado el puntero queda "agarrado" a su superficie.
  struct surface *target = NULL;
  if (xs->last_buttons && g_ptr_surf && tree_root(g_ptr_surf) == xs->surface)
    target = g_ptr_surf;
  if (!target)
    target = surface_at(xs->surface, 0, 0, rx, ry);
  if (!target)
    target = xs->surface;
  int ox, oy;
  surface_origin(target, &ox, &oy);
  e.surf = target;
  e.x = rx - ox;
  e.y = ry - oy;
  struct wl_client *cl = wl_resource_get_client(target->res);
  if (g_ptr_surf != target) {
    pointer_surf_leave();
    g_ptr_surf = target;
    e.serial = wl_display_next_serial(g_display);
    ptr_send_to(cl, do_enter, &e);
  }
  ptr_send_to(cl, do_motion, &e);
  static const uint32_t codes[3] = {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE};
  for (int b = 0; b < 3; b++) {
    int was = (xs->last_buttons >> b) & 1, is = (buttons >> b) & 1;
    if (was != is) {
      e.serial = wl_display_next_serial(g_display);
      e.button = codes[b];
      e.state = is ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED;
      ptr_send_to(cl, do_button, &e);
      // Pulsar sobre la ventana de la que cuelga un popup (no sobre el propio
      // popup) lo cierra, como en cualquier compositor con grab de popups.
      if (is && !xs->is_popup)
        popups_dismiss(xs, NULL);
    }
  }
  xs->last_buttons = (int)buttons;
  ptr_send_to(cl, do_frame, &e);
}

// ---------------------------------------------------------------------------
// Xwayland + gestor de ventanas X11 interno
//
// Las apps X11 corren sobre Xwayland (rootless, memoria compartida wl_shm). El
// servidor escucha en /tmp/.X11-unix/X0 (y el socket abstracto) y solo arranca
// Xwayland cuando llega el primer cliente X. Aurora hace de WM: Xwayland le
// pasa un socket (-wm) por el que este proceso habla X11 con xcb; cada ventana
// X11 gestionada es una ventana mas del compositor (barra de titulo, Dock,
// foco...) y las override-redirect (menus, tooltips) son popups sin marco en
// sus coordenadas de pantalla. La superficie Wayland de cada ventana X se
// asocia con el mensaje WL_SURFACE_ID.
// ---------------------------------------------------------------------------
struct xwin {
  struct wl_list link;
  xcb_window_t id;
  int x, y, w, h;
  int or_;       /* override-redirect */
  int mapped;
  int delete_proto;
  int take_focus; /* WM_TAKE_FOCUS en WM_PROTOCOLS (Wine, Java...) */
  uint32_t surf_id;
  struct xsurf *xs;
  // Redimension sincronizada (_NET_WM_SYNC_REQUEST): Xwayland no ensena la
  // ventana hasta que la app ha terminado de pintar el tamano nuevo.
  xcb_window_t transient; /* WM_TRANSIENT_FOR */
  int sync_proto;
  xcb_sync_counter_t counter;
  xcb_sync_alarm_t alarm;
  uint64_t sync_serial;
  int hold;             /* _XWAYLAND_ALLOW_COMMITS = 0 */
  uint32_t hold_until;  /* ms */
};
static uint8_t g_xsync_base; /* primer evento de la extension SYNC (0 = no hay) */
static struct wl_list g_xwins;
static xcb_connection_t *g_xc;
static xcb_window_t g_xroot;
static pid_t g_xpid;
static struct wl_event_source *g_xwm_src;
static const char *g_xdisplay_num = "0";
static xcb_atom_t A_SURF_ID, A_WM_PROTOCOLS, A_DELETE, A_NET_WM_NAME, A_UTF8,
    A_WM_CLASS, A_ALLOW_COMMITS, A_NET_WM_ICON, A_WM_STATE, A_TAKE_FOCUS,
    A_AURORA_WINDOW, A_NET_WM_STATE, A_NET_ACTIVE_WINDOW, A_NET_WM_MODAL, A_NET_WM_MAXV, A_NET_WM_MAXH,
    A_SYNC_REQUEST, A_SYNC_COUNTER;

// ICCCM 4.1.3.1: el WM pone WM_STATE en cada ventana gestionada al mapearla
// (NormalState = 1) y al retirarla (WithdrawnState = 0). Wine 10+ espera ese
// cambio tras XMapWindow; sin el, la ventana queda "en cambio de WM_STATE"
// para siempre: ignora el foco (FocusIn) y aplaza sus cambios de estado.
static void xwm_set_wm_state(xcb_window_t w, uint32_t state) {
  uint32_t v[2] = {state, XCB_WINDOW_NONE};
  xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, w, A_WM_STATE, A_WM_STATE, 32, 2, v);
}

static struct xwin *xwin_find(xcb_window_t id);
// _NET_WM_STATE pedido por el cliente (mensaje a la raiz): el WM confirma
// actualizando la propiedad, que es lo que el cliente espera ver.
static void xwm_net_wm_state(xcb_client_message_event_t *e) {
  uint32_t action = e->data.data32[0];
  xcb_atom_t req[2] = {e->data.data32[1], e->data.data32[2]};
  xcb_atom_t cur[16];
  int n = 0;
  xcb_get_property_reply_t *r = xcb_get_property_reply(
      g_xc, xcb_get_property(g_xc, 0, e->window, A_NET_WM_STATE, XCB_ATOM_ATOM, 0, 16), NULL);
  if (r) {
    int len = xcb_get_property_value_length(r) / 4;
    xcb_atom_t *a = xcb_get_property_value(r);
    for (int i = 0; i < len && n < 16; i++)
      cur[n++] = a[i];
    free(r);
  }
  for (int k = 0; k < 2; k++) {
    if (!req[k])
      continue;
    int at = -1;
    for (int i = 0; i < n; i++)
      if (cur[i] == req[k])
        at = i;
    int want = action == 1 || (action == 2 && at < 0);
    if (want && at < 0 && n < 16)
      cur[n++] = req[k];
    else if (!want && at >= 0)
      cur[at] = cur[--n];
  }
  xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, e->window, A_NET_WM_STATE,
                      XCB_ATOM_ATOM, 32, (uint32_t)n, cur);
  // Maximizar o restaurar desde la propia app.
  int ask = 0, v = 0, hz = 0;
  for (int k = 0; k < 2; k++)
    ask |= req[k] && (req[k] == A_NET_WM_MAXV || req[k] == A_NET_WM_MAXH);
  for (int i = 0; i < n; i++) {
    v |= cur[i] == A_NET_WM_MAXV;
    hz |= cur[i] == A_NET_WM_MAXH;
  }
  struct xwin *xw = xwin_find(e->window);
  struct toplevel *tl = xw && xw->xs ? xw->xs->tl : NULL;
  if (!ask || !tl)
    return;
  if (xw->xs->win_id < 0)
    tl->pending_max = v && hz;
  else if ((v && hz) != tl->maximized)
    win_set_state(xw->xs->win_id, v && hz ? WINSRV_STATE_MAXIMIZE : WINSRV_STATE_RESTORE);
}

// Aurora ha maximizado o restaurado la ventana: que la app lo vea en la suya.
static void xwm_state_changed(struct toplevel *tl) {
  if (!g_xc)
    return;
  xcb_atom_t cur[18];
  int n = 0;
  xcb_get_property_reply_t *r = xcb_get_property_reply(
      g_xc, xcb_get_property(g_xc, 0, tl->xwin, A_NET_WM_STATE, XCB_ATOM_ATOM, 0, 16), NULL);
  if (r) {
    xcb_atom_t *a = xcb_get_property_value(r);
    for (int i = 0; i < xcb_get_property_value_length(r) / 4 && n < 16; i++)
      if (a[i] != A_NET_WM_MAXV && a[i] != A_NET_WM_MAXH)
        cur[n++] = a[i];
    free(r);
  }
  if (tl->maximized) {
    cur[n++] = A_NET_WM_MAXV;
    cur[n++] = A_NET_WM_MAXH;
  }
  xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, tl->xwin, A_NET_WM_STATE,
                      XCB_ATOM_ATOM, 32, (uint32_t)n, cur);
  xcb_flush(g_xc);
}

static xcb_atom_t xatom(const char *name) {
  xcb_intern_atom_cookie_t c = xcb_intern_atom(g_xc, 0, (uint16_t)strlen(name), name);
  xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(g_xc, c, NULL);
  xcb_atom_t a = r ? r->atom : XCB_ATOM_NONE;
  free(r);
  return a;
}

static struct xwin *xwin_find(xcb_window_t id) {
  struct xwin *w;
  wl_list_for_each(w, &g_xwins, link)
    if (w->id == id)
      return w;
  return NULL;
}

static struct wl_client *xwayland_client(void) {
  if (g_xpid <= 0)
    return NULL;
  struct wl_list *list = wl_display_get_client_list(g_display);
  struct wl_list *l;
  for (l = list->next; l != list; l = l->next) {
    struct wl_client *c = wl_client_from_link(l);
    pid_t pid = 0;
    wl_client_get_credentials(c, &pid, NULL, NULL);
    if (pid == g_xpid)
      return c;
  }
  return NULL;
}

static char *xprop_str(xcb_window_t win, xcb_atom_t prop, xcb_atom_t type, int *len) {
  xcb_get_property_cookie_t c = xcb_get_property(g_xc, 0, win, prop, type, 0, 256);
  xcb_get_property_reply_t *r = xcb_get_property_reply(g_xc, c, NULL);
  char *out = NULL;
  if (r && xcb_get_property_value_length(r) > 0) {
    int n = xcb_get_property_value_length(r);
    out = malloc((size_t)n + 1);
    if (out) {
      memcpy(out, xcb_get_property_value(r), (size_t)n);
      out[n] = 0;
      if (len)
        *len = n;
    }
  }
  free(r);
  return out;
}

static uint32_t xprop_u32(xcb_window_t win, xcb_atom_t prop, xcb_atom_t type, uint32_t *out,
                          uint32_t max) {
  uint32_t n = 0;
  xcb_get_property_reply_t *r =
      xcb_get_property_reply(g_xc, xcb_get_property(g_xc, 0, win, prop, type, 0, max), NULL);
  if (r && r->format == 32) {
    n = (uint32_t)xcb_get_property_value_length(r) / 4;
    memcpy(out, xcb_get_property_value(r), (size_t)n * 4);
  }
  free(r);
  return n;
}

// Limites de tamano (WM_NORMAL_HINTS) y ventana de la que cuelga.
static void xwin_read_relations(struct xwin *xw, struct toplevel *tl) {
  uint32_t h[18] = {0};
  uint32_t n = xprop_u32(xw->id, XCB_ATOM_WM_NORMAL_HINTS, XCB_ATOM_WM_SIZE_HINTS, h, 18);
  int mw = 0, mh = 0;
  tl->max_w = tl->max_h = 0;
  if (n >= 9) {
    if (h[0] & 32) { /* PMaxSize */
      tl->max_w = (int)h[7];
      tl->max_h = (int)h[8];
    }
    if (h[0] & 16) { /* PMinSize */
      mw = (int)h[5];
      mh = (int)h[6];
    } else if (n >= 17 && (h[0] & 256)) { /* PBaseSize hace de minimo */
      mw = (int)h[15];
      mh = (int)h[16];
    }
  }
  if (mw != tl->min_w || mh != tl->min_h) {
    tl->min_w = mw;
    tl->min_h = mh;
    tl_push_min(tl);
  }

  uint32_t st[16], tr = 0;
  uint32_t ns = xprop_u32(xw->id, A_NET_WM_STATE, XCB_ATOM_ATOM, st, 16);
  int modal = 0, maxv = 0, maxh = 0;
  for (uint32_t i = 0; i < ns; i++) {
    modal |= st[i] == A_NET_WM_MODAL;
    maxv |= st[i] == A_NET_WM_MAXV;
    maxh |= st[i] == A_NET_WM_MAXH;
  }
  if (xw->xs->win_id < 0) /* estado inicial: nace maximizada */
    tl->pending_max = maxv && maxh;
  int has_tr = xprop_u32(xw->id, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, &tr, 1) == 1;
  xw->transient = has_tr ? tr : 0;
  struct toplevel *parent = NULL;
  struct xwin *pw = has_tr && tr && tr != g_xroot ? xwin_find(tr) : NULL;
  if (pw && pw != xw && pw->xs && pw->xs->tl)
    parent = pw->xs->tl;
  else if (modal || (has_tr && (!tr || tr == g_xroot))) {
    // De toda la app, sin decir de cual: la que se estaba usando (la lista va de
    // la mas nueva a la mas vieja).
    struct toplevel *o;
    if (tl->parent) { /* ya se eligio una: no saltar de ventana en ventana */
      parent = tl->parent;
    } else if (g_kbd_focus && g_kbd_focus != tl && g_kbd_focus->is_x &&
               !strcmp(g_kbd_focus->app_id, tl->app_id)) {
      parent = g_kbd_focus;
    } else {
      wl_list_for_each(o, &g_toplevels, link)
        if (!parent && o != tl && o->is_x && o->xs && o->xs->win_id >= 0 &&
            !strcmp(o->app_id, tl->app_id))
          parent = o;
    }
  }
  tl_set_parent_modal(tl, parent, modal);
}

static void xwin_read_props(struct xwin *xw) {
  if (!xw->xs || !xw->xs->tl)
    return;
  struct toplevel *tl = xw->xs->tl;
  char *t = xprop_str(xw->id, A_NET_WM_NAME, A_UTF8, NULL);
  if (!t)
    t = xprop_str(xw->id, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, NULL);
  if (t) {
    snprintf(tl->title, sizeof(tl->title), "%s", t);
    free(t);
    if (xw->xs->win_id >= 0)
      win_set_title(xw->xs->win_id, tl->title);
  }
  int n = 0;
  char *cls = xprop_str(xw->id, A_WM_CLASS, XCB_ATOM_STRING, &n);
  if (cls) {
    const char *klass = cls + strlen(cls) + 1; /* "instancia\0clase\0" */
    int has_klass = klass < cls + n && *klass;
    // El lanzador del Dock suele llevar la instancia en minusculas ("xclock",
    // StartupWMClass); la clase es "XClock". Se usa la que tenga lanzador para
    // que la ventana cuelgue de su icono; si ninguna, la clase.
    const char *pick = has_launcher(cls) ? cls
                       : (has_klass && has_launcher(klass)) ? klass
                       : has_klass ? klass : cls;
    snprintf(tl->app_id, sizeof(tl->app_id), "%s", pick);
    free(cls);
    if (xw->xs->win_id >= 0 && tl->app_id[0])
      win_set_app_id(xw->xs->win_id, tl->app_id);
  }
  // _NET_WM_ICON: lista de (ancho, alto, pixeles ARGB); se usa el mayor <= 256.
  if (!tl->icon[0] && A_NET_WM_ICON != XCB_ATOM_NONE && !has_launcher(tl->app_id)) {
    xcb_get_property_cookie_t ic = xcb_get_property(g_xc, 0, xw->id, A_NET_WM_ICON,
                                                    XCB_ATOM_CARDINAL, 0, 1 << 18);
    xcb_get_property_reply_t *ir = xcb_get_property_reply(g_xc, ic, NULL);
    if (ir && xcb_get_property_value_length(ir) >= 12) {
      const uint32_t *d = xcb_get_property_value(ir);
      size_t nw = (size_t)xcb_get_property_value_length(ir) / 4;
      size_t pos = 0, best = (size_t)-1;
      uint32_t bw = 0, bh = 0;
      while (pos + 2 <= nw) {
        uint32_t w = d[pos], h = d[pos + 1];
        if (w == 0 || h == 0 || w > 1024 || h > 1024 || pos + 2 + (size_t)w * h > nw)
          break;
        if (w <= 256 && h <= 256 && w * h > bw * bh) {
          best = pos;
          bw = w;
          bh = h;
        }
        pos += 2 + (size_t)w * h;
      }
      if (best != (size_t)-1) {
        char key[32], path[64];
        snprintf(key, sizeof(key), "x11-%x", xw->id);
        if (aw_icon_from_argb(key, d + best + 2, (int)bw, (int)bh, path, sizeof(path))) {
          snprintf(tl->icon, sizeof(tl->icon), "%s", path);
          if (xw->xs->win_id >= 0)
            syscall(ASYS_WIN_SET_ICON, (long)xw->xs->win_id, tl->icon);
        }
      }
    }
    free(ir);
  }
  xcb_get_property_cookie_t pc =
      xcb_get_property(g_xc, 0, xw->id, A_WM_PROTOCOLS, XCB_ATOM_ATOM, 0, 32);
  xcb_get_property_reply_t *pr = xcb_get_property_reply(g_xc, pc, NULL);
  xw->delete_proto = 0;
  xw->take_focus = 0;
  xw->sync_proto = 0;
  if (pr) {
    xcb_atom_t *at = xcb_get_property_value(pr);
    int na = xcb_get_property_value_length(pr) / (int)sizeof(xcb_atom_t);
    for (int i = 0; i < na; i++) {
      if (at[i] == A_DELETE)
        xw->delete_proto = 1;
      if (at[i] == A_TAKE_FOCUS)
        xw->take_focus = 1;
      if (at[i] == A_SYNC_REQUEST)
        xw->sync_proto = 1;
    }
    free(pr);
  }
  uint32_t ctr;
  if (xw->sync_proto && g_xsync_base && !xw->alarm &&
      xprop_u32(xw->id, A_SYNC_COUNTER, XCB_ATOM_CARDINAL, &ctr, 1) >= 1 && ctr) {
    xw->counter = ctr;
    xw->alarm = xcb_generate_id(g_xc);
    // Avisa cada vez que el contador llega a 1, 2, 3...
    uint32_t v[8] = {ctr, XCB_SYNC_VALUETYPE_ABSOLUTE, 0, 1,
                     XCB_SYNC_TESTTYPE_POSITIVE_COMPARISON, 0, 1, 1};
    xcb_sync_create_alarm(g_xc, xw->alarm,
                          XCB_SYNC_CA_COUNTER | XCB_SYNC_CA_VALUE_TYPE | XCB_SYNC_CA_VALUE |
                              XCB_SYNC_CA_TEST_TYPE | XCB_SYNC_CA_DELTA | XCB_SYNC_CA_EVENTS,
                          v);
    xw->sync_serial = 0;
  }
  xwin_read_relations(xw, tl);
}

// ---- Redimension sin fotogramas a medias ----------------------------------
// Al cambiar de tamano una ventana X11, Xwayland estrena un buffer vacio y lo
// ensenaria asi (negro) hasta que la app pinte. Se retienen sus commits: con
// _NET_WM_SYNC_REQUEST hasta que la app avisa de que ha terminado; sin el, un par
// de fotogramas, que es lo que tarda una app normal.
#define HOLD_SYNC_MS 1000
#define HOLD_BLIND_MS 40
static void xwin_allow_commits(struct xwin *xw, uint32_t allow) {
  xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, xw->id, A_ALLOW_COMMITS,
                      XCB_ATOM_CARDINAL, 32, 1, &allow);
}

static void xwin_release(struct xwin *xw) {
  if (!xw->hold)
    return;
  xw->hold = 0;
  xwin_allow_commits(xw, 1);
  xcb_flush(g_xc);
}

static void xwin_resize(struct xwin *xw, int w, int h) {
  if (xw->xs && xw->xs->surface && xw->xs->surface->has_content) {
    xw->hold = 1;
    xwin_allow_commits(xw, 0);
    if (xw->sync_proto && xw->alarm) {
      xw->sync_serial++;
      xcb_client_message_event_t ev = {0};
      ev.response_type = XCB_CLIENT_MESSAGE;
      ev.format = 32;
      ev.window = xw->id;
      ev.type = A_WM_PROTOCOLS;
      ev.data.data32[0] = A_SYNC_REQUEST;
      ev.data.data32[1] = XCB_CURRENT_TIME;
      ev.data.data32[2] = (uint32_t)xw->sync_serial;
      ev.data.data32[3] = (uint32_t)(xw->sync_serial >> 32);
      xcb_send_event(g_xc, 0, xw->id, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
      xw->hold_until = now_ms() + HOLD_SYNC_MS;
    } else {
      xw->hold_until = now_ms() + HOLD_BLIND_MS;
    }
  }
  uint32_t v[2] = {(uint32_t)w, (uint32_t)h};
  xcb_configure_window(g_xc, xw->id, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, v);
  xw->w = w;
  xw->h = h;
}

static void xwm_alarm(const xcb_sync_alarm_notify_event_t *e) {
  struct xwin *w;
  uint64_t v = ((uint64_t)(uint32_t)e->counter_value.hi << 32) | e->counter_value.lo;
  wl_list_for_each(w, &g_xwins, link)
    if (w->alarm == e->alarm && e->state != XCB_SYNC_ALARMSTATE_DESTROYED &&
        v >= w->sync_serial)
      xwin_release(w);
}

static int xwm_resize_busy(const struct toplevel *tl) {
  struct xwin *xw = g_xc ? xwin_find(tl->xwin) : NULL;
  return xw && xw->hold;
}

// Apps que no contestan a tiempo: se ensena lo que tengan.
static void xwm_resize_tick(void) {
  struct xwin *w;
  if (!g_xc)
    return;
  wl_list_for_each(w, &g_xwins, link)
    if (w->hold && (int32_t)(now_ms() - w->hold_until) >= 0)
      xwin_release(w);
}

// Posicion en pantalla de un menu X11. Si su ventana se ve reducida, el menu
// cuelga del punto que se ve, no del que cree la app.
static void xwin_or_pos(struct xwin *xw) {
  struct xsurf *xs = xw->xs, *o = g_kbd_focus && g_kbd_focus->is_x ? g_kbd_focus->xs : NULL;
  xs->wx = xw->x;
  xs->wy = xw->y;
  struct xwin *ow = o && o->fit > 0 ? xwin_find(o->tl->xwin) : NULL;
  if (ow) {
    xs->wx = o->wx + (int)((xw->x - ow->x) * o->fit);
    xs->wy = o->wy + (int)((xw->y - ow->y) * o->fit);
  }
}

// X11 no deja que el puntero salga de la pantalla, y una ventana que se ensena
// reducida mide mas que ella: se corre la ventana X (no la que se ve) hasta que
// el punto `rx, ry` de su contenido quede dentro.
static void xwm_reach(struct xsurf *xs, int rx, int ry) {
  struct xwin *xw = g_xc ? xwin_find(xs->tl->xwin) : NULL;
  if (!xw)
    return;
  int x = xw->x, y = xw->y;
  if (x + rx < 0 || x + rx >= OUT_W) x = OUT_W / 2 - rx;
  if (y + ry < 0 || y + ry >= OUT_H) y = OUT_H / 2 - ry;
  if (x == xw->x && y == xw->y)
    return;
  uint32_t v[2] = {(uint32_t)x, (uint32_t)y};
  xcb_configure_window(g_xc, xw->id, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, v);
  xw->x = x;
  xw->y = y;
  // Que este movida antes de que le llegue el puntero (van por sockets distintos).
  free(xcb_get_input_focus_reply(g_xc, xcb_get_input_focus(g_xc), NULL));
}

// Une la ventana X con su superficie Wayland (WL_SURFACE_ID).
static void xwin_bind(struct xwin *xw) {
  if (!xw->surf_id)
    return;
  struct wl_client *xc = xwayland_client();
  if (!xc)
    return;
  struct wl_resource *r = wl_client_get_object(xc, xw->surf_id);
  if (!r || !wl_resource_instance_of(r, &wl_surface_interface, &surface_impl))
    return;
  struct surface *s = wl_resource_get_user_data(r);
  if (s->xs && s->xs == xw->xs)
    return;
  if (s->xs)
    return; /* la superficie ya tiene otro rol */
  struct xsurf *xs = xw->xs;
  if (!xs) {
    xs = calloc(1, sizeof(*xs));
    struct toplevel *tl = xw->or_ ? NULL : calloc(1, sizeof(*tl));
    if (!xs || (!xw->or_ && !tl)) {
      free(xs);
      free(tl);
      return;
    }
    xs->win_id = -1;
    xs->configured_sent = 1;
    if (xw->or_) {
      xs->is_popup = 1;
      xs->x_or = 1;
    } else {
      tl->is_x = 1;
      tl->ssd = 1;
      tl->xwin = xw->id;
      tl->client = xc;
      tl->xs = xs;
      xs->tl = tl;
      snprintf(tl->title, sizeof(tl->title), "X11");
      wl_list_insert(&g_toplevels, &tl->link);
    }
    xw->xs = xs;
  }
  xs->surface = s;
  s->xs = xs;
  if (xw->or_)
    xwin_or_pos(xw);
  fprintf(stderr, "[aurora-wayland] X11 0x%x -> superficie %u (%s)\n", xw->id,
          xw->surf_id, xw->or_ ? "override-redirect" : "ventana");
  xwin_read_props(xw);
  struct xwin *o;
  wl_list_for_each(o, &g_xwins, link) /* dialogos abiertos antes que su ventana */
    if (o->transient == xw->id && o->xs && o->xs->tl && !o->xs->tl->parent)
      xwin_read_relations(o, o->xs->tl);
  if (s->has_content)
    root_update(s, (rc_t){0, 0, s->dw, s->dh});
}

// Reintenta enlazar las ventanas X11 cuyo WL_SURFACE_ID llego antes de que
// existiera su superficie Wayland (carrera entre los dos sockets de Xwayland).
static void xwin_bind_pending(struct wl_client *created_by) {
  if (!g_xc || created_by != xwayland_client())
    return;
  struct xwin *w;
  wl_list_for_each(w, &g_xwins, link)
    if (w->surf_id && !w->xs)
      xwin_bind(w);
}

static void xwin_unmap(struct xwin *xw) {
  xwin_release(xw);
  xw->mapped = 0;
  xw->surf_id = 0;
  if (!xw->xs)
    return;
  xs_unmap(xw->xs);
  if (xw->xs->surface) {
    xw->xs->surface->xs = NULL;
    xw->xs->surface = NULL;
  }
}

static void xwin_free(struct xwin *xw) {
  xw->hold = 0; /* la ventana X ya no existe */
  if (xw->alarm && g_xc)
    xcb_sync_destroy_alarm(g_xc, xw->alarm);
  xwin_unmap(xw);
  if (xw->xs) {
    if (xw->xs->tl) {
      tl_forget(xw->xs->tl);
      wl_list_remove(&xw->xs->tl->link);
      if (g_kbd_focus == xw->xs->tl)
        g_kbd_focus = NULL;
      free(xw->xs->tl);
    }
    free(xw->xs);
  }
  wl_list_remove(&xw->link);
  free(xw);
}

// Pone la ventana X en su posicion de pantalla real (origen del contenido).
static void xwm_sync_pos(struct xsurf *xs) {
  if (!g_xc || !xs->tl)
    return;
  uint32_t v[2] = {(uint32_t)xs->wx, (uint32_t)xs->wy};
  xcb_configure_window(g_xc, xs->tl->xwin,
                       XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, v);
  struct xwin *xw = xwin_find(xs->tl->xwin);
  if (xw) {
    xw->x = xs->wx;
    xw->y = xs->wy;
  }
  xcb_flush(g_xc);
}

// En X11 cualquier app puede colgar ventanas de otra (WM_TRANSIENT_FOR): la
// propiedad dice a los programas de Aurora que ventana suya es esta.
static void xwm_export(struct xsurf *xs) {
  if (!g_xc)
    return;
  uint32_t id = (uint32_t)xs->win_id;
  win_set_state(xs->win_id, WINSRV_STATE_EXPORT);
  xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, xs->tl->xwin, A_AURORA_WINDOW,
                      XCB_ATOM_CARDINAL, 32, 1, &id);
  xcb_flush(g_xc);
}

static void xwm_toplevel_configure(struct toplevel *tl, int w, int h) {
  if (!g_xc)
    return;
  struct xwin *xw = xwin_find(tl->xwin);
  if (!xw)
    return;
  if (w > 0 && h > 0 && (w != xw->w || h != xw->h))
    xwin_resize(xw, w, h);
  if (tl->activated) {
    // Clientes con WM_TAKE_FOCUS (Wine pone input=False en WM_HINTS) solo se
    // activan cuando el WM se lo ofrece con ese mensaje.
    if (xw->take_focus) {
      xcb_client_message_event_t ev = {0};
      ev.response_type = XCB_CLIENT_MESSAGE;
      ev.format = 32;
      ev.window = xw->id;
      ev.type = A_WM_PROTOCOLS;
      ev.data.data32[0] = A_TAKE_FOCUS;
      ev.data.data32[1] = XCB_CURRENT_TIME;
      xcb_send_event(g_xc, 0, xw->id, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
    }
    xcb_set_input_focus(g_xc, XCB_INPUT_FOCUS_POINTER_ROOT, xw->id, XCB_CURRENT_TIME);
    xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, g_xroot, A_NET_ACTIVE_WINDOW,
                        XCB_ATOM_WINDOW, 32, 1, &xw->id);
  }
  xcb_flush(g_xc);
}

// La ventana activa va encima también en el orden de X11: Xwayland reparte los
// clics por ese orden, y con dos ventanas X11 solapadas (xterm detrás de otra)
// los recibía la de atrás.
static void xwm_raise(struct toplevel *tl) {
  if (!g_xc)
    return;
  // Como en el compositor: el grupo sube entero, los padres debajo.
  struct toplevel *chain[16], *o;
  int n = 0;
  for (o = tl; o && n < 16; o = o->parent)
    chain[n++] = o;
  uint32_t above = XCB_STACK_MODE_ABOVE;
  while (n--)
    if (chain[n]->is_x)
      xcb_configure_window(g_xc, chain[n]->xwin, XCB_CONFIG_WINDOW_STACK_MODE, &above);
  wl_list_for_each_reverse(o, &g_toplevels, link)
    if (o->is_x && o->parent == tl)
      xcb_configure_window(g_xc, o->xwin, XCB_CONFIG_WINDOW_STACK_MODE, &above);
  xcb_flush(g_xc);
}

static void xwm_close(struct toplevel *tl) {
  if (!g_xc)
    return;
  struct xwin *xw = xwin_find(tl->xwin);
  if (!xw)
    return;
  if (xw->delete_proto) {
    xcb_client_message_event_t ev = {0};
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = xw->id;
    ev.type = A_WM_PROTOCOLS;
    ev.data.data32[0] = A_DELETE;
    ev.data.data32[1] = XCB_CURRENT_TIME;
    xcb_send_event(g_xc, 0, xw->id, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
  } else {
    xcb_kill_client(g_xc, xw->id);
  }
  xcb_flush(g_xc);
}


// ---------------------------------------------------------------------------
// Portapapeles X11 <-> Wayland (CLIPBOARD y PRIMARY; texto, HTML, imagenes...)
//
// Con Xwayland en modo -wm el puente de selecciones lo hace el gestor de
// ventanas (como el xwm de Weston): una ventana propia (g_selwin) hace de
// propietario/solicitante X11. Hay dos canales con la misma mecanica:
//   CLIPBOARD <-> wl_data_device (g_selection)
//   PRIMARY   <-> zwp_primary_selection_v1 (g_primary)
//   X11 -> Wayland: XFixes avisa de un nuevo propietario; se pide TARGETS y se
//     ofrece a los clientes Wayland una fuente "x_origin" con los mimes
//     equivalentes; al pedir un mime (offer.receive) se hace ConvertSelection y
//     el contenido de la propiedad se vuelca al fd del cliente.
//   Wayland -> X11: al fijar un cliente Wayland su seleccion, g_selwin pasa a ser
//     propietaria de la seleccion; a cada SelectionRequest se pide el dato a la
//     fuente por un pipe y se devuelve como propiedad.
// ---------------------------------------------------------------------------
static xcb_window_t g_selwin;
static xcb_atom_t A_TARGETS, A_TEXT_ATOM, A_TIMESTAMP;
static uint8_t g_xfixes_base;
#define XSEL_MAX (64u << 20)      /* tope de un dato (imágenes incluidas) */
#define XSEL_CHUNK (128u * 1024)  /* más que esto se manda a X11 por trozos (INCR) */
#define XSEL_TIMEOUT 10000        /* ms sin avanzar: se abandona */

struct xchan {
  xcb_atom_t atom;                /* CLIPBOARD o PRIMARY */
  xcb_atom_t prop;                /* propiedad de g_selwin donde llega TARGETS */
  struct data_source **sel;       /* seleccion Wayland equivalente */
  void (*to_focus)(void);         /* reenvia la seleccion Wayland al cliente enfocado */
  struct data_source *xsrc;       /* fuente "x_origin" vigente */
  int we_own;                     /* g_selwin es propietaria en X11 */
  int pending_targets;
  xcb_timestamp_t stamp;          /* desde cuándo lo es */
};
static struct xchan g_xch[XSEL_NCHAN] = {
    [XSEL_CLIPBOARD] = {.sel = &g_selection, .to_focus = selection_send_to_focus},
    [XSEL_PRIMARY] = {.sel = &g_primary, .to_focus = primary_send_to_focus},
};
static xcb_atom_t A_INCR, A_XFER;
static struct wl_list g_xin;  /* struct xin.link: X11 -> Wayland en curso */
static struct wl_list g_xout; /* struct xreq.link: Wayland -> X11 en curso */

static struct xchan *xch_by_atom(xcb_atom_t a) {
  for (int i = 0; i < XSEL_NCHAN; i++)
    if (g_xch[i].atom && g_xch[i].atom == a)
      return &g_xch[i];
  return NULL;
}

// El tipo STRING de X11 es Latin-1; Wayland y Aurora usan UTF-8.
static uint8_t *latin1_to_utf8(const uint8_t *d, size_t n, size_t *out) {
  uint8_t *b = malloc(n * 2 + 1);
  size_t o = 0;
  for (size_t i = 0; b && i < n; i++) {
    if (d[i] < 0x80) {
      b[o++] = d[i];
    } else {
      b[o++] = 0xC0 | (d[i] >> 6);
      b[o++] = 0x80 | (d[i] & 0x3F);
    }
  }
  *out = o;
  return b;
}
static size_t utf8_to_latin1(uint8_t *d, size_t n) { /* en el sitio */
  size_t o = 0;
  for (size_t i = 0; i < n;) {
    uint8_t c = d[i++];
    if (c >= 0x80) {
      int two = (c == 0xC2 || c == 0xC3) && i < n;
      uint8_t v = two ? (uint8_t)((c << 6) | (d[i] & 0x3F)) : '?';
      while (i < n && (d[i] & 0xC0) == 0x80)
        i++;
      c = v;
    }
    d[o++] = c;
  }
  return o;
}

static int mime_is_text(const char *m) {
  return !strcasecmp(m, "text/plain;charset=utf-8") || !strcmp(m, "text/plain") ||
         !strcmp(m, "UTF8_STRING") || !strcmp(m, "STRING") || !strcmp(m, "TEXT");
}

static int src_has_mime(const struct data_source *s, const char *m) {
  const char *p = s->mimes.data;
  size_t left = s->mimes.size;
  while (left > 0) {
    size_t n = strnlen(p, left);
    if (!strcmp(p, m))
      return 1;
    p += n + 1;
    left -= (n + 1 > left) ? left : n + 1;
  }
  return 0;
}

// --- X11 -> Wayland ---------------------------------------------------------
static void xsrc_clear(struct xchan *ch) {
  if (ch->xsrc) {
    offers_forget(ch->xsrc);
    if (*ch->sel == ch->xsrc)
      *ch->sel = NULL;
    wl_array_release(&ch->xsrc->mimes);
    free(ch->xsrc);
    ch->xsrc = NULL;
  }
}

// Una copia de X11 hacia el fd de un cliente Wayland. Cada una tiene su ventana
// solicitante: puede haber varias a la vez (la app que pega y el portapapeles
// nativo) y los datos grandes llegan por trozos (INCR, ICCCM 2.7.2).
struct xin {
  struct wl_list link;
  xcb_window_t win;
  int fd, latin1, incr, busy; /* busy: hay un trozo a medio escribir en fd */
  uint8_t *buf;
  size_t len, off;
  struct wl_event_source *src, *timer;
};

static int x_is_ours(xcb_window_t w) {
  const xcb_setup_t *st = xcb_get_setup(g_xc);
  return (w & ~st->resource_id_mask) == st->resource_id_base;
}

static void xin_end(struct xin *x) {
  wl_list_remove(&x->link);
  if (x->src)
    wl_event_source_remove(x->src);
  if (x->timer)
    wl_event_source_remove(x->timer);
  if (g_xc) {
    xcb_destroy_window(g_xc, x->win);
    xcb_flush(g_xc);
  }
  close(x->fd);
  free(x->buf);
  free(x);
}
static int xin_timeout(void *data) {
  xin_end(data);
  return 0;
}

static int xin_write(int fd, uint32_t mask, void *data) {
  struct xin *x = data;
  if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) { /* el que pegaba se fue */
    xin_end(x);
    return 0;
  }
  while (x->off < x->len) {
    ssize_t n = write(fd, x->buf + x->off, x->len - x->off);
    if (n > 0) {
      x->off += (size_t)n;
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && errno == EAGAIN) {
      wl_event_source_timer_update(x->timer, XSEL_TIMEOUT);
      return 0;
    }
    xin_end(x);
    return 0;
  }
  if (!x->busy)
    return 0;
  x->busy = 0;
  if (!x->incr) {
    xin_end(x);
    return 0;
  }
  wl_event_source_fd_update(x->src, 0);
  wl_event_source_timer_update(x->timer, XSEL_TIMEOUT);
  xcb_delete_property(g_xc, x->win, A_XFER); /* listo para el siguiente trozo */
  xcb_flush(g_xc);
  return 0;
}

// Hay datos en la propiedad: se leen y se empiezan a volcar al fd.
static void xin_take(struct xin *x) {
  xcb_get_property_reply_t *r = xcb_get_property_reply(
      g_xc, xcb_get_property(g_xc, 0, x->win, A_XFER, XCB_GET_PROPERTY_TYPE_ANY, 0, 0x1fffffff),
      NULL);
  if (r && r->type == A_INCR && !x->incr) {
    free(r);
    x->incr = 1;
    wl_event_source_timer_update(x->timer, XSEL_TIMEOUT);
    xcb_delete_property(g_xc, x->win, A_XFER); /* el dueño empieza a mandar */
    xcb_flush(g_xc);
    return;
  }
  size_t n = r ? (size_t)xcb_get_property_value_length(r) : 0;
  free(x->buf);
  x->buf = NULL;
  x->len = x->off = 0;
  if (n && x->latin1) {
    x->buf = latin1_to_utf8(xcb_get_property_value(r), n, &x->len);
  } else if (n && (x->buf = malloc(n))) {
    memcpy(x->buf, xcb_get_property_value(r), n);
    x->len = n;
  }
  free(r);
  if (!x->buf) { /* vacío: fin (también el de INCR) */
    xin_end(x);
    return;
  }
  x->busy = 1;
  wl_event_source_timer_update(x->timer, XSEL_TIMEOUT);
  if (!x->src)
    x->src = wl_event_loop_add_fd(g_loop, x->fd, WL_EVENT_WRITABLE, xin_write, x);
  else
    wl_event_source_fd_update(x->src, WL_EVENT_WRITABLE);
  if (!x->src)
    xin_end(x);
}

// Pide `mime` al dueño X11 de la selección; el dato acaba en `fd`, que se cierra.
static void xsel_request(int chi, const char *mime, int fd) {
  struct xchan *ch = &g_xch[chi];
  struct xin *x = g_xc && g_selwin && ch->xsrc ? calloc(1, sizeof(*x)) : NULL;
  if (!x) {
    close(fd);
    return;
  }
  int text = mime_is_text(mime);
  xcb_atom_t t = text && ch->xsrc->x_text ? ch->xsrc->x_text : xatom(mime);
  x->latin1 = text && ch->xsrc->x_text == XCB_ATOM_STRING;
  x->fd = fd;
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
  x->win = xcb_generate_id(g_xc);
  uint32_t em = XCB_EVENT_MASK_PROPERTY_CHANGE;
  xcb_create_window(g_xc, XCB_COPY_FROM_PARENT, x->win, g_xroot, -10, -10, 1, 1, 0,
                    XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &em);
  wl_list_insert(&g_xin, &x->link);
  x->timer = wl_event_loop_add_timer(g_loop, xin_timeout, x);
  wl_event_source_timer_update(x->timer, XSEL_TIMEOUT);
  xcb_convert_selection(g_xc, x->win, ch->atom, t, A_XFER, XCB_CURRENT_TIME);
  xcb_flush(g_xc);
}

// Cambia la selección Wayland del canal por la del cliente X11 (o por nada).
static void xsel_publish(struct xchan *ch, struct data_source *n) {
  struct data_source *was = ch->xsrc;
  if (ch == &g_xch[XSEL_CLIPBOARD]) {
    native_clip_poll();
    ch->xsrc = n;
    selection_set(n);
    native_clip_pull(n); /* también para las apps nativas */
  } else {
    struct data_source *old = g_primary;
    ch->xsrc = n;
    g_primary = n;
    if (old && old->res)
      zwp_primary_selection_source_v1_send_cancelled(old->res);
    primary_send_to_focus();
  }
  if (was) {
    offers_forget(was);
    wl_array_release(&was->mimes);
    free(was);
  }
}

static void src_add_mime(struct data_source *s, const char *m) {
  if (src_has_mime(s, m))
    return;
  size_t n = strlen(m) + 1;
  char *p = wl_array_add(&s->mimes, n);
  if (p)
    memcpy(p, m, n);
}

// Respuesta a TARGETS: qué formatos tiene el nuevo dueño X11.
static void xsel_targets(struct xchan *ch, xcb_atom_t prop) {
  ch->pending_targets = 0;
  struct data_source *s = calloc(1, sizeof(*s));
  if (!s)
    return;
  s->x_origin = 1;
  s->chan = (int)(ch - g_xch);
  wl_array_init(&s->mimes);
  xcb_get_property_reply_t *r =
      prop == XCB_ATOM_NONE ? NULL
                            : xcb_get_property_reply(g_xc, xcb_get_property(g_xc, 1, g_selwin, ch->prop,
                                                                            XCB_ATOM_ATOM, 0, 256), NULL);
  if (r) {
    xcb_atom_t *at = xcb_get_property_value(r);
    int na = xcb_get_property_value_length(r) / (int)sizeof(xcb_atom_t);
    xcb_get_atom_name_cookie_t ck[256];
    for (int i = 0; i < na; i++) {
      if (at[i] == A_UTF8)
        s->x_text = A_UTF8;
      else if ((at[i] == XCB_ATOM_STRING || at[i] == A_TEXT_ATOM) && !s->x_text)
        s->x_text = XCB_ATOM_STRING;
      ck[i] = xcb_get_atom_name(g_xc, at[i]);
    }
    if (s->x_text) {
      src_add_mime(s, "text/plain;charset=utf-8");
      src_add_mime(s, "text/plain");
      src_add_mime(s, "UTF8_STRING");
    }
    for (int i = 0; i < na; i++) { /* text/html, image/png... tal cual */
      xcb_get_atom_name_reply_t *nr = xcb_get_atom_name_reply(g_xc, ck[i], NULL);
      char name[128];
      int nl = nr ? xcb_get_atom_name_name_length(nr) : 0;
      if (nl > 0 && nl < (int)sizeof(name)) {
        memcpy(name, xcb_get_atom_name_name(nr), (size_t)nl);
        name[nl] = 0;
        if (strchr(name, '/') && strncmp(name, "chromium/x-internal", 19))
          src_add_mime(s, name);
      }
      free(nr);
    }
    free(r);
  } else { /* cliente X11 antiguo, sin TARGETS: se supone texto */
    s->x_text = XCB_ATOM_STRING;
    src_add_mime(s, "text/plain;charset=utf-8");
    src_add_mime(s, "text/plain");
  }
  if (!s->mimes.size) {
    wl_array_release(&s->mimes);
    free(s);
    s = NULL;
  }
  if (g_debug)
    fprintf(stderr, "[aurora-wayland] seleccion X11 %s -> Wayland (%s)\n",
            ch == &g_xch[XSEL_PRIMARY] ? "PRIMARY" : "CLIPBOARD", s ? "con datos" : "vacia");
  xsel_publish(ch, s);
}

static void xsel_notify_x11(xcb_selection_notify_event_t *ev) {
  if (ev->requestor == g_selwin) {
    struct xchan *ch = xch_by_atom(ev->selection);
    if (ch && ev->target == A_TARGETS && ch->pending_targets)
      xsel_targets(ch, ev->property);
    return;
  }
  struct xin *x;
  wl_list_for_each(x, &g_xin, link)
    if (x->win == ev->requestor) {
      if (ev->property == XCB_ATOM_NONE)
        xin_end(x);
      else
        xin_take(x);
      return;
    }
}

static void xsel_owner_changed(xcb_xfixes_selection_notify_event_t *ev) {
  struct xchan *ch = xch_by_atom(ev->selection);
  if (!ch)
    return;
  if (g_debug)
    fprintf(stderr, "[aurora-wayland] dueño X11 de %s: 0x%x%s, copia en %u, ahora %u\n",
            ch == &g_xch[XSEL_PRIMARY] ? "PRIMARY" : "CLIPBOARD", ev->owner,
            ev->owner == g_selwin ? " (nosotros)" : "", ev->selection_timestamp, ev->timestamp);
  if (ev->owner == g_selwin) {
    ch->stamp = ev->selection_timestamp;
    return;
  }
  ch->pending_targets = 0;
  if (ev->owner == XCB_NONE) { /* el cliente X solto la seleccion o se cerro */
    if (ch->xsrc && *ch->sel == ch->xsrc) {
      xsrc_clear(ch);
      if (ch == &g_xch[XSEL_CLIPBOARD])
        selection_lost();
      else
        ch->to_focus();
    }
    return;
  }
  ch->we_own = 0;
  ch->pending_targets = 1;
  xcb_convert_selection(g_xc, g_selwin, ch->atom, A_TARGETS, ch->prop, XCB_CURRENT_TIME);
  xcb_flush(g_xc);
}

// --- Wayland -> X11 ---------------------------------------------------------
struct xreq {
  struct wl_list link;
  xcb_window_t requestor;
  xcb_atom_t selection, target, property, type;
  xcb_timestamp_t time;
  int fd;
  int incr; /* mandando a trozos: cada uno sale cuando el cliente borra el anterior */
  uint8_t *buf;
  size_t len, cap, off;
  struct wl_event_source *src, *timer;
};

static void xsel_send_notify(const struct xreq *q, xcb_atom_t prop) {
  xcb_selection_notify_event_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.response_type = XCB_SELECTION_NOTIFY;
  ev.time = q->time;
  ev.requestor = q->requestor;
  ev.selection = q->selection;
  ev.target = q->target;
  ev.property = prop;
  xcb_send_event(g_xc, 0, q->requestor, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
  xcb_flush(g_xc);
}

static void xreq_end(struct xreq *q) {
  wl_list_remove(&q->link);
  if (q->src) wl_event_source_remove(q->src);
  if (q->timer) wl_event_source_remove(q->timer);
  if (q->fd >= 0) close(q->fd);
  free(q->buf);
  free(q);
}

static int xreq_timeout(void *data) {
  struct xreq *q = data;
  if (g_xc && !q->incr)
    xsel_send_notify(q, XCB_ATOM_NONE);
  xreq_end(q);
  return 0;
}

// Ya están todos los datos en q->buf: se entregan al cliente X11.
static void xreq_deliver(struct xreq *q) {
  if (q->src) {
    wl_event_source_remove(q->src);
    q->src = NULL;
  }
  if (q->target == XCB_ATOM_STRING)
    q->len = utf8_to_latin1(q->buf, q->len);
  if (q->len <= XSEL_CHUNK) {
    xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, q->requestor, q->property, q->type, 8,
                        (uint32_t)q->len, q->buf ? q->buf : (const uint8_t *)"");
    xsel_send_notify(q, q->property);
    xreq_end(q);
    return;
  }
  q->incr = 1;
  uint32_t em = XCB_EVENT_MASK_PROPERTY_CHANGE, total = (uint32_t)q->len;
  xcb_change_window_attributes(g_xc, q->requestor, XCB_CW_EVENT_MASK, &em);
  xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, q->requestor, q->property, A_INCR, 32, 1, &total);
  wl_event_source_timer_update(q->timer, XSEL_TIMEOUT);
  xsel_send_notify(q, q->property);
}

// PropertyNotify que toca a una copia por trozos (en cualquier sentido).
static int xsel_property(xcb_property_notify_event_t *e) {
  if (x_is_ours(e->window)) {
    struct xin *x;
    wl_list_for_each(x, &g_xin, link)
      if (x->win == e->window) {
        if (e->atom == A_XFER && e->state == XCB_PROPERTY_NEW_VALUE && x->incr && !x->busy)
          xin_take(x);
        break;
      }
    return 1;
  }
  if (e->state != XCB_PROPERTY_DELETE)
    return 0;
  struct xreq *q;
  wl_list_for_each(q, &g_xout, link) {
    if (!q->incr || q->requestor != e->window || q->property != e->atom)
      continue;
    size_t n = q->len - q->off;
    if (n > XSEL_CHUNK)
      n = XSEL_CHUNK;
    xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, q->requestor, q->property, q->type, 8,
                        (uint32_t)n, q->buf + q->off); /* el último va vacío: fin */
    xcb_flush(g_xc);
    q->off += n;
    if (n == 0)
      xreq_end(q);
    else
      wl_event_source_timer_update(q->timer, XSEL_TIMEOUT);
    return 1;
  }
  return 0;
}

static void xsel_abort_all(void) {
  struct xin *x, *xt;
  wl_list_for_each_safe(x, xt, &g_xin, link)
    xin_end(x);
  struct xreq *q, *qt;
  wl_list_for_each_safe(q, qt, &g_xout, link)
    xreq_end(q);
}

static int xreq_read(int fd, uint32_t mask, void *data) {
  struct xreq *q = data;
  (void)mask;
  for (;;) {
    if (q->len == q->cap) {
      size_t nc = q->cap ? q->cap * 2 : 16384;
      uint8_t *nb = nc <= XSEL_MAX ? realloc(q->buf, nc) : NULL;
      if (!nb) {
        xreq_timeout(q);
        return 0;
      }
      q->buf = nb;
      q->cap = nc;
    }
    ssize_t n = read(fd, q->buf + q->len, q->cap - q->len);
    if (n > 0) {
      q->len += (size_t)n;
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && errno == EAGAIN) {
      wl_event_source_timer_update(q->timer, XSEL_TIMEOUT);
      return 0;
    }
    if (n < 0) {
      xreq_timeout(q);
      return 0;
    }
    break; /* fin de fichero */
  }
  xreq_deliver(q);
  return 0;
}

static void xsel_reply_targets(struct xchan *ch, struct data_source *s, struct xreq *base) {
  xcb_atom_t at[64];
  int n = 0;
  at[n++] = A_TARGETS;
  if (ch->stamp)
    at[n++] = A_TIMESTAMP;
  if (text_mime(s)) {
    at[n++] = A_UTF8;
    at[n++] = XCB_ATOM_STRING;
    at[n++] = A_TEXT_ATOM;
  }
  const char *p = s->mimes.data;
  size_t left = s->mimes.size;
  while (left > 0 && n < 64) {
    size_t l = strnlen(p, left);
    if (strchr(p, '/'))
      at[n++] = xatom(p);
    p += l + 1;
    left -= (l + 1 > left) ? left : l + 1;
  }
  xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, base->requestor, base->property,
                      XCB_ATOM_ATOM, 32, (uint32_t)n, at);
  xsel_send_notify(base, base->property);
}

static void xsel_selection_request(xcb_selection_request_event_t *e) {
  struct xreq base = {.requestor = e->requestor, .selection = e->selection, .target = e->target,
                      .property = e->property ? e->property : e->target, .time = e->time, .fd = -1};
  struct xchan *ch = xch_by_atom(e->selection);
  if (ch == &g_xch[XSEL_CLIPBOARD])
    native_clip_poll();
  struct data_source *s = ch ? *ch->sel : NULL;
  if (!s || s->x_origin) {
    xsel_send_notify(&base, XCB_ATOM_NONE);
    return;
  }
  if (e->target == A_TARGETS) {
    xsel_reply_targets(ch, s, &base);
    return;
  }
  if (e->target == A_TIMESTAMP && ch->stamp) {
    xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, e->requestor, base.property,
                        XCB_ATOM_INTEGER, 32, 1, &ch->stamp);
    xsel_send_notify(&base, base.property);
    return;
  }
  char name[128] = "";
  const char *mime = NULL;
  base.type = e->target;
  if (e->target == A_UTF8 || e->target == XCB_ATOM_STRING || e->target == A_TEXT_ATOM) {
    mime = text_mime(s);
    if (e->target == A_TEXT_ATOM)
      base.type = A_UTF8;
  } else { /* un tipo MIME tal cual (text/html, image/png...) */
    xcb_get_atom_name_reply_t *nr =
        xcb_get_atom_name_reply(g_xc, xcb_get_atom_name(g_xc, e->target), NULL);
    int nl = nr ? xcb_get_atom_name_name_length(nr) : 0;
    if (nl > 0 && nl < (int)sizeof(name))
      memcpy(name, xcb_get_atom_name_name(nr), (size_t)nl);
    free(nr);
    mime = name[0] && src_has_mime(s, name) ? name : NULL;
  }
  int pfd[2];
  struct xreq *q = mime ? calloc(1, sizeof(*q)) : NULL;
  if (!q || pipe2(pfd, O_CLOEXEC) < 0) {
    free(q);
    xsel_send_notify(&base, XCB_ATOM_NONE);
    return;
  }
  *q = base;
  q->fd = pfd[0];
  wl_list_insert(&g_xout, &q->link);
  fcntl(pfd[0], F_SETFL, fcntl(pfd[0], F_GETFL) | O_NONBLOCK);
  if (s->native) {
    native_clip_write(pfd[1]); /* lo cierra */
  } else {
    if (ch == &g_xch[XSEL_PRIMARY])
      zwp_primary_selection_source_v1_send_send(s->res, mime, pfd[1]);
    else
      wl_data_source_send_send(s->res, mime, pfd[1]);
    wl_client_flush(wl_resource_get_client(s->res));
    close(pfd[1]);
  }
  q->timer = wl_event_loop_add_timer(g_loop, xreq_timeout, q);
  wl_event_source_timer_update(q->timer, XSEL_TIMEOUT);
  q->src = wl_event_loop_add_fd(g_loop, q->fd, WL_EVENT_READABLE, xreq_read, q);
}

// La seleccion Wayland del canal cambio por una accion de un cliente Wayland
// (o se vacio).
static void xsel_wayland_changed(int chi) {
  struct xchan *ch = &g_xch[chi];
  if (!g_xc || !g_selwin)
    return;
  if (*ch->sel && !(*ch->sel)->x_origin) {
    xcb_set_selection_owner(g_xc, g_selwin, ch->atom, XCB_CURRENT_TIME);
    ch->we_own = 1;
    xcb_flush(g_xc);
  } else if (!*ch->sel && ch->we_own) {
    xcb_set_selection_owner(g_xc, XCB_NONE, ch->atom, XCB_CURRENT_TIME);
    ch->we_own = 0;
    xcb_flush(g_xc);
  }
}

static void xsel_init(void) {
  g_xch[XSEL_CLIPBOARD].atom = xatom("CLIPBOARD");
  g_xch[XSEL_CLIPBOARD].prop = xatom("_AURORA_SELECTION");
  g_xch[XSEL_PRIMARY].atom = XCB_ATOM_PRIMARY;
  g_xch[XSEL_PRIMARY].prop = xatom("_AURORA_PRIMARY");
  A_TARGETS = xatom("TARGETS");
  A_TEXT_ATOM = xatom("TEXT");
  A_TIMESTAMP = xatom("TIMESTAMP");
  A_INCR = xatom("INCR");
  A_XFER = xatom("_AURORA_XFER");
  g_selwin = xcb_generate_id(g_xc);
  uint32_t em = XCB_EVENT_MASK_PROPERTY_CHANGE;
  xcb_create_window(g_xc, XCB_COPY_FROM_PARENT, g_selwin, g_xroot, -10, -10, 1, 1, 0,
                    XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &em);
  xcb_xfixes_query_version_reply_t *qv =
      xcb_xfixes_query_version_reply(g_xc, xcb_xfixes_query_version(g_xc, 5, 0), NULL);
  const xcb_query_extension_reply_t *ext = xcb_get_extension_data(g_xc, &xcb_xfixes_id);
  if (qv && ext && ext->present) {
    g_xfixes_base = ext->first_event;
    for (int i = 0; i < XSEL_NCHAN; i++)
      xcb_xfixes_select_selection_input(g_xc, g_selwin, g_xch[i].atom,
                                        XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER |
                                            XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY |
                                            XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE);
  } else {
    fprintf(stderr, "[aurora-wayland] xwm: sin XFixes, portapapeles X11 desactivado\n");
    g_selwin = 0;
  }
  free(qv);
  /* Lo copiado antes de que arrancara X11 también se pega en sus apps. */
  xsel_wayland_changed(XSEL_CLIPBOARD);
  xsel_wayland_changed(XSEL_PRIMARY);
}


static void xwm_stop(void) {
  g_selwin = 0;
  for (int i = 0; i < XSEL_NCHAN; i++) {
    g_xch[i].we_own = 0;
    g_xch[i].pending_targets = 0;
    int had = g_xch[i].xsrc && *g_xch[i].sel == g_xch[i].xsrc;
    xsrc_clear(&g_xch[i]);
    if (had && i == XSEL_CLIPBOARD)
      selection_lost();
  }
  xsel_abort_all();
  if (g_xwm_src) {
    wl_event_source_remove(g_xwm_src);
    g_xwm_src = NULL;
  }
  struct xwin *w, *t;
  wl_list_for_each_safe(w, t, &g_xwins, link)
    xwin_free(w);
  if (g_xc) {
    xcb_disconnect(g_xc);
    g_xc = NULL;
  }
  if (g_xpid > 0) {
    kill(g_xpid, SIGTERM);
    waitpid(g_xpid, NULL, WNOHANG);
  }
  g_xpid = 0;
  fprintf(stderr, "[aurora-wayland] Xwayland termino; X11 desactivado\n");
}

static int xwm_event(int fd, uint32_t mask, void *data) {
  (void)fd; (void)data;
  if (!g_xc)
    return 0;
  if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
    xwm_stop();
    return 0;
  }
  xcb_generic_event_t *ev;
  while ((ev = xcb_poll_for_event(g_xc))) {
    if (g_debug)
      fprintf(stderr, "[aurora-wayland] xwm evento %d\n", ev->response_type & 0x7f);
    if (g_selwin && g_xfixes_base &&
        (ev->response_type & 0x7f) == g_xfixes_base + XCB_XFIXES_SELECTION_NOTIFY) {
      xsel_owner_changed((xcb_xfixes_selection_notify_event_t *)ev);
      free(ev);
      continue;
    }
    if (g_xsync_base &&
        (ev->response_type & 0x7f) == g_xsync_base + XCB_SYNC_ALARM_NOTIFY) {
      xwm_alarm((xcb_sync_alarm_notify_event_t *)ev);
      free(ev);
      continue;
    }
    switch (ev->response_type & 0x7f) {
    case XCB_CREATE_NOTIFY: {
      xcb_create_notify_event_t *e = (void *)ev;
      if (e->parent != g_xroot || xwin_find(e->window) || x_is_ours(e->window))
        break;
      struct xwin *xw = calloc(1, sizeof(*xw));
      if (!xw)
        break;
      xw->id = e->window;
      xw->x = e->x; xw->y = e->y; xw->w = e->width; xw->h = e->height;
      xw->or_ = e->override_redirect;
      wl_list_insert(&g_xwins, &xw->link);
      uint32_t m = XCB_EVENT_MASK_PROPERTY_CHANGE;
      xcb_change_window_attributes(g_xc, xw->id, XCB_CW_EVENT_MASK, &m);
      break;
    }
    case XCB_CONFIGURE_REQUEST: {
      xcb_configure_request_event_t *e = (void *)ev;
      struct xwin *xw = xwin_find(e->window);
      uint32_t v[7];
      int n = 0;
      uint16_t mask = e->value_mask;
      int managed = xw && xw->xs && xw->xs->tl && xw->xs->win_id >= 0;
      if (managed) {
        mask &= (uint16_t)~(XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y);
        // Maximizada o con el borde agarrado manda Aurora: se le recuerda su
        // tamano (ICCCM 4.1.5) en vez de dejar que la ventana X se descuadre.
        if ((mask & (XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT)) &&
            (xw->xs->tl->maximized || xw->xs->resizing)) {
          mask &= (uint16_t)~(XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT);
          xcb_configure_notify_event_t cn = {0};
          cn.response_type = XCB_CONFIGURE_NOTIFY;
          cn.event = cn.window = xw->id;
          cn.x = (int16_t)xw->x;
          cn.y = (int16_t)xw->y;
          cn.width = (uint16_t)xw->w;
          cn.height = (uint16_t)xw->h;
          xcb_send_event(g_xc, 0, xw->id, XCB_EVENT_MASK_STRUCTURE_NOTIFY, (const char *)&cn);
        }
      }
      // No mas grande que la pantalla, salvo que no pueda ser menor (se reduce).
      if (managed && !NO_SCREEN && (mask & (XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT))) {
        int w = mask & XCB_CONFIG_WINDOW_WIDTH ? e->width : xw->w;
        int h = mask & XCB_CONFIG_WINDOW_HEIGHT ? e->height : xw->h;
        if (!xs_rigid(xw->xs->tl, w, h)) {
          if (e->width > AREA_W) e->width = (uint16_t)AREA_W;
          if (e->height > AREA_H) e->height = (uint16_t)AREA_H;
        }
      }
      if (mask & XCB_CONFIG_WINDOW_X) v[n++] = (uint32_t)(int32_t)e->x;
      if (mask & XCB_CONFIG_WINDOW_Y) v[n++] = (uint32_t)(int32_t)e->y;
      if (mask & XCB_CONFIG_WINDOW_WIDTH) v[n++] = e->width;
      if (mask & XCB_CONFIG_WINDOW_HEIGHT) v[n++] = e->height;
      if (mask & XCB_CONFIG_WINDOW_BORDER_WIDTH) v[n++] = e->border_width;
      if (mask & XCB_CONFIG_WINDOW_SIBLING) v[n++] = e->sibling;
      if (mask & XCB_CONFIG_WINDOW_STACK_MODE) v[n++] = e->stack_mode;
      xcb_configure_window(g_xc, e->window, mask, v);
      if (xw) {
        if (mask & XCB_CONFIG_WINDOW_X) xw->x = e->x;
        if (mask & XCB_CONFIG_WINDOW_Y) xw->y = e->y;
        if (mask & (XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT)) {
          if (mask & XCB_CONFIG_WINDOW_WIDTH) xw->w = e->width;
          if (mask & XCB_CONFIG_WINDOW_HEIGHT) xw->h = e->height;
          struct xsurf *ms = managed ? xw->xs : NULL;
          int cw = ms ? ms->cw : 0, ch = ms ? ms->ch : 0;
          if (ms)
            xs_client_for(ms, &cw, &ch);
          if (ms && (xw->w != cw || xw->h != ch)) {
            ms->fit = 0;
            xs_fit(ms, xw->w, xw->h);
            win_request_resize(ms->win_id, ms->fit > 0 ? ms->fit_cw : xw->w,
                               (ms->fit > 0 ? ms->fit_ch : xw->h) + TITLEBAR_H);
          }
        }
        if (xw->or_ && xw->xs)
          xwin_or_pos(xw);
      }
      break;
    }
    case XCB_CONFIGURE_NOTIFY: {
      // Las override-redirect (menus, tooltips, listas desplegables) no piden
      // permiso al WM: se colocan solas con XMoveWindow y solo nos llega este
      // aviso. Sin seguirlo, un menu de Wine se quedaba donde se creo (0,0,
      // arriba a la izquierda) en vez de bajo su barra de menus.
      xcb_configure_notify_event_t *e = (void *)ev;
      struct xwin *xw = xwin_find(e->window);
      if (!xw || !xw->or_)
        break;
      int moved = xw->x != e->x || xw->y != e->y;
      xw->x = e->x;
      xw->y = e->y;
      xw->w = e->width;
      xw->h = e->height;
      struct xsurf *xs = xw->xs;
      if (xs && moved) {
        xwin_or_pos(xw);
        // Ya en pantalla: se vuelve a crear en la posicion nueva.
        if (xs->win_id >= 0 && xs->surface && xs->surface->has_content) {
          xs_unmap(xs);
          root_update(xs->surface, (rc_t){0, 0, xs->surface->dw, xs->surface->dh});
        }
      }
      break;
    }
    case XCB_MAP_REQUEST: {
      xcb_map_request_event_t *e = (void *)ev;
      xcb_map_window(g_xc, e->window);
      xwm_set_wm_state(e->window, 1 /* NormalState */);
      /* Xwayland retiene los commits de la ventana hasta que el WM lo permite. */
      uint32_t one = 1;
      xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, e->window, A_ALLOW_COMMITS,
                          XCB_ATOM_CARDINAL, 32, 1, &one);
      break;
    }
    case XCB_MAP_NOTIFY: {
      xcb_map_notify_event_t *e = (void *)ev;
      struct xwin *xw = xwin_find(e->window);
      if (xw) {
        xw->mapped = 1;
        if (xw->or_) {
          uint32_t one = 1;
          xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, xw->id, A_ALLOW_COMMITS,
                              XCB_ATOM_CARDINAL, 32, 1, &one);
        }
        xwin_bind(xw);
      }
      break;
    }
    case XCB_UNMAP_NOTIFY: {
      xcb_unmap_notify_event_t *e = (void *)ev;
      struct xwin *xw = xwin_find(e->window);
      if (xw) {
        if (!xw->or_)
          xwm_set_wm_state(xw->id, 0 /* WithdrawnState */);
        xwin_unmap(xw);
      }
      break;
    }
    case XCB_DESTROY_NOTIFY: {
      xcb_destroy_notify_event_t *e = (void *)ev;
      struct xwin *xw = xwin_find(e->window);
      if (xw)
        xwin_free(xw);
      break;
    }
    case XCB_CLIENT_MESSAGE: {
      xcb_client_message_event_t *e = (void *)ev;
      if (e->type == A_NET_WM_STATE && e->format == 32) {
        xwm_net_wm_state(e);
      } else if (e->type == A_SURF_ID) {
        struct xwin *xw = xwin_find(e->window);
        if (xw) {
          xw->surf_id = e->data.data32[0];
          xwin_bind(xw);
        }
      }
      break;
    }
    case XCB_SELECTION_NOTIFY:
      if (g_selwin)
        xsel_notify_x11((xcb_selection_notify_event_t *)ev);
      break;
    case XCB_SELECTION_REQUEST:
      if (g_selwin)
        xsel_selection_request((xcb_selection_request_event_t *)ev);
      break;
    case XCB_PROPERTY_NOTIFY: {
      xcb_property_notify_event_t *e = (void *)ev;
      if (xsel_property(e))
        break;
      struct xwin *xw = xwin_find(e->window);
      if (xw && xw->xs)
        xwin_read_props(xw);
      break;
    }
    default:
      break;
    }
    free(ev);
  }
  if (xcb_connection_has_error(g_xc))
    xwm_stop();
  else
    xcb_flush(g_xc);
  return 0;
}

static void xwm_ready(void);
static void xwm_spawn(void);
static int g_x_glamor_cur;    /* 1 = el Xwayland lanzado usa glamor (sin -shm) */
static int g_x_glamor_failed; /* glamor fallo: reintentar y quedarse con -shm */
static int g_xwm_fd = -1; /* extremo nuestro del socket -wm */
static int g_xready_pipe[2] = {-1, -1};
static xcb_connection_t *g_xthread_conn;

// El apreton de manos X11 por el socket -wm (xcb_connect_to_fd) solo termina
// cuando Xwayland acaba de arrancar, y Xwayland hace antes roundtrips contra
// este mismo proceso: bloquear aqui el bucle de eventos seria un interbloqueo.
// Un hilo espera la conexion y avisa por una tuberia cuando esta lista.
static void *xwm_connect_thread(void *arg) {
  (void)arg;
  g_xthread_conn = xcb_connect_to_fd(g_xwm_fd, NULL);
  char c = 1;
  if (write(g_xready_pipe[1], &c, 1) < 0) {}
  return NULL;
}

static int xwm_ready_cb(int fd, uint32_t mask, void *data) {
  (void)mask; (void)data;
  char c;
  if (read(fd, &c, 1) < 0) {}
  xwm_ready();
  return 0;
}

static void xwm_ready(void) {
  g_xc = g_xthread_conn;
  if (xcb_connection_has_error(g_xc)) {
    fprintf(stderr, "[aurora-wayland] xcb_connect_to_fd fallo\n");
    xcb_disconnect(g_xc);
    g_xc = NULL;
    g_xwm_fd = -1;
    if (g_xpid > 0)
      kill(g_xpid, SIGTERM);
    g_xpid = 0;
    if (g_x_glamor_cur) { /* glamor no arranco: volver al modo -shm (siempre funciono) */
      g_x_glamor_failed = 1;
      g_x_glamor_cur = 0;
      fprintf(stderr, "[aurora-wayland] Xwayland con glamor fallo: reintento con -shm\n");
      xwm_spawn();
    }
    return;
  }
  const xcb_setup_t *setup = xcb_get_setup(g_xc);
  g_xroot = xcb_setup_roots_iterator(setup).data->root;
  uint32_t m = XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
               XCB_EVENT_MASK_PROPERTY_CHANGE;
  xcb_void_cookie_t ck = xcb_change_window_attributes_checked(g_xc, g_xroot,
                                                              XCB_CW_EVENT_MASK, &m);
  xcb_generic_error_t *err = xcb_request_check(g_xc, ck);
  if (err) {
    fprintf(stderr, "[aurora-wayland] xwm: no se pudo tomar el control de la raiz X11\n");
    free(err);
  }
  /* Xwayland solo da superficie a las ventanas con redireccion Composite manual
   * (lo hace el WM sobre los hijos de la raiz, como el xwm de Weston). */
  {
    xcb_composite_query_version_cookie_t vc =
        xcb_composite_query_version(g_xc, 0, 4);
    free(xcb_composite_query_version_reply(g_xc, vc, NULL));
    xcb_composite_redirect_subwindows(g_xc, g_xroot, XCB_COMPOSITE_REDIRECT_MANUAL);
  }
  A_SURF_ID = xatom("WL_SURFACE_ID");
  A_WM_PROTOCOLS = xatom("WM_PROTOCOLS");
  A_DELETE = xatom("WM_DELETE_WINDOW");
  A_NET_WM_NAME = xatom("_NET_WM_NAME");
  A_NET_WM_ICON = xatom("_NET_WM_ICON");
  A_UTF8 = xatom("UTF8_STRING");
  A_WM_CLASS = xatom("WM_CLASS");
  A_ALLOW_COMMITS = xatom("_XWAYLAND_ALLOW_COMMITS");
  A_WM_STATE = xatom("WM_STATE");
  A_TAKE_FOCUS = xatom("WM_TAKE_FOCUS");
  A_NET_WM_STATE = xatom("_NET_WM_STATE");
  A_NET_ACTIVE_WINDOW = xatom("_NET_ACTIVE_WINDOW");
  A_AURORA_WINDOW = xatom("_AURORA_WINDOW");
  // Zona util: los toolkits no proponen ventanas mas grandes que esto.
  uint32_t area[4] = {0, BAR_TOP, (uint32_t)OUT_W, (uint32_t)(OUT_H - BAR_TOP - DOCK_RESERVE)};
  xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, g_xroot, xatom("_NET_WORKAREA"),
                      XCB_ATOM_CARDINAL, 32, 4, area);
  A_NET_WM_MODAL = xatom("_NET_WM_STATE_MODAL");
  A_NET_WM_MAXV = xatom("_NET_WM_STATE_MAXIMIZED_VERT");
  A_NET_WM_MAXH = xatom("_NET_WM_STATE_MAXIMIZED_HORZ");
  A_SYNC_REQUEST = xatom("_NET_WM_SYNC_REQUEST");
  A_SYNC_COUNTER = xatom("_NET_WM_SYNC_REQUEST_COUNTER");
  {
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(g_xc, &xcb_sync_id);
    xcb_sync_initialize_reply_t *ir =
        ext && ext->present
            ? xcb_sync_initialize_reply(g_xc, xcb_sync_initialize(g_xc, 3, 1), NULL) : NULL;
    g_xsync_base = ir ? ext->first_event : 0;
    free(ir);
  }
  xsel_init();
  xcb_flush(g_xc);
  g_xwm_src = wl_event_loop_add_fd(g_loop, g_xwm_fd, WL_EVENT_READABLE, xwm_event, NULL);
  fprintf(stderr, "[aurora-wayland] Xwayland pid %d, DISPLAY=:%s, WM listo\n", (int)g_xpid,
          g_xdisplay_num);
}



/* Antes de arrancar Xwayland con glamor: prueba en un proceso hijo si el EGL de
 * la GPU funciona y da modificadores (el compositor aun no ha iniciado su EGL:
 * la tabla dmabuf se construye al llegar el primer cliente, asi que antes
 * g_gpu_mods_n siempre era 0 aqui). En un hijo para que un fallo de Mesa no
 * tumbe el compositor. Devuelve el numero de modificadores (0 = sin EGL). */
static int xglamor_probe(void) {
  static int res = -1;
  if (res >= 0)
    return res;
  if (g_dmabuf_tab_built)
    return res = g_gpu_mods_n;
  /* Solo GPUs con driver 3D (en QEMU/bochs no hay nada que probar, y cargar
   * Mesa alli tarda mas que el plazo). */
  static const char *const gpus[] = {"i915", "xe", "amdgpu", "radeon", "nouveau", "nvidia"};
  const char *drv = gpuimp_driver();
  int known = 0;
  for (unsigned i = 0; i < sizeof(gpus) / sizeof(gpus[0]); i++)
    if (!strncmp(drv, gpus[i], strlen(gpus[i])))
      known = 1;
  if (!known)
    return res = 0;
  pid_t p = fork();
  if (p == 0) {
    uint64_t m[64];
    int n = gpuimp_query_modifiers(DRM_FMT_XRGB8888, m, 64);
    _exit(n > 0 ? (n > 100 ? 100 : n) : 0);
  }
  res = 0;
  if (p > 0) {
    int st = 0;
    for (int i = 0; i < 600; i++) { /* 30 s como mucho (Mesa en frio desde USB) */
      pid_t r = waitpid(p, &st, WNOHANG);
      if (r == p) {
        if (WIFEXITED(st))
          res = WEXITSTATUS(st);
        else
          fprintf(stderr, "[aurora-wayland] glamor: la prueba de EGL murio (senal %d)\n",
                  WIFSIGNALED(st) ? WTERMSIG(st) : 0);
        return res;
      }
      usleep(50000);
    }
    kill(p, SIGKILL);
    waitpid(p, &st, 0);
    fprintf(stderr, "[aurora-wayland] glamor: la prueba de EGL no acabo en 30 s\n");
  }
  return res;
}

static void xwm_spawn(void) {
  int sv[2];
  /* Sin GPU con EGL (QEMU/bochs: 0 modificadores) glamor no puede arrancar: Xwayland moria
   con SIGSEGV antes del reintento con -shm. AW_XGLAMOR=1 lo fuerza. */
  int sw = access("/usr/share/aurora/xglamor", F_OK) == 0;
  int mods = (!g_x_glamor_failed && sw && !getenv("AW_XGLAMOR")) ? xglamor_probe() : 0;
  int want_glamor = !g_x_glamor_failed && (getenv("AW_XGLAMOR") || mods > 0);
  g_x_glamor_cur = want_glamor;
  fprintf(stderr, "[aurora-wayland] Xwayland: %s (GPU %s, EGL %s, interruptor %s, %d modificadores%s)\n",
          want_glamor ? "glamor (DRI3)" : "-shm (sin glamor)", *gpuimp_driver() ? gpuimp_driver() : "?",
          gpuimp_egl_vendor(), sw ? "si" : "no", mods, g_x_glamor_failed ? ", glamor fallo antes" : "");
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0) {
    perror("[aurora-wayland] xwm socketpair");
    return;
  }
  mkdir("/tmp/xkb", 0777); /* salida de xkbcomp (/var/lib/xkb -> /tmp/xkb) */
  char wmfd[16], disp[16];
  snprintf(disp, sizeof(disp), ":%s", g_xdisplay_num);
  pid_t pid = fork();
  if (pid < 0) {
    close(sv[0]);
    close(sv[1]);
    return;
  }
  if (pid == 0) {
    int keep[1] = {sv[1]};
    for (int i = 0; i < 1; i++) {
      int fl = fcntl(keep[i], F_GETFD);
      fcntl(keep[i], F_SETFD, fl & ~FD_CLOEXEC);
    }
    snprintf(wmfd, sizeof(wmfd), "%d", sv[1]);
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL); /* wl_event_loop bloqueo SIGTERM... */
    signal(SIGUSR1, SIG_IGN); /* Xwayland avisara con SIGUSR1 al estar listo */
    /* xkbcomp escribe el keymap en $XDG_RUNTIME_DIR: en Aurora /run/user/0 no
     * admite unlink/crear ahi, asi que Xwayland usa /tmp y llega al socket
     * Wayland por ruta absoluta. */
    const char *rt = getenv("XDG_RUNTIME_DIR");
    char wsock[160];
    snprintf(wsock, sizeof(wsock), "%s/%s", rt && *rt ? rt : "/run/user/0", g_sockname);
    setenv("WAYLAND_DISPLAY", wsock, 1);
    setenv("XDG_RUNTIME_DIR", "/tmp", 1);
    unsetenv("DISPLAY");
    if (getenv("AW_XSTRACE")) /* depuracion: traza de syscalls de Xwayland */
      execl("/usr/bin/strace", "strace", "-D", "-f", "-o", getenv("AW_XSTRACE"),
            "/usr/bin/Xwayland", disp, "-rootless", "-shm", "-noreset", "-nolock",
            "-wm", wmfd, (char *)NULL);
    if (getenv("AW_XVERBOSE")) /* depuracion: mas trazas de Xwayland */
      execl("/usr/bin/Xwayland", "Xwayland", disp, "-rootless", "-shm", "-noreset",
            "-nolock", "-verbose", "10", "-wm", wmfd,
            (char *)NULL);
    if (want_glamor) { /* GLX acelerado (glamor+DRI3): NVIDIA o Mesa segun la GPU */
      setenv("__EGL_VENDOR_LIBRARY_FILENAMES", gpuimp_egl_vendor(), 0);
      setenv("GBM_BACKENDS_PATH", "/usr/lib/x86_64-linux-gnu/gbm", 0);
      setenv("__GLX_VENDOR_LIBRARY_NAME",
             strncmp(gpuimp_driver(), "nvidia", 6) == 0 ? "nvidia" : "mesa", 0);
      /* Xwayland 23: glamor es el modo por defecto; solo -shm lo desactiva. */
      execl("/usr/bin/Xwayland", "Xwayland", disp, "-rootless", "-noreset",
            "-nolock", "-wm", wmfd, (char *)NULL);
    }
    execl("/usr/bin/Xwayland", "Xwayland", disp, "-rootless", "-shm", "-noreset",
          "-nolock", "-wm", wmfd, (char *)NULL);
    _exit(127);
  }
  close(sv[1]);
  g_xpid = pid;
  g_xwm_fd = sv[0];
  if (pipe2(g_xready_pipe, O_CLOEXEC) == 0) {
    wl_event_loop_add_fd(g_loop, g_xready_pipe[0], WL_EVENT_READABLE, xwm_ready_cb, NULL);
    pthread_t th;
    if (pthread_create(&th, NULL, xwm_connect_thread, NULL) == 0)
      pthread_detach(th);
  }
  g_xwm_fd = sv[0];
}

// Arranca Xwayland (sin -listenfd: con -wm no escucha en los sockets heredados)
// y, cuando avisa con SIGUSR1, se conecta como gestor de ventanas.
static void xwm_init(void) {
  const char *num = getenv("AW_XDISPLAY");
  if (num && *num)
    g_xdisplay_num = num;
  wl_list_init(&g_xwins);
  wl_list_init(&g_xin);
  wl_list_init(&g_xout);
  if (access("/usr/bin/Xwayland", X_OK) != 0)
    return;
  mkdir("/tmp/.X11-unix", 01777);
  chmod("/tmp/.X11-unix", 01777);
  xwm_spawn();
}

static void handle_win_event(struct xsurf *xs, const winsrv_event_t *ev) {
  struct toplevel *tl = xs->tl;
  switch (ev->type) {
  case WINSRV_EV_CLOSE:
    if (tl && tl->is_x)
      xwm_close(tl);
    else if (tl)
      xdg_toplevel_send_close(tl->res);
    else if (xs->popup_res)
      xdg_popup_send_popup_done(xs->popup_res);
    break;
  case WINSRV_EV_FOCUS:
    if (tl)
      kbd_focus_set(tl);
    break;
  case WINSRV_EV_BLUR:
    if (tl) {
      if (g_kbd_focus == tl)
        kbd_focus_set(NULL);
      popups_dismiss(xs, NULL);
    }
    break;
  case WINSRV_EV_RESIZE:
    if (tl)
      xs_resized(xs, ev->x, ev->y, ev->data != 0);
    break;
  case WINSRV_EV_MOVE:
    if (tl) {
      xs->wx = ev->x;
      xs->wy = ev->y + TITLEBAR_H;
      if (tl->is_x)
        xwm_sync_pos(xs);
    }
    break;
  case WINSRV_EV_STATE:
    // Aurora maximizo/restauro la ventana (semaforo, doble clic, arrastre).
    if (tl && tl->maximized != (ev->x != 0)) {
      tl->maximized = ev->x != 0;
      if (!tl->maximized)
        tl->fullscreen = 0;
      if (tl->is_x)
        xwm_state_changed(tl);
      else if (!xs->pend)
        toplevel_send_configure(tl, xs->cw, xs->ch);
    }
    break;
  case WINSRV_EV_PTR:
    pointer_event(xs, ev->x, ev->y, ev->data);
    break;
  case WINSRV_EV_PTR_LEAVE:
    pointer_leave(xs);
    break;
  case WINSRV_EV_MENU:
    if (tl && g_kbd_focus != tl)
      kbd_focus_set(tl);
    menu_cmd_to_keys(ev->x);
    break;
  default:
    break;
  }
}

// Vacia las colas de eventos de winsrv. winsrv no ofrece un fd esperable, asi
// que se sondea con un temporizador mientras haya ventanas.
static int pump_events(void *data) {
  (void)data;
  struct xsurf *xs, *tmp;
  int mapped = 0;
  wl_list_for_each_safe(xs, tmp, &g_wins, wlink) {
    mapped++;
    winsrv_event_t ev;
    int budget = 64;
    int id = xs->win_id;
    while (budget-- > 0 && xs->win_id == id && win_poll(id, &ev) > 0)
      handle_win_event(xs, &ev);
    if (xs->win_id == id && xs->tl && xs->pend && xs_can_configure(xs))
      xs_configure_now(xs);
  }
  xwm_resize_tick();
  wl_display_flush_clients(g_display);
  wl_event_source_timer_update(g_pump_timer, mapped ? 4 : 0);
  return 0;
}

// ---------------------------------------------------------------------------
// Teclado: /dev/input/event0 -> wl_keyboard
// ---------------------------------------------------------------------------
// Una tecla (código evdev) hacia el cliente con el foco de teclado.
static void kbd_feed(uint32_t code, int down) {
  uint32_t before = xkb_state_serialize_mods(g_xkb_state, XKB_STATE_MODS_EFFECTIVE);
  uint32_t lbefore = xkb_state_serialize_mods(g_xkb_state, XKB_STATE_MODS_LOCKED);
  xkb_state_update_key(g_xkb_state, code + 8, down ? XKB_KEY_DOWN : XKB_KEY_UP);
  if (g_debug)
    fprintf(stderr, "[aurora-wayland] key %u %s focus=%s\n", code,
            down ? "down" : "up", g_kbd_focus ? g_kbd_focus->title : "-");
  if (!g_kbd_focus)
    return;
  struct wl_client *c = g_kbd_focus->client;
  uint32_t serial = wl_display_next_serial(g_display);
  uint32_t t = now_ms();
  struct seat_res *k;
  wl_list_for_each(k, &g_keyboards, link)
    if (wl_resource_get_client(k->res) == c)
      wl_keyboard_send_key(k->res, serial, t, code,
                           down ? WL_KEYBOARD_KEY_STATE_PRESSED
                                : WL_KEYBOARD_KEY_STATE_RELEASED);
  if (before != xkb_state_serialize_mods(g_xkb_state, XKB_STATE_MODS_EFFECTIVE) ||
      lbefore != xkb_state_serialize_mods(g_xkb_state, XKB_STATE_MODS_LOCKED))
    send_modifiers_to(c);
}

// ¿Declara `file` (.desktop) ser un emulador de terminal, y es el de `id`?
static int desktop_terminal_match(const char *path, const char *base, const char *id) {
  FILE *f = fopen(path, "r");
  if (!f)
    return 0;
  size_t bl = strlen(base) - 8; /* sin ".desktop" */
  int mine = strlen(id) == bl && !strncasecmp(base, id, bl), term = 0, entry = 0;
  char line[512];
  while (fgets(line, sizeof(line), f)) {
    line[strcspn(line, "\r\n")] = 0;
    if (line[0] == '[')
      entry = !strcmp(line, "[Desktop Entry]");
    else if (!entry)
      continue;
    else if (!strncmp(line, "StartupWMClass=", 15))
      mine |= !strcasecmp(line + 15, id);
    else if (!strncmp(line, "Exec=", 5)) {
      line[5 + strcspn(line + 5, " ")] = 0;
      const char *b = strrchr(line + 5, '/');
      mine |= !strcasecmp(b ? b + 1 : line + 5, id);
    } else if (!strncmp(line, "Categories=", 11))
      term = strstr(line, "TerminalEmulator") != NULL;
  }
  fclose(f);
  return mine && term;
}

// En un terminal Ctrl+C corta el programa y Ctrl+V no pega: allí se usa Mayús.
// Lo dice la propia app en su .desktop (Categories=TerminalEmulator).
static int is_terminal_app(const char *id) {
  const char *dirs[] = {getenv("AW_APPS_DIR"), "/usr/share/applications",
                        "/usr/local/share/applications",
                        "/var/lib/flatpak/exports/share/applications"};
  for (size_t i = 0; id[0] && i < sizeof(dirs) / sizeof(dirs[0]); i++) {
    DIR *d = dirs[i] ? opendir(dirs[i]) : NULL;
    if (!d)
      continue;
    struct dirent *e;
    int yes = 0;
    while (!yes && (e = readdir(d)) != NULL) {
      size_t nl = strlen(e->d_name);
      char path[512];
      if (nl < 9 || strcmp(e->d_name + nl - 8, ".desktop") ||
          snprintf(path, sizeof(path), "%s/%s", dirs[i], e->d_name) >= (int)sizeof(path))
        continue;
      yes = desktop_terminal_match(path, e->d_name, id);
    }
    closedir(d);
    if (yes)
      return 1;
  }
  return 0;
}

// Edición de la barra de menús de Aurora -> Ctrl+tecla, como si se pulsara.
static void menu_cmd_to_keys(int cmd) {
  static const uint32_t keys[] = {[MCMD_UNDO] = 44 /* Z */, [MCMD_CUT] = 45 /* X */,
                                  [MCMD_COPY] = 46 /* C */, [MCMD_PASTE] = 47 /* V */,
                                  [MCMD_SELALL] = 30 /* A */, [MCMD_SAVE] = 31 /* S */};
  if (cmd < MCMD_UNDO || cmd > MCMD_SAVE || !g_kbd_focus)
    return;
  int term = is_terminal_app(g_kbd_focus->app_id);
  if (term && cmd != MCMD_COPY && cmd != MCMD_PASTE)
    return;
  kbd_feed(29 /* Ctrl izq. */, 1);
  if (term)
    kbd_feed(42 /* Mayús izq. */, 1);
  kbd_feed(keys[cmd], 1);
  kbd_feed(keys[cmd], 0);
  if (term)
    kbd_feed(42, 0);
  kbd_feed(29, 0);
  wl_display_flush_clients(g_display);
}

static int kbd_input(int fd, uint32_t mask, void *data) {
  (void)mask; (void)data;
  struct input_event ev[32];
  ssize_t n;
  while ((n = read(fd, ev, sizeof(ev))) > 0) {
    for (size_t i = 0; i < (size_t)n / sizeof(ev[0]); i++) {
      if (ev[i].type != EV_KEY || ev[i].value == 2)
        continue;
      kbd_feed(ev[i].code, ev[i].value == 1);
    }
  }
  wl_display_flush_clients(g_display);
  return 0;
}

// Rueda: /dev/input/event1 (REL_WHEEL/REL_HWHEEL) -> wl_pointer.axis hacia la
// superficie que tiene el foco de puntero. El resto de eventos del raton ya
// llegan por winsrv (WINSRV_EV_PTR).
struct axis_ev { uint32_t time, axis; int notches; };
static void do_axis(struct wl_resource *p, void *a) {
  struct axis_ev *e = a;
  // 15 px por muesca; en Wayland un valor positivo es hacia abajo/derecha.
  if (wl_resource_get_version(p) >= 5)
    wl_pointer_send_axis_discrete(p, e->axis, e->notches);
  wl_pointer_send_axis(p, e->time, e->axis, wl_fixed_from_int(e->notches * 15));
}
static int wheel_input(int fd, uint32_t mask, void *data) {
  (void)mask; (void)data;
  struct input_event ev[32];
  ssize_t n;
  while ((n = read(fd, ev, sizeof(ev))) > 0) {
    for (size_t i = 0; i < (size_t)n / sizeof(ev[0]); i++) {
      if (ev[i].type != EV_REL ||
          (ev[i].code != REL_WHEEL && ev[i].code != REL_HWHEEL))
        continue;
      if (g_debug)
        fprintf(stderr, "[aurora-wayland] wheel code=%u value=%d focus=%d\n",
                ev[i].code, ev[i].value, g_ptr_focus ? g_ptr_focus->win_id : -1);
      if (!g_ptr_focus || !g_ptr_surf)
        continue;
      struct axis_ev e = {
          .time = now_ms(),
          .axis = ev[i].code == REL_WHEEL ? WL_POINTER_AXIS_VERTICAL_SCROLL
                                          : WL_POINTER_AXIS_HORIZONTAL_SCROLL,
          // evdev: + = arriba/izquierda; Wayland: + = abajo/derecha
          .notches = ev[i].code == REL_WHEEL ? -ev[i].value : ev[i].value};
      struct wl_client *pc = wl_resource_get_client(g_ptr_surf->res);
      ptr_send_to(pc, do_axis, &e);
      ptr_send_to(pc, do_frame, &e);
    }
  }
  wl_display_flush_clients(g_display);
  return 0;
}

static int keymap_init(void) {
  g_xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  if (!g_xkb_ctx)
    return -1;
  struct xkb_rule_names names = {.layout = getenv("AURORA_XKB_LAYOUT"),
                                 .variant = getenv("AURORA_XKB_VARIANT")};
  if (!names.layout) names.layout = "us";
  g_xkb_map = xkb_keymap_new_from_names(g_xkb_ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
  if (!g_xkb_map) {
    fprintf(stderr, "[aurora-wayland] xkb: no se pudo compilar el mapa '%s'\n", names.layout);
    return -1;
  }
  g_xkb_state = xkb_state_new(g_xkb_map);
  char *str = xkb_keymap_get_as_string(g_xkb_map, XKB_KEYMAP_FORMAT_TEXT_V1);
  if (!str)
    return -1;
  g_keymap_size = strlen(str) + 1;
  g_keymap_fd = memfd_create("xkb-keymap", MFD_CLOEXEC);
  if (g_keymap_fd < 0 || ftruncate(g_keymap_fd, (off_t)g_keymap_size) < 0) {
    free(str);
    return -1;
  }
  void *m = mmap(NULL, g_keymap_size, PROT_READ | PROT_WRITE, MAP_SHARED, g_keymap_fd, 0);
  if (m == MAP_FAILED) {
    free(str);
    return -1;
  }
  memcpy(m, str, g_keymap_size);
  munmap(m, g_keymap_size);
  free(str);
  return 0;
}

// ---------------------------------------------------------------------------
// Lanzadores del Dock: /usr/share/aurora/dock.conf
//   Nombre | app_id | simbolo | color RRGGBB | icono BMP | orden (ruta args...)
// aurora-wayland los fija en el Dock; cuando el usuario pulsa uno sin ventanas
// abiertas, el compositor encola una peticion y aqui se lanza el proceso (con
// WAYLAND_DISPLAY/XDG_RUNTIME_DIR ya preparados) y se recoge al terminar.
// ---------------------------------------------------------------------------
#define DOCK_CONF_PATH "/usr/share/aurora/dock.conf"
#define MAX_LAUNCHERS 64
static struct {
  char name[32], app_id[48], symbol[8], icon[64], cmd[192];
  uint32_t color;
  int pinned; /* 1 = dock.conf (fijado en el Dock); 0 = solo instalada */
} g_launchers[MAX_LAUNCHERS];
static int g_nlaunchers;
static struct wl_event_source *g_launch_timer;

static char *trim(char *s) {
  while (*s == ' ' || *s == '\t')
    s++;
  char *e = s + strlen(s);
  while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r'))
    *--e = 0;
  return s;
}

static void launchers_load(void) {
  FILE *f = fopen(DOCK_CONF_PATH, "r");
  if (!f)
    return;
  char line[512];
  while (g_nlaunchers < MAX_LAUNCHERS && fgets(line, sizeof(line), f)) {
    char *h = strchr(line, '#');
    if (h)
      *h = 0;
    char *fld[6];
    int n = 0;
    for (char *p = line; n < 6;) {
      fld[n++] = p;
      char *bar = n < 6 ? strchr(p, '|') : NULL;
      if (!bar)
        break;
      *bar = 0;
      p = bar + 1;
    }
    if (n < 6)
      continue;
    int i = g_nlaunchers;
    snprintf(g_launchers[i].name, sizeof(g_launchers[i].name), "%s", trim(fld[0]));
    snprintf(g_launchers[i].app_id, sizeof(g_launchers[i].app_id), "%s", trim(fld[1]));
    snprintf(g_launchers[i].symbol, sizeof(g_launchers[i].symbol), "%s", trim(fld[2]));
    g_launchers[i].color = (uint32_t)strtoul(trim(fld[3]), NULL, 16) | 0xFF000000u;
    snprintf(g_launchers[i].icon, sizeof(g_launchers[i].icon), "%s", trim(fld[4]));
    snprintf(g_launchers[i].cmd, sizeof(g_launchers[i].cmd), "%s", trim(fld[5]));
    g_launchers[i].pinned = 1;
    if (g_launchers[i].app_id[0] && g_launchers[i].cmd[0])
      g_nlaunchers++;
  }
  fclose(f);
}

static int has_launcher(const char *app_id) {
  for (int i = 0; i < g_nlaunchers; i++)
    if (app_id[0] && g_launchers[i].pinned && !strcmp(g_launchers[i].app_id, app_id))
      return 1;
  return 0;
}

// Aplicaciones instaladas: /usr/share/applications/*.desktop (freedesktop).
// Se fijan en el Dock tras las de dock.conf (hasta MAX_LAUNCHERS) con el icono
// generico de Aurora. app_id = StartupWMClass o, si falta, el nombre del
// ejecutable (lo que declaran GTK/Qt con xdg_toplevel.set_app_id).
#define APPS_DIR "/usr/share/applications"
static void desktop_exec_clean(char *dst, size_t n, const char *exec) {
  size_t o = 0;
  for (const char *p = exec; *p && o + 1 < n; p++) {
    if (*p == '%' && p[1]) { /* codigos de campo %f %F %u %U %i %c %k */
      p++;
      continue;
    }
    if (*p == '"')
      continue;
    dst[o++] = *p;
  }
  while (o && dst[o - 1] == ' ')
    o--;
  dst[o] = 0;
}

static void desktop_launchers_load(void) {
  const char *apps_dir = getenv("AW_APPS_DIR"); /* para pruebas */
  if (!apps_dir || !apps_dir[0])
    apps_dir = APPS_DIR;
  DIR *d = opendir(apps_dir);
  if (!d)
    return;
  struct dirent *e;
  while (g_nlaunchers < MAX_LAUNCHERS && (e = readdir(d)) != NULL) {
    size_t nl = strlen(e->d_name);
    if (nl < 9 || strcmp(e->d_name + nl - 8, ".desktop") != 0)
      continue;
    char path[320];
    snprintf(path, sizeof(path), "%s/%s", apps_dir, e->d_name);
    FILE *f = fopen(path, "r");
    if (!f)
      continue;
    char name[32] = "", exec[192] = "", wmclass[48] = "", iconname[96] = "", line[512];
    int in_entry = 0, hidden = 0, is_app = 0;
    while (fgets(line, sizeof(line), f)) {
      char *t = trim(line);
      if (t[0] == '[') {
        in_entry = !strcmp(t, "[Desktop Entry]");
        continue;
      }
      if (!in_entry)
        continue;
      if (!strncmp(t, "Name=", 5) && !name[0])
        snprintf(name, sizeof(name), "%s", t + 5);
      else if (!strncmp(t, "Exec=", 5))
        desktop_exec_clean(exec, sizeof(exec), t + 5);
      else if (!strncmp(t, "Icon=", 5))
        snprintf(iconname, sizeof(iconname), "%s", t + 5);
      else if (!strncmp(t, "StartupWMClass=", 15))
        snprintf(wmclass, sizeof(wmclass), "%s", t + 15);
      else if (!strcmp(t, "NoDisplay=true") || !strcmp(t, "Hidden=true") ||
               !strcmp(t, "Terminal=true"))
        hidden = 1;
      else if (!strcmp(t, "Type=Application"))
        is_app = 1;
    }
    fclose(f);
    if (!is_app || hidden || !name[0] || !exec[0])
      continue;
    // app_id: StartupWMClass o basename del ejecutable.
    char app_id[48];
    if (wmclass[0]) {
      snprintf(app_id, sizeof(app_id), "%s", wmclass);
    } else {
      char tmp[192];
      snprintf(tmp, sizeof(tmp), "%s", exec);
      char *sp = strchr(tmp, ' ');
      if (sp)
        *sp = 0;
      const char *base = strrchr(tmp, '/');
      snprintf(app_id, sizeof(app_id), "%s", base ? base + 1 : tmp);
    }
    int dup = 0;
    for (int i = 0; i < g_nlaunchers; i++)
      if (!strcmp(g_launchers[i].app_id, app_id))
        dup = 1;
    if (dup)
      continue;
    int i = g_nlaunchers;
    snprintf(g_launchers[i].name, sizeof(g_launchers[i].name), "%s", name);
    snprintf(g_launchers[i].app_id, sizeof(g_launchers[i].app_id), "%s", app_id);
    // Simbolo = iniciales de las dos primeras palabras (o las dos primeras
    // letras): las baldosas sin icono se distinguen por letras y color.
    const char *w2 = strchr(name, ' ');
    g_launchers[i].symbol[0] = name[0];
    g_launchers[i].symbol[1] = (w2 && w2[1]) ? w2[1] : (name[1] ? name[1] : 0);
    g_launchers[i].symbol[2] = 0;
    uint32_t h = 2166136261u; /* color estable por nombre (FNV-1a) */
    for (const char *c = app_id; *c; c++)
      h = (h ^ (uint8_t)*c) * 16777619u;
    g_launchers[i].color = 0xFF000000u | (0x30 + (h & 0x5F)) << 16 |
                           (0x30 + ((h >> 8) & 0x5F)) << 8 | (0x40 + ((h >> 16) & 0x7F));
    g_launchers[i].icon[0] = 0; /* sin icono: baldosa con simbolo y color */
    {
      // Icono de la app: Icon= del .desktop, o el nombre del app_id / ejecutable.
      const char *names[3];
      int nn = 0;
      if (iconname[0])
        names[nn++] = iconname;
      names[nn++] = app_id;
      char base[64] = "";
      char tmp2[192];
      snprintf(tmp2, sizeof(tmp2), "%s", exec);
      char *sp2 = strchr(tmp2, ' ');
      if (sp2)
        *sp2 = 0;
      const char *b2 = strrchr(tmp2, '/');
      snprintf(base, sizeof(base), "%s", b2 ? b2 + 1 : tmp2);
      if (base[0] && strcmp(base, app_id))
        names[nn++] = base;
      char key[80];
      snprintf(key, sizeof(key), "app-%s", app_id);
      char ip[64];
      if (aw_icon_for(key, names, nn, ip, sizeof(ip)))
        snprintf(g_launchers[i].icon, sizeof(g_launchers[i].icon), "%s", ip);
    }
    snprintf(g_launchers[i].cmd, sizeof(g_launchers[i].cmd), "%s", exec);
    /* Las apps instaladas se abren desde Aplicaciones; el Dock solo lleva las
     * nativas y lo fijado en dock.conf. */
    g_launchers[i].pinned = 0;
    g_nlaunchers++;
  }
  closedir(d);
}

static void launchers_pin(void) {
  int npinned = 0;
  for (int i = 0; i < g_nlaunchers; i++) {
    npinned += g_launchers[i].pinned;
    struct {
      uint32_t launch_id, color;
      char name[32], symbol[8], app_id[48], icon[64];
    } r;
    memset(&r, 0, sizeof(r));
    r.launch_id = (uint32_t)i + 1;
    /* Bit alto: no fijarla, solo darla a conocer (relanzar desde Recientes). */
    if (!g_launchers[i].pinned)
      r.launch_id |= 0x80000000u;
    r.color = g_launchers[i].color;
    snprintf(r.name, sizeof(r.name), "%s", g_launchers[i].name);
    snprintf(r.symbol, sizeof(r.symbol), "%s", g_launchers[i].symbol);
    snprintf(r.app_id, sizeof(r.app_id), "%s", g_launchers[i].app_id);
    snprintf(r.icon, sizeof(r.icon), "%s", g_launchers[i].icon);
    syscall(ASYS_DOCK_PIN, &r);
  }
  fprintf(stderr, "[aurora-wayland] %d lanzador(es) fijados en el Dock\n", npinned);
}

static void launch_app(int idx) {
  const char *cmd = g_launchers[idx].cmd;
  fprintf(stderr, "[aurora-wayland] lanzando '%s': %s\n", g_launchers[idx].name, cmd);
  pid_t pid = fork();
  if (pid != 0) {
    if (pid < 0)
      fprintf(stderr, "[aurora-wayland] fork fallo: %s\n", strerror(errno));
    return;
  }
  // Hijo: argv por espacios (sin comillas; las apps con ruta + args simples).
  char buf[192];
  snprintf(buf, sizeof(buf), "%s", cmd);
  char *argv[16];
  int ac = 0;
  for (char *tok = strtok(buf, " "); tok && ac < 15; tok = strtok(NULL, " "))
    argv[ac++] = tok;
  argv[ac] = NULL;
  int fd = open("/dev/null", O_RDWR);
  if (fd >= 0) {
    dup2(fd, 0);
    dup2(fd, 1);
    dup2(fd, 2);
    if (fd > 2)
      close(fd);
  }
  signal(SIGPIPE, SIG_DFL);
  /* wl_event_loop_add_signal bloquea SIGCHLD/SIGTERM/SIGINT/SIGUSR1 en este
   * proceso y la mascara se hereda por exec: sin esto la app (y su shell) no
   * recibe SIGHUP/SIGTERM y, p. ej., xterm no llega a cerrarse. */
  sigset_t none;
  sigemptyset(&none);
  sigprocmask(SIG_SETMASK, &none, NULL);
  setenv("XDG_RUNTIME_DIR", "/run/user/0", 0);
  setenv("WAYLAND_DISPLAY", "wayland-0", 0);
  setenv("DISPLAY", ":0", 0);
  /* Modo claro/oscuro del escritorio: la app lo toma al arrancar (GTK3/GTK4
   * por tema; libadwaita lee ~/.config/gtk-4.0/gtk.css, un enlace por modo). */
  {
    int light = (int)(syscall(ASYS_THEME_GET) & 1);
    setenv("GTK_THEME", light ? "Aurora-light" : "Aurora", 1);
    setenv("AURORA_THEME", light ? "light" : "dark", 1);
    unlink("/tmp/.config/gtk-4.0/gtk.css");
    symlink(light ? "/usr/share/aurora/xdg/gtk-4.0/gtk-light.css"
                  : "/usr/share/aurora/xdg/gtk-4.0/gtk.css",
            "/tmp/.config/gtk-4.0/gtk.css");
  }
  /* El lanzador de Aurora decide si es app nativa, Linux o Windows (Wine). */
  {
    char *rargv[18];
    int rc = 0;
    rargv[rc++] = "/usr/bin/aurora-run";
    rargv[rc++] = "--";
    for (int k = 0; k < ac && rc < 17; k++)
      rargv[rc++] = argv[k];
    rargv[rc] = NULL;
    execv(rargv[0], rargv);
  }
  execvp(argv[0], argv); /* sin aurora-run: ruta absoluta o nombre en PATH */
  _exit(127);
}

static int launch_poll(void *data) {
  (void)data;
  long id;
  while (!g_mock && (id = syscall(ASYS_DOCK_POLL_LAUNCH)) > 0)
    if (id <= g_nlaunchers)
      launch_app((int)id - 1);
  native_clip_poll();
  wl_event_source_timer_update(g_launch_timer, 100);
  return 0;
}

static int on_chld(int sig, void *data) {
  (void)sig; (void)data;
  while (waitpid(-1, NULL, WNOHANG) > 0)
    ;
  return 0;
}

static int mock_dump(int sig, void *data) {
  (void)sig; (void)data;
  for (int i = 0; i < MOCK_MAX_WIN; i++) {
    if (!g_mw[i].used)
      continue;
    char path[64];
    snprintf(path, sizeof(path), "%s/aw-mock-%d.ppm",
             getenv("AW_MOCK_DIR") ? getenv("AW_MOCK_DIR") : "/tmp", i);
    FILE *f = fopen(path, "wb");
    if (!f)
      continue;
    fprintf(f, "P6\n%d %d\n255\n", g_mw[i].w, g_mw[i].h);
    for (size_t k = 0; k < (size_t)g_mw[i].w * g_mw[i].h; k++) {
      uint32_t p = g_mw[i].px[k];
      fputc((p >> 16) & 255, f);
      fputc((p >> 8) & 255, f);
      fputc(p & 255, f);
    }
    fclose(f);
    fprintf(stderr, "[aurora-wayland] mock: ventana %d '%s' %dx%d -> %s\n", i,
            g_mw[i].title, g_mw[i].w, g_mw[i].h, path);
  }
  return 0;
}

// AW_MOCK_CTL=<fifo>: ordenes de prueba, una por linea (ver tests/wayland/clip-host.py):
//   focus ID | blur ID | key COD 0/1 | menu ID CMD | ptr ID X Y DATOS |
//   clip TEXTO | clipfile RUTA (copia nativa) | getclip RUTA | wins RUTA
static void kbd_feed(uint32_t code, int down);
static void mock_cmd(char *l) {
  int a = 0, b = 0, c = 0;
  unsigned d = 0;
  char path[256];
  if (sscanf(l, "focus %d", &a) == 1) {
    mock_push(a, WINSRV_EV_FOCUS, 0, 0, 0);
  } else if (sscanf(l, "blur %d", &a) == 1) {
    mock_push(a, WINSRV_EV_BLUR, 0, 0, 0);
  } else if (sscanf(l, "key %d %d", &a, &b) == 2) {
    kbd_feed((uint32_t)a, b);
  } else if (sscanf(l, "menu %d %d", &a, &b) == 2) {
    mock_push(a, WINSRV_EV_MENU, b, 0, 0);
  } else if (sscanf(l, "ptr %d %d %d %u", &a, &b, &c, &d) == 4) {
    mock_push(a, WINSRV_EV_PTR, b, c, d);
  } else if (sscanf(l, "resize %d %d %d %u", &a, &b, &c, &d) == 4) {
    mock_resize(a, b, c, (int)d);
  } else if (!strncmp(l, "clip ", 5)) {
    clip_set(l + 5, strlen(l + 5));
  } else if (sscanf(l, "clipfile %255s", path) == 1) {
    FILE *f = fopen(path, "rb");
    char *buf = f ? malloc(NCLIP_MAX) : NULL;
    if (buf)
      clip_set(buf, fread(buf, 1, NCLIP_MAX, f));
    free(buf);
    if (f)
      fclose(f);
  } else if (sscanf(l, "getclip %255s", path) == 1 || sscanf(l, "wins %255s", path) == 1) {
    char tmp[264];
    snprintf(tmp, sizeof(tmp), "%s.t", path);
    FILE *f = fopen(tmp, "wb");
    if (!f)
      return;
    if (l[0] == 'g')
      fwrite(g_mclip ? g_mclip : "", 1, g_mclip_len, f);
    else
      for (int i = 0; i < MOCK_MAX_WIN; i++)
        if (g_mw[i].used)
          fprintf(f, "%d %d %d %s\n", i, g_mw[i].w, g_mw[i].h, g_mw[i].title);
    fclose(f);
    rename(tmp, path);
  }
}
static int mock_ctl(int fd, uint32_t mask, void *data) {
  (void)mask; (void)data;
  static char buf[4096];
  static size_t n;
  ssize_t r;
  while ((r = read(fd, buf + n, sizeof(buf) - 1 - n)) > 0) {
    n += (size_t)r;
    buf[n] = 0;
    char *p = buf, *nl;
    while ((nl = strchr(p, '\n'))) {
      *nl = 0;
      mock_cmd(p);
      p = nl + 1;
    }
    n -= (size_t)(p - buf);
    memmove(buf, p, n);
    if (n == sizeof(buf) - 1)
      n = 0;
  }
  wl_event_source_timer_update(g_pump_timer, 1);
  wl_display_flush_clients(g_display);
  return 0;
}

static int on_usr1(int sig, void *data) {
  if (g_mock)
    mock_dump(sig, data);
  return 0;
}

static int on_term(int sig, void *data) {
  (void)sig; (void)data;
  wl_display_terminate(g_display);
  return 0;
}

int main(int argc, char **argv) {
  // aurora-wayland --icono CLAVE NOMBRE...: convierte el icono del tema (PNG o
  // SVG) a la cache BMP /tmp/aurora-icons/CLAVE.bmp y escribe la ruta. Lo usa
  // la app Aplicaciones para las apps de Linux que solo traen SVG.
  if (argc > 3 && !strcmp(argv[1], "--icono")) {
    char out[256];
    if (!aw_icon_for(argv[2], (const char *const *)argv + 3, argc - 3, out, sizeof(out))) {
      fprintf(stderr, "aurora-wayland --icono: sin icono para %s (", argv[2]);
      for (int i = 3; i < argc; i++)
        fprintf(stderr, "%s%s", i > 3 ? ", " : "", argv[i]);
      fprintf(stderr, ")\n");
      return 1;
    }
    printf("%s\n", out);
    return 0;
  }
  /* Xwayland con glamor: GLX de las apps X11 por la GPU NVIDIA (libglvnd elegiria Mesa/llvmpipe). */
  if (access("/usr/share/aurora/xglamor", F_OK) == 0)
    setenv("__GLX_VENDOR_LIBRARY_NAME", "nvidia", 0);
  const char *sock = argc > 1 ? argv[1] : "wayland-0";
  g_sockname = sock;
  signal(SIGPIPE, SIG_IGN);
  g_debug = getenv("AW_DEBUG") != NULL;
  g_mock = getenv("AW_MOCK") != NULL;
  if (g_mock && getenv("AW_MOCK_SCREEN"))
    g_mock_screen = sscanf(getenv("AW_MOCK_SCREEN"), "%dx%d", &g_out_w, &g_out_h) == 2;
  if (!g_mock) {
    uint32_t sz = (uint32_t)syscall(ASYS_SCREEN_SIZE, 0, 0, 0, 0, 0);
    if ((sz >> 16) >= 640 && (sz & 0xFFFF) >= 480) {
      g_out_w = (int)(sz >> 16);
      g_out_h = (int)(sz & 0xFFFF);
    }
  }

  g_display = wl_display_create();
  if (!g_display) {
    fprintf(stderr, "[aurora-wayland] wl_display_create fallo\n");
    return 1;
  }
  g_loop = wl_display_get_event_loop(g_display);
  wl_list_init(&g_toplevels);
  wl_list_init(&g_csd_rules);
  csd_rules_load();
  wl_list_init(&g_wins);
  wl_list_init(&g_exports);
  wl_list_init(&g_pointers);
  wl_list_init(&g_keyboards);
  wl_list_init(&g_datadevs);
  wl_list_init(&g_psdevs);
  wl_list_init(&g_offers);

  if (keymap_init() < 0)
    fprintf(stderr, "[aurora-wayland] aviso: sin teclado xkb\n");

  wl_display_init_shm(g_display);
  wl_global_create(g_display, &wl_compositor_interface, 4, NULL, comp_bind);
  wl_global_create(g_display, &wl_subcompositor_interface, 1, NULL, subc_bind);
  wl_global_create(g_display, &wl_output_interface, 3, NULL, output_bind);
  wl_global_create(g_display, &wl_seat_interface, 5, NULL, seat_bind);
  wl_global_create(g_display, &wl_data_device_manager_interface, 3, NULL, dm_bind);
  wl_global_create(g_display, &xdg_wm_base_interface, 4, NULL, wm_bind);
  wl_global_create(g_display, &zwp_primary_selection_device_manager_v1_interface, 1,
                   NULL, psm_bind);
  wl_global_create(g_display, &zwp_linux_dmabuf_v1_interface, 4, NULL, dmabuf_bind);
  if (getenv("AW_EXPLICIT_SYNC") || access("/usr/share/aurora/explicit-sync", F_OK) == 0) {
    wl_global_create(g_display, &wp_linux_drm_syncobj_manager_v1_interface, 1, NULL, sync_mgr_bind);
    fprintf(stderr, "[aurora-wayland] explicit sync (wp_linux_drm_syncobj_v1) anunciado\n");
  }
  wl_global_create(g_display, &wp_viewporter_interface, 1, NULL, viewporter_bind);
  wl_global_create(g_display, &wp_fractional_scale_manager_v1_interface, 1, NULL,
                   fsm_bind);
  wl_global_create(g_display, &wp_cursor_shape_manager_v1_interface, 1, NULL,
                   csm_bind);
  wl_global_create(g_display, &zxdg_output_manager_v1_interface, 2, NULL, xom_bind);
  wl_global_create(g_display, &wp_presentation_interface, 1, NULL, pres_bind);
  wl_global_create(g_display, &zwp_idle_inhibit_manager_v1_interface, 1, NULL,
                   iim_bind);
  wl_global_create(g_display, &xdg_activation_v1_interface, 1, NULL, act_bind);
  wl_global_create(g_display, &xdg_wm_dialog_v1_interface, 1, NULL, dlgm_bind);
  wl_global_create(g_display, &zxdg_exporter_v1_interface, 1, (void *)0, foreign_bind);
  wl_global_create(g_display, &zxdg_exporter_v2_interface, 1, (void *)1, foreign_bind);
  wl_global_create(g_display, &zxdg_importer_v1_interface, 1, (void *)2, foreign_bind);
  wl_global_create(g_display, &zxdg_importer_v2_interface, 1, (void *)3, foreign_bind);
  wl_global_create(g_display, &zxdg_decoration_manager_v1_interface, 1, NULL,
                   deco_mgr_bind);
  wl_global_create(g_display, &org_kde_kwin_server_decoration_manager_interface, 1,
                   NULL, kde_mgr_bind);

  wl_list_init(&g_frame_q);
  g_frame_timer = wl_event_loop_add_timer(g_loop, frame_tick, NULL);
  g_pump_timer = wl_event_loop_add_timer(g_loop, pump_events, NULL);
  wl_event_loop_add_signal(g_loop, SIGCHLD, on_chld, NULL);
  wl_event_loop_add_signal(g_loop, SIGTERM, on_term, NULL);
  wl_event_loop_add_signal(g_loop, SIGINT, on_term, NULL);
  wl_event_loop_add_signal(g_loop, SIGUSR1, on_usr1, NULL); /* Xwayland listo / mock */

  int kfd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (kfd >= 0)
    wl_event_loop_add_fd(g_loop, kfd, WL_EVENT_READABLE, kbd_input, NULL);
  else
    fprintf(stderr, "[aurora-wayland] aviso: sin /dev/input/event0 (%s)\n", strerror(errno));

  int wfd = open("/dev/input/event1", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (wfd >= 0)
    wl_event_loop_add_fd(g_loop, wfd, WL_EVENT_READABLE, wheel_input, NULL);
  else
    fprintf(stderr, "[aurora-wayland] aviso: sin /dev/input/event1 (%s)\n", strerror(errno));

  if (wl_display_add_socket(g_display, sock) < 0) {
    fprintf(stderr, "[aurora-wayland] no se pudo crear el socket '%s' (XDG_RUNTIME_DIR=%s)\n",
            sock, getenv("XDG_RUNTIME_DIR") ? getenv("XDG_RUNTIME_DIR") : "(null)");
    return 1;
  }
  /* [U5] Sesiones de usuarios no root: enlaza el socket en cada
   * /run/user/<uid> existente (el compositor sigue como root; /run/user/0 es
   * 0711, asi que los clientes lo atraviesan sin poder listarlo). */
  if (geteuid() == 0) {
    struct passwd *pw;
    setpwent();
    while ((pw = getpwent())) {
      if (pw->pw_uid < 1000 || pw->pw_uid >= 60000)
        continue;
      char rtd[64], lnk[320], tgt[320];
      snprintf(rtd, sizeof(rtd), "/run/user/%u", pw->pw_uid);
      if (mkdir(rtd, 0700) == 0)
        (void)chown(rtd, pw->pw_uid, pw->pw_gid);
      snprintf(lnk, sizeof(lnk), "%s/%s", rtd, g_sockname);
      snprintf(tgt, sizeof(tgt), "/run/user/0/%s", g_sockname);
      unlink(lnk);
      if (symlink(tgt, lnk) != 0)
        fprintf(stderr, "[aurora-wayland] aviso: symlink %s: %s\n", lnk, strerror(errno));
    }
    endpwent();
  }
  xwm_init();

  if (!g_mock) {
    launchers_load();
    desktop_launchers_load();
    launchers_pin();
  }
  if (g_mock && getenv("AW_MOCK_CTL")) {
    int cfd = open(getenv("AW_MOCK_CTL"), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (cfd >= 0)
      wl_event_loop_add_fd(g_loop, cfd, WL_EVENT_READABLE, mock_ctl, NULL);
  }
  g_launch_timer = wl_event_loop_add_timer(g_loop, launch_poll, NULL);
  wl_event_source_timer_update(g_launch_timer, 100);
  fprintf(stderr, "[aurora-wayland] READY socket=%s\n", sock);
  wl_display_run(g_display);

  fprintf(stderr, "[aurora-wayland] terminado\n");
  wl_display_destroy_clients(g_display);
  wl_display_destroy(g_display);
  return 0;
}
