// kernel/rtc.c
#include "ktime.h"
#include "rtc.h"
#include "klog.h"
#include "serial.h"

#define CMOS_ADDR 0x70
#define CMOS_DATA 0x71

#define RTC_REG_SECONDS 0x00
#define RTC_REG_MINUTES 0x02
#define RTC_REG_HOURS 0x04
#define RTC_REG_DAY 0x07
#define RTC_REG_MONTH 0x08
#define RTC_REG_YEAR 0x09
#define RTC_REG_STATUS_A 0x0A
#define RTC_REG_STATUS_B 0x0B
#define RTC_REG_CENTURY 0x32

/*
 * Bit 7 of CMOS_ADDR controls the external NMI mask. Port 0x70 is an index
 * register and is not a reliable source for reading the current NMI state on
 * all PC-compatible hardware, so keep the state in software instead.
 *
 * AuroraOS enables NMI while running normally. Any future code that needs to
 * mask NMI must update this state and select CMOS registers through cmos_read.
 */
static uint8_t cmos_nmi_mask = 0x00;

static inline void outb(uint16_t port, uint8_t val) {
  __asm__ volatile("outb %0, %1" : : "a"(val), "dN"(port));
}

static inline uint8_t inb(uint16_t port) {
  uint8_t ret;
  __asm__ volatile("inb %1, %0" : "=a"(ret) : "dN"(port));
  return ret;
}

static uint8_t cmos_read(uint8_t reg) {
  /*
   * Select the CMOS register while preserving AuroraOS's software-tracked
   * NMI mask. Do not read port 0x70 to recover bit 7: its read semantics are
   * not portable across MC146818-compatible implementations.
   */
  outb(CMOS_ADDR, cmos_nmi_mask | (reg & 0x7F));
  return inb(CMOS_DATA);
}

static int rtc_update_in_progress(void) {
  return (cmos_read(RTC_REG_STATUS_A) & 0x80) != 0;
}

static uint8_t rtc_bcd_to_bin(uint8_t value) {
  return (uint8_t)((value & 0x0F) + ((value / 16) * 10));
}

static int rtc_wait_stable(void) {
  for (int i = 0; i < 100000; i++) {
    if (!rtc_update_in_progress())
      return 1;
  }
  return 0;
}

static void rtc_read_raw(rtc_datetime_t *dt, uint8_t *status_b,
                         uint8_t *raw_hour) {
  dt->second = cmos_read(RTC_REG_SECONDS);
  dt->minute = cmos_read(RTC_REG_MINUTES);
  *raw_hour = cmos_read(RTC_REG_HOURS);
  dt->hour = *raw_hour;
  dt->day = cmos_read(RTC_REG_DAY);
  dt->month = cmos_read(RTC_REG_MONTH);
  dt->year = cmos_read(RTC_REG_YEAR);
  dt->century = cmos_read(RTC_REG_CENTURY);
  *status_b = cmos_read(RTC_REG_STATUS_B);
}

static int rtc_same_snapshot(const rtc_datetime_t *a, const rtc_datetime_t *b) {
  return a->second == b->second && a->minute == b->minute &&
         a->hour == b->hour && a->day == b->day && a->month == b->month &&
         a->year == b->year && a->century == b->century;
}

int rtc_read_datetime(rtc_datetime_t *out) {
  if (!out)
    return 0;

  rtc_datetime_t a;
  rtc_datetime_t b;
  uint8_t status_b = 0;
  uint8_t raw_hour = 0;

  for (int attempt = 0; attempt < 8; attempt++) {
    if (!rtc_wait_stable())
      return 0;
    rtc_read_raw(&a, &status_b, &raw_hour);
    if (!rtc_wait_stable())
      return 0;
    rtc_read_raw(&b, &status_b, &raw_hour);

    if (rtc_same_snapshot(&a, &b)) {
      *out = b;
      uint8_t hour_raw = raw_hour;
      int pm = (hour_raw & 0x80) != 0;

      if (!(status_b & 0x04)) {
        out->second = rtc_bcd_to_bin(out->second);
        out->minute = rtc_bcd_to_bin(out->minute);
        out->hour = rtc_bcd_to_bin(hour_raw & 0x7F);
        out->day = rtc_bcd_to_bin(out->day);
        out->month = rtc_bcd_to_bin(out->month);
        out->year = rtc_bcd_to_bin((uint8_t)out->year);
        if (out->century)
          out->century = rtc_bcd_to_bin(out->century);
      } else {
        out->hour = hour_raw & 0x7F;
      }

      /*
       * In 12-hour mode, 12 AM is midnight (00), while PM hours get +12
       * except 12 PM, which remains 12.
       */
      if (!(status_b & 0x02)) {
        if (pm) {
          if (out->hour != 12)
            out->hour = (uint8_t)(out->hour + 12);
        } else if (out->hour == 12) {
          out->hour = 0;
        }
      }

      if (out->century) {
        out->year = (uint16_t)(out->century * 100 + out->year);
      } else {
        out->year = (uint16_t)(2000 + out->year);
      }
      return 1;
    }
  }

  return 0;
}

static void write_two_digits(char *out, uint8_t value) {
  out[0] = (char)('0' + (value / 10));
  out[1] = (char)('0' + (value % 10));
}

void rtc_format_time(const rtc_datetime_t *dt, char *out, int out_len) {
  if (!out || out_len <= 0)
    return;
  if (!dt || out_len < 6) {
    out[0] = '\0';
    return;
  }

  write_two_digits(&out[0], dt->hour);
  out[2] = ':';
  write_two_digits(&out[3], dt->minute);
  out[5] = '\0';
}

void rtc_format_date(const rtc_datetime_t *dt, char *out, int out_len) {
  if (!out || out_len <= 0)
    return;
  if (!dt || out_len < 11) {
    out[0] = '\0';
    return;
  }

  write_two_digits(&out[0], dt->day);
  out[2] = '/';
  write_two_digits(&out[3], dt->month);
  out[5] = '/';
  out[6] = (char)('0' + ((dt->year / 1000) % 10));
  out[7] = (char)('0' + ((dt->year / 100) % 10));
  out[8] = (char)('0' + ((dt->year / 10) % 10));
  out[9] = (char)('0' + (dt->year % 10));
  out[10] = '\0';
}

// ---------------------------------------------------------------------------
// [4.2] Epoch UNIX actual, leído del CMOS.
// ---------------------------------------------------------------------------
// La hora sale del reloj del kernel, que se puso en hora con el CMOS al
// arrancar. Leer el CMOS son ~20 accesos a puertos (y hasta 2 ms de espera si
// se esta actualizando), y esto se llama en cada write(), create, rename...
int64_t rtc_get_epoch(void) {
  if (ktime_real_offset_ns() != 0)
    return ktime_real_ns() / 1000000000LL;
  rtc_datetime_t dt;
  if (!rtc_read_datetime(&dt))
    return 0;
  if (dt.month < 1 || dt.month > 12 || dt.day < 1 || dt.day > 31)
    return 0;

  int year = dt.year;
  int64_t days = 0;
  for (int y = 1970; y < year; y++) {
    int leap = ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0);
    days += leap ? 366 : 365;
  }
  static const int md[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  int leap = ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0);
  for (int m = 0; m < dt.month - 1; m++)
    days += md[m] + ((m == 1 && leap) ? 1 : 0);
  days += dt.day - 1;

  return days * 86400 + (int64_t)dt.hour * 3600 + (int64_t)dt.minute * 60 +
         (int64_t)dt.second;
}

void rtc_init(void) {
  rtc_datetime_t now;
  if (!rtc_read_datetime(&now)) {
    LOG_ERR("[RTC] No se pudo leer fecha/hora del CMOS");
    return;
  }

  LOG_INFO("[RTC] CMOS RTC detectado: %02u:%02u %02u/%02u/%04u", now.hour,
           now.minute, now.day, now.month, now.year);
}

// ---------------------------------------------------------------------------
// [FIX C] Escritura al RTC.
// Necesario para RTC_SET_TIME (hwclock -w).
// ---------------------------------------------------------------------------
static uint8_t rtc_bin_to_bcd(uint8_t v) {
  return (uint8_t)(((v / 10) << 4) | (v % 10));
}

static void cmos_write(uint8_t reg, uint8_t val) {
  outb(CMOS_ADDR, cmos_nmi_mask | (reg & 0x7F));
  outb(CMOS_DATA, val);
}

int rtc_set_datetime(const rtc_datetime_t *dt) {
  if (!dt)
    return 0;
  if (!rtc_wait_stable())
    return 0;

  // [FIX AM/PM] Leer status_b ANTES de tocar SET para saber el modo actual.
  uint8_t s = cmos_read(RTC_REG_STATUS_B);
  int bcd = !(s & 0x04);        // bit 2: 0 = BCD, 1 = binario
  int hour24 = (s & 0x02) != 0; // bit 1: 1 = 24h, 0 = 12h  ← corregido

  // [FIX] Detener las actualizaciones mientras escribimos (bit 7 = SET).
  cmos_write(RTC_REG_STATUS_B, (uint8_t)(s | 0x80));

  uint8_t sec = bcd ? rtc_bin_to_bcd(dt->second) : dt->second;
  uint8_t min = bcd ? rtc_bin_to_bcd(dt->minute) : dt->minute;

  uint8_t hr = dt->hour;
  if (!hour24) {
    // Modo 12h: convertir 0-23 a 1-12 + bit PM (0x80).
    uint8_t h12 = hr % 12;
    if (h12 == 0)
      h12 = 12;
    hr = h12;
    if (dt->hour >= 12)
      hr |= 0x80;
  }
  if (bcd) {
    hr = (uint8_t)(rtc_bin_to_bcd(hr & 0x7F) | (hr & 0x80));
  }

  uint8_t day = bcd ? rtc_bin_to_bcd(dt->day) : dt->day;
  uint8_t mon = bcd ? rtc_bin_to_bcd(dt->month) : dt->month;
  uint8_t year =
      bcd ? rtc_bin_to_bcd(dt->year % 100) : (uint8_t)(dt->year % 100);
  uint8_t cent =
      bcd ? rtc_bin_to_bcd(dt->year / 100) : (uint8_t)(dt->year / 100);

  cmos_write(RTC_REG_SECONDS, sec);
  cmos_write(RTC_REG_MINUTES, min);
  cmos_write(RTC_REG_HOURS, hr);
  cmos_write(RTC_REG_DAY, day);
  cmos_write(RTC_REG_MONTH, mon);
  cmos_write(RTC_REG_YEAR, year);
  cmos_write(RTC_REG_CENTURY, cent);

  // Restaurar status_b (quita SET, vuelve a arrancar las actualizaciones).
  cmos_write(RTC_REG_STATUS_B, s);
  return 1;
}

// ---------------------------------------------------------------------------
// [FIX] set_epoch: escribe un epoch UNIX al RTC CMOS.
// Inverso de rtc_get_epoch.
// ---------------------------------------------------------------------------
int rtc_set_epoch(int64_t epoch) {
  if (epoch < 0)
    return 0;

  int64_t days = epoch / 86400;
  int64_t rem = epoch % 86400;

  int year = 1970;
  while (1) {
    int leap = ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0);
    int dy = leap ? 366 : 365;
    if (days < dy)
      break;
    days -= dy;
    year++;
  }

  static const int md[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  int leap = ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0);
  int month = 0;
  while (month < 12) {
    int dm = md[month] + ((month == 1 && leap) ? 1 : 0);
    if (days < dm)
      break;
    days -= dm;
    month++;
  }

  rtc_datetime_t dt = {
      .second = (uint8_t)(rem % 60),
      .minute = (uint8_t)((rem / 60) % 60),
      .hour = (uint8_t)(rem / 3600),
      .day = (uint8_t)(days + 1),
      .month = (uint8_t)(month + 1),
      .year = (uint16_t)year,
      .century = (uint8_t)(year / 100),
  };
  return rtc_set_datetime(&dt);
}