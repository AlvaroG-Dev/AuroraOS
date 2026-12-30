// kernel/gfx/uiprefs.c — ver uiprefs.h.
#include "uiprefs.h"
#include "../audio_ctl.h"
#include "../backlight.h"
#include "../klog.h"
#include "../string.h"
#include "../sysfs_dyn.h"
#include "compositor.h"
#include "theme.h"
#include <stddef.h>

extern int snprintf(char *buf, size_t size, const char *fmt, ...);
extern int64_t kernel_realtime_ms(void);

volatile int32_t g_uip_tz_offset_s = 0;
volatile uint32_t g_uip_bar = UIP_BAR_DEFAULT;
volatile int g_uip_preset = UIP_PRESET_AURORA;
volatile int g_uip_power_save = 0;

static const uip_preset_t k_presets[UIP_PRESET_COUNT] = {
    [UIP_PRESET_AURORA] = {100, 100, 16, 100, 0},
    [UIP_PRESET_CRISTAL] = {135, 140, 20, 100, 0xFF5AC8FA},
    [UIP_PRESET_SOLIDO] = {0, 0, 12, 100, 0},
    [UIP_PRESET_COMPACTO] = {100, 80, 8, 82, 0},
    [UIP_PRESET_GRAFITO] = {70, 100, 14, 92, 0xFF8E9AAF},
};

const uip_preset_t *uiprefs_preset(void) {
  int p = g_uip_preset;
  if (p < 0 || p >= UIP_PRESET_COUNT)
    p = 0;
  return &k_presets[p];
}

// Dias desde 1970-01-01 -> fecha civil (algoritmo de H. Hinnant).
int uip_corner_radius(void) { return uiprefs_preset()->corner_radius; }

int uip_glass_blur(int base) {
  int b = base * uiprefs_preset()->blur_scale_pct / 100;
  return b < 1 ? 1 : b;
}

uint32_t uip_accent(void) {
  uint32_t a = uiprefs_preset()->accent;
  return a ? a : AURORA_ACCENT_BASE;
}

// Barras de volumen y brillo: el verde de siempre apagado, que en una barra
// larga satura; los acentos de los pre-ajustes ya son suaves.
uint32_t uip_level_color(void) {
  uint32_t a = uiprefs_preset()->accent;
  return a ? a : g_theme->light ? 0xFF4FA883 : 0xFF57B88D;
}

int dock_icon_base(void) { return 60 * uiprefs_preset()->dock_scale_pct / 100; }

int uip_epoch_to_dt(int64_t t, rtc_datetime_t *o) {
  int64_t days = t / 86400, rem = t % 86400;
  if (rem < 0) {
    rem += 86400;
    days--;
  }
  o->hour = (uint8_t)(rem / 3600);
  o->minute = (uint8_t)((rem % 3600) / 60);
  o->second = (uint8_t)(rem % 60);
  int wday = (int)((days + 4) % 7);
  if (wday < 0)
    wday += 7;
  int64_t z = days + 719468;
  int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  int64_t doe = z - era * 146097;
  int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  int64_t y = yoe + era * 400;
  int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  int64_t mp = (5 * doy + 2) / 153;
  int64_t d = doy - (153 * mp + 2) / 5 + 1;
  int64_t m = mp < 10 ? mp + 3 : mp - 9;
  if (m <= 2)
    y++;
  o->day = (uint8_t)d;
  o->month = (uint8_t)m;
  o->year = (uint16_t)y;
  o->century = (uint8_t)(y / 100);
  return wday;
}

int local_read_datetime(rtc_datetime_t *out) {
  int64_t ms = kernel_realtime_ms();
  if (ms <= 0)
    return rtc_read_datetime(out);
  uip_epoch_to_dt(ms / 1000 + g_uip_tz_offset_s, out);
  return 1;
}

static long parse_long(const char *b, size_t n, long *out) {
  size_t i = 0;
  int neg = 0;
  long v = 0;
  while (i < n && (b[i] == ' ' || b[i] == '\t'))
    i++;
  if (i < n && (b[i] == '-' || b[i] == '+'))
    neg = b[i++] == '-';
  if (i >= n || b[i] < '0' || b[i] > '9')
    return -22;
  if (i + 1 < n && b[i] == '0' && (b[i + 1] == 'x' || b[i + 1] == 'X')) {
    i += 2;
    for (; i < n; i++) {
      char c = b[i];
      int d = c >= '0' && c <= '9' ? c - '0'
              : c >= 'a' && c <= 'f' ? c - 'a' + 10
              : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
      if (d < 0)
        break;
      v = v * 16 + d;
    }
  } else {
    for (; i < n && b[i] >= '0' && b[i] <= '9'; i++)
      v = v * 10 + (b[i] - '0');
  }
  *out = neg ? -v : v;
  return 0;
}

enum { K_TZ, K_BAR, K_PRESET, K_POWER, K_VOLUME, K_MUTE, K_BRIGHT, K_AUDIO, K_LEVEL_COLOR };

static long uip_show(void *ctx, char *buf, size_t size) {
  switch ((int)(intptr_t)ctx) {
  case K_TZ: return snprintf(buf, size, "%d\n", (int)g_uip_tz_offset_s);
  case K_BAR: return snprintf(buf, size, "0x%x\n", (unsigned)g_uip_bar);
  case K_PRESET: return snprintf(buf, size, "%d\n", g_uip_preset);
  case K_POWER: return snprintf(buf, size, "%d\n", g_uip_power_save);
  case K_VOLUME: return snprintf(buf, size, "%d\n", ksnd_get_volume());
  case K_MUTE: return snprintf(buf, size, "%d\n", ksnd_get_mute());
  case K_BRIGHT: return snprintf(buf, size, "%d\n", kbl_get_percent());
  case K_LEVEL_COLOR: return snprintf(buf, size, "0x%x\n", (unsigned)uip_level_color());
  case K_AUDIO: return snprintf(buf, size, "%s\n", ksnd_name());
  }
  return -22;
}

static long uip_store(void *ctx, const char *buf, size_t len) {
  long v;
  if (parse_long(buf, len, &v) < 0)
    return -22;
  switch ((int)(intptr_t)ctx) {
  case K_TZ:
    if (v < -14 * 3600 || v > 14 * 3600)
      return -22;
    g_uip_tz_offset_s = (int32_t)v;
    compositor_notify_clock_tick();
    break;
  case K_BAR:
    g_uip_bar = (uint32_t)v & 0xFFFF;
    compositor_notify_clock_tick();
    compositor_restyle();
    break;
  case K_PRESET:
    if (v < 0 || v >= UIP_PRESET_COUNT)
      return -22;
    if (g_uip_preset != (int)v) {
      g_uip_preset = (int)v;
      LOG_INFO("[uiprefs] pre-ajuste de apariencia %d", (int)v);
      compositor_restyle();
    }
    break;
  case K_POWER:
    g_uip_power_save = v ? 1 : 0;
    break;
  case K_VOLUME:
    if (v < 0 || v > 100)
      return -22;
    if (ksnd_set_volume((int)v))
      return -19;
    break;
  case K_MUTE:
    if (ksnd_set_mute(v != 0))
      return -19;
    break;
  case K_BRIGHT:
    if (v < 0 || v > 100)
      return -22;
    if (kbl_set_percent((int)v))
      return -19;
    break;
  default:
    return -22;
  }
  return (long)len;
}

static const sysfs_dyn_attr_ops_t uip_ops = {.show = uip_show, .store = uip_store};

void uiprefs_init(void) {
  sysfs_dyn_add_attr("kernel/aurora/tz_offset", &uip_ops, (void *)(intptr_t)K_TZ, 0644);
  sysfs_dyn_add_attr("kernel/aurora/menubar", &uip_ops, (void *)(intptr_t)K_BAR, 0644);
  sysfs_dyn_add_attr("kernel/aurora/preset", &uip_ops, (void *)(intptr_t)K_PRESET, 0644);
  sysfs_dyn_add_attr("kernel/aurora/power_save", &uip_ops, (void *)(intptr_t)K_POWER, 0644);
  /* Volumen y brillo son de quien usa el equipo, no solo de root. */
  sysfs_dyn_add_attr("kernel/aurora/volume", &uip_ops, (void *)(intptr_t)K_VOLUME, 0666);
  sysfs_dyn_add_attr("kernel/aurora/mute", &uip_ops, (void *)(intptr_t)K_MUTE, 0666);
  sysfs_dyn_add_attr("kernel/aurora/brightness", &uip_ops, (void *)(intptr_t)K_BRIGHT, 0666);
  sysfs_dyn_add_attr("kernel/aurora/level_color", &uip_ops, (void *)(intptr_t)K_LEVEL_COLOR, 0444);
  sysfs_dyn_add_attr("kernel/aurora/audio_device", &uip_ops, (void *)(intptr_t)K_AUDIO, 0444);
}
