// user/lib/aurora_uiprefs.h — preferencias del escritorio guardadas en
// /data/aurora-ui.conf (zona horaria, barra superior, pre-ajuste de apariencia,
// ahorro de energia) y su paso al kernel por /sys/kernel/aurora/*.
//
// Lo usan Configuracion (las cambia) y el servicio escritorio (las aplica al
// arrancar y recalcula cada minuto el desfase horario: cambio de hora de
// verano/invierno). Cabecera de solo funciones static: incluir en un .c.
#ifndef AURORA_UIPREFS_H
#define AURORA_UIPREFS_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
/* Solo stdio/stdlib/string/time: las apps nativas mezclan glibc con las
 * cabeceras propias de user/lib (que declaran open/read a su manera). */

#define UIP_CONF "/data/aurora-ui.conf"
#define UIP_SYS "/sys/kernel/aurora/"

/* Mismos bits que kernel/gfx/uiprefs.h */
#define UIP_BAR_SECONDS 0x0001
#define UIP_BAR_WEEKDAY 0x0002
#define UIP_BAR_DATE 0x0004
#define UIP_BAR_12H 0x0008
#define UIP_BAR_BATPCT 0x0010
#define UIP_BAR_CPU 0x0020
#define UIP_BAR_RAM 0x0040
#define UIP_BAR_NET 0x0080
#define UIP_BAR_VOL 0x0100
#define UIP_BAR_BAT 0x0200
#define UIP_BAR_YEAR 0x0400
#define UIP_BAR_DEFAULT (UIP_BAR_WEEKDAY | UIP_BAR_DATE | UIP_BAR_NET | UIP_BAR_VOL | UIP_BAR_BAT | UIP_BAR_BATPCT)

typedef struct {
  char tz[64];        /* "Europe/Madrid"; vacio = UTC */
  unsigned menubar;   /* UIP_BAR_* */
  int preset;         /* 0..4 */
  int power_save;     /* 0/1 */
  int bat_limit;      /* aviso de bateria baja (%), 0 = no */
  int auto_time;      /* poner en hora por internet (1 = si) */
} uip_conf_t;

static void uip_defaults(uip_conf_t *c) {
  memset(c, 0, sizeof(*c));
  c->menubar = UIP_BAR_DEFAULT;
  c->bat_limit = 15;
  c->auto_time = 1;
}

static void uip_load(uip_conf_t *c) {
  uip_defaults(c);
  FILE *f = fopen(UIP_CONF, "r");
  if (!f)
    return;
  char ln[160];
  while (fgets(ln, sizeof(ln), f)) {
    char *nl = strchr(ln, '\n');
    if (nl)
      *nl = 0;
    char *eq = strchr(ln, '=');
    if (!eq)
      continue;
    *eq = 0;
    const char *k = ln, *v = eq + 1;
    if (!strcmp(k, "tz"))
      snprintf(c->tz, sizeof(c->tz), "%s", v);
    else if (!strcmp(k, "menubar"))
      c->menubar = (unsigned)strtoul(v, NULL, 0);
    else if (!strcmp(k, "preset"))
      c->preset = atoi(v);
    else if (!strcmp(k, "power_save"))
      c->power_save = atoi(v);
    else if (!strcmp(k, "bat_limit"))
      c->bat_limit = atoi(v);
    else if (!strcmp(k, "auto_time"))
      c->auto_time = atoi(v);
  }
  fclose(f);
}

static int uip_save(const uip_conf_t *c) {
  FILE *f = fopen(UIP_CONF ".new", "w");
  if (!f)
    return -1;
  fprintf(f, "tz=%s\nmenubar=0x%x\npreset=%d\npower_save=%d\nbat_limit=%d\nauto_time=%d\n",
          c->tz, c->menubar, c->preset, c->power_save, c->bat_limit, c->auto_time);
  fflush(f);
  fclose(f);
  return rename(UIP_CONF ".new", UIP_CONF);
}

static int uip_sys_write(const char *name, const char *val) {
  char p[96];
  snprintf(p, sizeof(p), UIP_SYS "%s", name);
  FILE *f = fopen(p, "w");
  if (!f)
    return -1;
  size_t n = strlen(val);
  int ok = fwrite(val, 1, n, f) == n;
  ok = (fclose(f) == 0) && ok;
  return ok ? 0 : -1;
}

static int uip_zone_valid(const char *z) {
  if (!z[0] || z[0] == '/' || strstr(z, ".."))
    return 0;
  char p[160];
  snprintf(p, sizeof(p), "/usr/share/zoneinfo/%s", z);
  FILE *f = fopen(p, "rb");
  if (!f)
    return 0;
  fclose(f);
  return 1;
}

/* Desfase actual (s) de la zona `z` respecto a UTC, con horario de verano. */
static long uip_zone_offset(const char *z) {
  if (!uip_zone_valid(z))
    return 0;
  char tz[96];
  snprintf(tz, sizeof(tz), ":%s", z);
  setenv("TZ", tz, 1);
  tzset();
  time_t now = time(NULL);
  struct tm tm;
  localtime_r(&now, &tm);
  return tm.tm_gmtoff;
}

/* Copia la zona a /etc/localtime (para date, Firefox, Python...). */
static void uip_install_localtime(const char *z) {
  if (!uip_zone_valid(z))
    return;
  char p[160];
  snprintf(p, sizeof(p), "/usr/share/zoneinfo/%s", z);
  FILE *in = fopen(p, "rb");
  if (!in)
    return;
  FILE *out = fopen("/etc/localtime.new", "wb");
  if (out) {
    char b[4096];
    size_t n;
    int ok = 1;
    while ((n = fread(b, 1, sizeof(b), in)) > 0)
      if (fwrite(b, 1, n, out) != n) {
        ok = 0;
        break;
      }
    ok = (fclose(out) == 0) && ok;
    if (ok)
      rename("/etc/localtime.new", "/etc/localtime");
  }
  fclose(in);
  FILE *f = fopen("/etc/timezone", "w");
  if (f) {
    fprintf(f, "%s\n", z);
    fclose(f);
  }
}

static void uip_apply_tz(const uip_conf_t *c) {
  char b[24];
  snprintf(b, sizeof(b), "%ld", c->tz[0] ? uip_zone_offset(c->tz) : 0L);
  uip_sys_write("tz_offset", b);
}

static void uip_apply_all(const uip_conf_t *c) {
  char b[24];
  uip_apply_tz(c);
  snprintf(b, sizeof(b), "0x%x", c->menubar);
  uip_sys_write("menubar", b);
  snprintf(b, sizeof(b), "%d", c->preset);
  uip_sys_write("preset", b);
  snprintf(b, sizeof(b), "%d", c->power_save);
  uip_sys_write("power_save", b);
}

/* Hora UTC de internet: cabecera Date de una respuesta HTTP (sin NTP; curl
 * ya resuelve nombres y sale por el proxy si lo hay). 0 si no hay red. */
static long long uip_days_from_civil(int y, int m, int d) {
  y -= m <= 2;
  long long era = (y >= 0 ? y : y - 399) / 400;
  long long yoe = y - era * 400;
  long long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe - 719468;
}

static long long uip_net_time(void) {
  static const char *const hosts[] = {"http://www.google.com/", "http://deb.debian.org/",
                                      "http://archive.ubuntu.com/"};
  static const char *const mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  for (int h = 0; h < 3; h++) {
    char cmd[160];
    snprintf(cmd, sizeof(cmd), "curl -sI -m 8 %s 2>/dev/null", hosts[h]);
    FILE *p = popen(cmd, "r");
    if (!p)
      return 0;
    char ln[256];
    long long t = 0;
    while (fgets(ln, sizeof(ln), p)) {
      if (strncasecmp(ln, "date:", 5))
        continue;
      char wd[8], ms[8];
      int d, y, hh, mm, ss;
      if (sscanf(ln + 5, " %7[^,], %d %7s %d %d:%d:%d", wd, &d, ms, &y, &hh, &mm, &ss) == 7) {
        for (int m = 0; m < 12; m++)
          if (!strcmp(ms, mon[m]))
            t = uip_days_from_civil(y, m + 1, d) * 86400LL + hh * 3600 + mm * 60 + ss;
      }
    }
    pclose(p);
    if (t > 1700000000LL)
      return t;
  }
  return 0;
}

#endif
