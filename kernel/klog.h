// kernel/klog.h
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

// Niveles de log (menor número = más severo)
typedef enum {
  KLOG_PANIC = 0, // sistema inservible, se cuelga
  KLOG_ERR = 1,   // error recuperable pero grave
  KLOG_WARN = 2,  // algo va mal pero sigue
  KLOG_INFO = 3,  // eventos normales (por defecto)
  KLOG_DEBUG = 4, // trazas de desarrollo
  KLOG_TRACE = 5, // muy verboso
  KLOG_LEVEL_MAX = 6
} klog_level_t;

// Inicialización: llama ANTES que cualquier printk (típicamente en serial_init)
void klog_init(void);

// Cambiar nivel mínimo visible. Todo lo de nivel > min_level se descarta.
void klog_set_level(klog_level_t min_level);
klog_level_t klog_get_level(void);

// API principal
void klog_printf(klog_level_t level, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
void klog_vprintf(klog_level_t level, const char *fmt, va_list ap);
void klog_puts(klog_level_t level, const char *s);
void klog_putc(klog_level_t level, char c);

// Helpers de formato (reemplazan a serial_hex/serial_putn)
void klog_hex(klog_level_t level, uint64_t val, int min_digits);
void klog_dec(klog_level_t level, uint64_t val);

// Ajuste de frecuencia del TSC (para timestamping)
void klog_set_tsc_freq(uint64_t hz);
uint64_t klog_get_tsc_freq(void);
void klog_calibrate_tsc(uint32_t ticks_to_wait, uint32_t pit_hz);

// [libc] Escribe bytes crudos al klog sin prefijo ni timestamp.
// Lo usa /dev/kmsg en su write.
void klog_write_raw(const char *buf, size_t n);

// Macros cómodos (módulo embebido en el mensaje)
#define LOG_PANIC(...) klog_printf(KLOG_PANIC, __VA_ARGS__)
#define LOG_ERR(...) klog_printf(KLOG_ERR, __VA_ARGS__)
#define LOG_WARN(...) klog_printf(KLOG_WARN, __VA_ARGS__)
#define LOG_INFO(...) klog_printf(KLOG_INFO, __VA_ARGS__)
#define LOG_DEBUG(...) klog_printf(KLOG_DEBUG, __VA_ARGS__)
#define LOG_TRACE(...) klog_printf(KLOG_TRACE, __VA_ARGS__)

// Acceso al ring buffer (para /dev/kmsg futuro y dmesg)
size_t klog_read(char *out, size_t max_len); // lee todo lo disponible
size_t klog_available(void);                 // bytes pendientes
void klog_clear(void);                       // limpia el buffer

// [klogctl] Lectura NO destructiva (peek). Copia hasta max_len bytes
// del ring sin consumirlos. Devuelve los bytes copiados.
// Lo usa klogctl(SYSLOG_ACTION_READ_ALL) — dmesg no debe vaciar el ring.
size_t klog_peek(char *out, size_t max_len);

// [klogctl] Capacidad total del ring (KLOG_RING_SIZE). Para
// SYSLOG_ACTION_SIZE_BUFFER.
size_t klog_size(void);

typedef enum {
  KLOG_FB_BODY = 0,
  KLOG_FB_TS,
  KLOG_FB_LEVEL,
  KLOG_FB_OK,
} klog_fb_style_t;

extern void (*klog_fb_hook)(char c, klog_level_t level, klog_fb_style_t style);

void klog_boot_step(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void klog_boot_ok(void);
void klog_boot_warn(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void klog_boot_fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void klog_boot_info(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// ---------------------------------------------------------------------------
// [dmesg] Helpers para /dev/kmsg.
//   klog_line_count()  → número de líneas en el ring (no consume)
//   klog_snapshot()    → copia NO destructiva del ring, NUL-terminated
// ---------------------------------------------------------------------------
uint64_t klog_line_count(void);
// Lineas que ya salieron del ring: secuencia absoluta de la primera que queda.
uint64_t klog_lines_gone(void);
size_t klog_snapshot(char *out, size_t max_len);

// Pausa/reanuda la escritura del log en vivo (/data/aurora.log) alrededor de un umount
void klog_file_quiesce(const char *mnt);
void klog_file_resume(void);

void klog_throttle_enable(void); // limita lineas/s (ERR/PANIC exentos)
