// kernel/gfx/sysstatus.c — ver sysstatus.h
#include "sysstatus.h"
#include "notify.h"
#include "../acpi_aml.h"
#include "../audio_ctl.h"
#include "../backlight.h"
#include "../cmdline.h"
#include "../kthread.h"
#include "../net/netif.h"
#include "../spinlock.h"
#include "../string.h"
#include "../time.h"
#include "../wait.h"
#include "../sysfs_dyn.h"
#include "uiprefs.h"

extern int snprintf(char *buf, size_t size, const char *fmt, ...);

/* Datos de la bateria para /sys/class/power_supply/BAT0 (Configuracion >
 * Bateria, upower...). Unidades de ACPI: mWh/mW o mAh/mA segun `unit`. */
typedef struct {
  uint32_t unit; /* 0 = mWh, 1 = mAh */
  uint32_t design, full, rem, rate, volt, design_volt, cycles, state;
  int valid;
} bat_info_t;
static bat_info_t g_bi;
static int g_bat_sysfs;

static spinlock_t g_lock;
static sys_status_t g_st;
static volatile uint32_t g_gen = 1;
void (*sysstatus_wifi_cmd_hook)(const char *cmd);

static int s_eq(const char *a, const char *b, int n) {
  for (int i = 0; i < n; i++)
    if (a[i] != b[i])
      return 0;
  return 1;
}

static int bytes_eq(const void *a, const void *b, size_t n) {
  const uint8_t *x = a, *y = b;
  for (size_t i = 0; i < n; i++)
    if (x[i] != y[i])
      return 0;
  return 1;
}

/* Avisos del sistema por cambios de red y batería. */
#define NET_ICON "/system/icons/app-configuracion.bmp"
static void notify_changes(const sys_status_t *o, const sys_status_t *n) {
  char b[96];
  if (n->wifi_state == SYS_WIFI_CONNECTED && o->wifi_state != SYS_WIFI_CONNECTED) {
    snprintf(b, sizeof(b), "Conectado a %s", n->wifi_ssid[0] ? n->wifi_ssid : "la red");
    notify_post("Red", "Wi-Fi", b, NET_ICON);
  } else if (o->wifi_state == SYS_WIFI_CONNECTED &&
             n->wifi_state != SYS_WIFI_CONNECTED && !n->wifi_off) {
    snprintf(b, sizeof(b), "Desconectado de %s", o->wifi_ssid[0] ? o->wifi_ssid : "la red");
    notify_post("Red", "Wi-Fi", b, NET_ICON);
  } else if (n->wifi_state == SYS_WIFI_FAILED && o->wifi_state != SYS_WIFI_FAILED) {
    snprintf(b, sizeof(b), "No se pudo conectar a %s", n->wifi_ssid[0] ? n->wifi_ssid : "la red");
    notify_post("Red", "Wi-Fi", b, NET_ICON);
  }
  if (n->eth_up && !o->eth_up)
    notify_post("Red", "Ethernet", "Conectado por cable", NET_ICON);
  else if (!n->eth_up && o->eth_up)
    notify_post("Red", "Ethernet", "Cable desconectado", NET_ICON);
  if (n->bat_present && o->bat_present && !n->bat_charging) {
    int lim = (n->bat_percent <= 10 && o->bat_percent > 10)   ? 10
              : (n->bat_percent <= 20 && o->bat_percent > 20) ? 20
                                                              : 0;
    if (lim) {
      snprintf(b, sizeof(b), "Queda un %d %%. Conecta el cargador.", n->bat_percent);
      notify_post("Batería", "Batería baja", b, NET_ICON);
    }
  }
}

static int g_committed; /* el primer estado (arranque) no avisa */
static void commit(const sys_status_t *n) {
  sys_status_t old;
  int changed = 0, first;
  unsigned long f = spin_lock_irqsave(&g_lock);
  if (!bytes_eq(&g_st, n, sizeof(*n))) {
    old = g_st;
    g_st = *n;
    g_gen++;
    changed = 1;
  }
  first = !g_committed;
  g_committed = 1;
  spin_unlock_irqrestore(&g_lock, f);
  if (changed && !first)
    notify_changes(&old, n);
}

void sysstatus_get(sys_status_t *out) {
  unsigned long f = spin_lock_irqsave(&g_lock);
  *out = g_st;
  spin_unlock_irqrestore(&g_lock, f);
}

uint32_t sysstatus_generation(void) { return g_gen; }

int sysstatus_bars(int dbm) {
  if (dbm == 0)
    return 3;
  if (dbm >= -60)
    return 3;
  if (dbm >= -72)
    return 2;
  if (dbm >= -84)
    return 1;
  return 0;
}

/* ---------------- Wi-Fi ---------------- */
static int parse_int(const char **p) {
  const char *s = *p;
  int neg = 0, v = 0;
  if (*s == '-') {
    neg = 1;
    s++;
  }
  while (*s >= '0' && *s <= '9')
    v = v * 10 + (*s++ - '0');
  *p = s;
  return neg ? -v : v;
}

static void copy_field(char *dst, int cap, const char *s, const char *end) {
  int n = 0;
  while (s < end && *s != '\n' && n < cap - 1)
    dst[n++] = *s++;
  dst[n] = '\0';
}

static char g_wifi_if[8];

void sysstatus_wifi_publish(const char *snap, size_t len) {
  sys_status_t n;
  sysstatus_get(&n);
  n.wifi_state = SYS_WIFI_NONE;
  n.wifi_ssid[0] = '\0';
  n.wifi_signal = 0;
  n.nnets = 0;
  int have_iface = 0;
  const char *p = snap, *end = snap + len;
  while (p < end) {
    const char *eol = p;
    while (eol < end && *eol != '\n')
      eol++;
    if (eol - p > 6 && s_eq(p, "state ", 6)) {
      const char *v = p + 6;
      if (s_eq(v, "connected", 9))
        n.wifi_state = SYS_WIFI_CONNECTED;
      else if (s_eq(v, "scanning", 8))
        n.wifi_state = SYS_WIFI_SCANNING;
      else if (s_eq(v, "connecting", 10) || s_eq(v, "handshake", 9))
        n.wifi_state = SYS_WIFI_CONNECTING;
      else if (s_eq(v, "failed", 6))
        n.wifi_state = SYS_WIFI_FAILED;
      else
        n.wifi_state = SYS_WIFI_IDLE;
    } else if (eol - p > 6 && s_eq(p, "iface ", 6)) {
      have_iface = !s_eq(p + 6, "none", 4);
      /* nombre de la interfaz Wi-Fi (los NIC de LinuxKPI se llaman todos ethN) */
      g_wifi_if[0] = '\0';
      if (have_iface)
        copy_field(g_wifi_if, sizeof(g_wifi_if), p + 6, eol);
    } else if (eol - p > 5 && s_eq(p, "ssid ", 5)) {
      copy_field(n.wifi_ssid, sizeof(n.wifi_ssid), p + 5, eol);
    } else if (eol - p > 4 && s_eq(p, "bss ", 4)) {
      /* bss <mac> <freq> <dBm> <seguridad> <ssid> */
      const char *q = p + 4;
      int field = 0;
      int sig = 0, secure = 0;
      while (q < eol && field < 4) {
        while (q < eol && *q != ' ')
          q++;
        while (q < eol && *q == ' ')
          q++;
        field++;
        if (field == 2)
          sig = parse_int(&q), q--;
        if (field == 3)
          secure = !s_eq(q, "open", 4);
      }
      char ssid[33]; /* q ya apunta al SSID (puede llevar espacios) */
      copy_field(ssid, sizeof(ssid), q, eol);
      if (!ssid[0])
        goto next; /* red oculta */
      /* una entrada por SSID: la de mejor señal */
      int k;
      for (k = 0; k < n.nnets; k++) {
        int j = 0;
        while (ssid[j] && ssid[j] == n.nets[k].ssid[j])
          j++;
        if (!ssid[j] && !n.nets[k].ssid[j])
          break;
      }
      if (k < n.nnets) {
        if (sig > n.nets[k].signal)
          n.nets[k].signal = sig;
      } else {
        sys_wifi_net_t *w;
        if (n.nnets < SYS_WIFI_MAX_NETS) {
          w = &n.nets[n.nnets++];
        } else {
          /* lista llena: sustituir la más débil si esta es mejor */
          int weak = 0;
          for (int m = 1; m < n.nnets; m++)
            if (n.nets[m].signal < n.nets[weak].signal)
              weak = m;
          if (sig <= n.nets[weak].signal)
            goto next;
          w = &n.nets[weak];
        }
        for (int j = 0; j < 33; j++)
          w->ssid[j] = ssid[j];
        w->signal = sig;
        w->secure = secure;
      }
    }
  next:
    p = eol + 1;
  }
  if (!have_iface)
    n.wifi_state = SYS_WIFI_NONE;
  /* ordenar por señal (pocas entradas: inserción) */
  for (int i = 1; i < n.nnets; i++) {
    sys_wifi_net_t t = n.nets[i];
    int j = i - 1;
    while (j >= 0 && n.nets[j].signal < t.signal) {
      n.nets[j + 1] = n.nets[j];
      j--;
    }
    n.nets[j + 1] = t;
  }
  if (n.wifi_state == SYS_WIFI_CONNECTED)
    for (int k = 0; k < n.nnets; k++) {
      int j = 0;
      while (n.wifi_ssid[j] && n.wifi_ssid[j] == n.nets[k].ssid[j])
        j++;
      if (!n.wifi_ssid[j] && !n.nets[k].ssid[j])
        n.wifi_signal = n.nets[k].signal;
    }
  commit(&n);
}

int sysstatus_wifi_cmd(const char *cmd) {
  if (!sysstatus_wifi_cmd_hook)
    return -1;
  sysstatus_wifi_cmd_hook(cmd);
  return 0;
}

void sysstatus_set_wifi_off(int off) {
  sys_status_t n;
  sysstatus_get(&n);
  n.wifi_off = off;
  commit(&n);
  sysstatus_wifi_cmd(off ? "disconnect" : "scan");
}

/* ---------------- Ethernet ---------------- */
static int eth_up(void) {
  int c = netif_count();
  for (int i = 0; i < c; i++) {
    netif_t *n = netif_get_by_index(i);
    if (!n || n->is_loopback || !n->is_up || !n->ip)
      continue;
    if (n->name[0] == 'w' || (g_wifi_if[0] && !strcmp(n->name, g_wifi_if)))
      continue; /* la interfaz Wi-Fi la cuenta el estado Wi-Fi */
    return 1;
  }
  return 0;
}

/* ---------------- Batería (ACPI _BST/_BIF/_BIX) ---------------- */
static char g_bat_path[96];
static int g_bat_tries;

static int read_battery_locked(int *pct, int *charging) {
  if (!g_bat_path[0]) {
    if (g_bat_tries++ > 2 || aml_find_battery(g_bat_path, sizeof(g_bat_path)))
      return 0;
  }
  char p[110];
  size_t l = 0;
  while (g_bat_path[l] && l < sizeof(p) - 6) {
    p[l] = g_bat_path[l];
    l++;
  }
  aml_object_t **e;
  uint32_t cnt;
  uint64_t full = 0;
  bat_info_t bi = {0};
  /* _BIX: [1] unidad, [2] diseño, [3] última carga completa, [5] voltaje de
   * diseño, [8] ciclos. _BIF: [0] unidad, [1] diseño, [2] carga completa,
   * [4] voltaje. */
  for (int k = 0; k < 2 && !full; k++) {
    const char *m = k == 0 ? "._BIX" : "._BIF";
    for (int j = 0; j < 6; j++)
      p[l + j] = m[j];
    if (aml_get_package(p, &e, &cnt) == 0) {
      uint32_t idx = k == 0 ? 3 : 2;
      if (cnt > idx)
        full = aml_to_integer(e[idx]);
      if (k == 0 && cnt > 8) {
        bi.unit = (uint32_t)aml_to_integer(e[1]);
        bi.design = (uint32_t)aml_to_integer(e[2]);
        bi.design_volt = (uint32_t)aml_to_integer(e[5]);
        bi.cycles = (uint32_t)aml_to_integer(e[8]);
      } else if (k == 1 && cnt > 4) {
        bi.unit = (uint32_t)aml_to_integer(e[0]);
        bi.design = (uint32_t)aml_to_integer(e[1]);
        bi.design_volt = (uint32_t)aml_to_integer(e[4]);
      }
    }
  }
  const char *b = "._BST";
  for (int j = 0; j < 6; j++)
    p[l + j] = b[j];
  if (aml_get_package(p, &e, &cnt) || cnt < 3)
    return 0;
  uint64_t state = aml_to_integer(e[0]);
  uint64_t rem = aml_to_integer(e[2]);
  if (!full || full == 0xFFFFFFFFu || rem == 0xFFFFFFFFu || rem > full * 2)
    return 0; /* sin datos fiables (p. ej. campos del EC aún sin soporte) */
  bi.state = (uint32_t)state;
  bi.rate = (uint32_t)aml_to_integer(e[1]);
  bi.volt = cnt > 3 ? (uint32_t)aml_to_integer(e[3]) : 0;
  bi.full = (uint32_t)full;
  bi.rem = (uint32_t)rem;
  bi.valid = 1;
  if (bi.rate == 0xFFFFFFFFu)
    bi.rate = 0;
  if (bi.volt == 0xFFFFFFFFu)
    bi.volt = 0;
  if (bi.design == 0xFFFFFFFFu)
    bi.design = 0;
  if (bi.cycles == 0xFFFFFFFFu)
    bi.cycles = 0;
  {
    unsigned long f = spin_lock_irqsave(&g_lock);
    g_bi = bi;
    spin_unlock_irqrestore(&g_lock, f);
  }
  int v = (int)(rem * 100 / full);
  *pct = v > 100 ? 100 : v;
  *charging = (state & 2) ? 1 : 0;
  return 1;
}

/* Los temporales del intérprete AML van a un arena que se recicla en cada
 * lectura, así la consulta periódica no va llenando el heap. */
static int read_battery(int *pct, int *charging) {
  aml_scratch_begin();
  int r = read_battery_locked(pct, charging);
  aml_scratch_end();
  return r;
}

/* ---------------- /sys/class/power_supply ---------------- */
enum { PS_STATUS, PS_CAPACITY, PS_EN_NOW, PS_EN_FULL, PS_EN_DESIGN, PS_POWER, PS_VOLT,
       PS_CYCLES, PS_UEVENT, PS_AC_ONLINE, PS_TYPE_BAT, PS_TYPE_AC, PS_PRESENT };

static long ps_show(void *ctx, char *buf, size_t size) {
  bat_info_t b;
  sys_status_t st;
  unsigned long f = spin_lock_irqsave(&g_lock);
  b = g_bi;
  st = g_st;
  spin_unlock_irqrestore(&g_lock, f);
  /* En Linux: energia en uWh, potencia en uW, voltaje en uV. Si la bateria
   * cuenta en mAh se pasa a mWh con el voltaje de diseño. */
  uint64_t k = 1000;
  uint64_t dv = b.design_volt ? b.design_volt : (b.volt ? b.volt : 11100);
  uint64_t mul = b.unit == 1 ? dv : 1000; /* mAh * mV = uWh */
  uint64_t en_now = (uint64_t)b.rem * mul, en_full = (uint64_t)b.full * mul,
           en_des = (uint64_t)b.design * mul, pw = (uint64_t)b.rate * mul;
  (void)k;
  const char *status = (b.state & 2) ? "Charging"
                       : (b.state & 1) ? "Discharging"
                       : (st.bat_percent >= 98 ? "Full" : "Not charging");
  switch ((int)(intptr_t)ctx) {
  case PS_STATUS: return snprintf(buf, size, "%s\n", status);
  case PS_CAPACITY: return snprintf(buf, size, "%d\n", st.bat_percent);
  case PS_EN_NOW: return snprintf(buf, size, "%llu\n", (unsigned long long)en_now);
  case PS_EN_FULL: return snprintf(buf, size, "%llu\n", (unsigned long long)en_full);
  case PS_EN_DESIGN: return snprintf(buf, size, "%llu\n", (unsigned long long)en_des);
  case PS_POWER: return snprintf(buf, size, "%llu\n", (unsigned long long)pw);
  case PS_VOLT: return snprintf(buf, size, "%llu\n", (unsigned long long)b.volt * 1000ULL);
  case PS_CYCLES: return snprintf(buf, size, "%u\n", b.cycles);
  case PS_PRESENT: return snprintf(buf, size, "1\n");
  case PS_TYPE_BAT: return snprintf(buf, size, "Battery\n");
  case PS_TYPE_AC: return snprintf(buf, size, "Mains\n");
  case PS_AC_ONLINE: return snprintf(buf, size, "%d\n", (b.state & 1) ? 0 : 1);
  case PS_UEVENT:
    return snprintf(buf, size,
                    "POWER_SUPPLY_NAME=BAT0\nPOWER_SUPPLY_TYPE=Battery\nPOWER_SUPPLY_PRESENT=1\n"
                    "POWER_SUPPLY_STATUS=%s\nPOWER_SUPPLY_CAPACITY=%d\n"
                    "POWER_SUPPLY_ENERGY_NOW=%llu\nPOWER_SUPPLY_ENERGY_FULL=%llu\n"
                    "POWER_SUPPLY_ENERGY_FULL_DESIGN=%llu\nPOWER_SUPPLY_POWER_NOW=%llu\n"
                    "POWER_SUPPLY_VOLTAGE_NOW=%llu\nPOWER_SUPPLY_CYCLE_COUNT=%u\n",
                    status, st.bat_percent, (unsigned long long)en_now,
                    (unsigned long long)en_full, (unsigned long long)en_des,
                    (unsigned long long)pw, (unsigned long long)b.volt * 1000ULL, b.cycles);
  }
  return -22;
}
static const sysfs_dyn_attr_ops_t ps_ops = {.show = ps_show, .store = NULL};

static void ps_register(void) {
  static const struct {
    const char *n;
    int id;
  } bat[] = {{"status", PS_STATUS},         {"capacity", PS_CAPACITY},
             {"energy_now", PS_EN_NOW},      {"energy_full", PS_EN_FULL},
             {"energy_full_design", PS_EN_DESIGN}, {"power_now", PS_POWER},
             {"voltage_now", PS_VOLT},       {"cycle_count", PS_CYCLES},
             {"uevent", PS_UEVENT},          {"type", PS_TYPE_BAT},
             {"present", PS_PRESENT}};
  char p[96];
  for (unsigned i = 0; i < sizeof(bat) / sizeof(bat[0]); i++) {
    snprintf(p, sizeof(p), "class/power_supply/BAT0/%s", bat[i].n);
    sysfs_dyn_add_attr(p, &ps_ops, (void *)(intptr_t)bat[i].id, 0444);
  }
  sysfs_dyn_add_attr("class/power_supply/AC/online", &ps_ops, (void *)(intptr_t)PS_AC_ONLINE, 0444);
  sysfs_dyn_add_attr("class/power_supply/AC/type", &ps_ops, (void *)(intptr_t)PS_TYPE_AC, 0444);
}

/* ---------------- Hilo ---------------- */
static wait_queue_t g_wq;
static bool never(void *a) {
  (void)a;
  return false;
}

static int sysstatus_thread(void *arg) {
  (void)arg;
  int tick = 0;
  backlight_start(); /* ACPI video + hilo que aplica el brillo (puede evaluar AML) */
  for (;;) {
    sys_status_t n;
    sysstatus_get(&n);
    n.eth_up = eth_up();
    if (tick % 2 == 0) { /* batería cada 2 s: el cargador se nota enseguida */
      int pct = 0, ch = 0;
      n.bat_present = read_battery(&pct, &ch);
      n.bat_percent = pct;
      n.bat_charging = ch;
      if (n.bat_present && !g_bat_sysfs) {
        g_bat_sysfs = 1;
        ps_register();
      }
      char fb[8]; /* aur.fakebat=NN: batería simulada (pruebas de la barra en QEMU) */
      if (!n.bat_present && cmdline_get("aur.fakebat", fb, sizeof(fb)) > 0) {
        int v = 0;
        for (const char *q = fb; *q >= '0' && *q <= '9'; q++)
          v = v * 10 + (*q - '0');
        n.bat_present = 1;
        n.bat_percent = v > 100 ? 100 : v;
        /* Datos de ejemplo para la pagina de Bateria (45 Wh, 11,4 V). */
        unsigned long fl = spin_lock_irqsave(&g_lock);
        g_bi.unit = 0;
        g_bi.design = 45000;
        g_bi.full = 41200;
        g_bi.rem = (uint32_t)(41200ULL * (uint32_t)n.bat_percent / 100);
        g_bi.rate = 7800;
        g_bi.volt = 11400;
        g_bi.design_volt = 11100;
        g_bi.cycles = 132;
        g_bi.state = 1;
        g_bi.valid = 1;
        spin_unlock_irqrestore(&g_lock, fl);
        if (!g_bat_sysfs) {
          g_bat_sysfs = 1;
          ps_register();
        }
      }
    }
    n.audio_present = ksnd_present();
    commit(&n);
    /* Estado de la Wi-Fi cada 2 s (solo relee el estado, no escanea): el icono
     * se ilumina al conectar en vez de esperar al refresco de 30 s. */
    if (tick % 2 == 0 && !n.wifi_off)
      sysstatus_wifi_cmd("refresh");
    tick++;
    /* Ahorro de energia: el estado (bateria, red) se mira cada 3 s, no cada 1. */
    wait_event_timeout(&g_wq, never, NULL, (g_uip_power_save ? 3 : 1) * KERNEL_HZ);
  }
  return 0;
}

void sysstatus_start(void) {
  spin_init(&g_lock);
  wait_queue_init(&g_wq);
  kthread_run(sysstatus_thread, NULL, "sysstatus");
}
