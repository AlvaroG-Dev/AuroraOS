// kernel/sysctl.h
#ifndef SYSCTL_H
#define SYSCTL_H

#include <stddef.h>
#include <stdint.h>

// ---------------------------------------------------------------------------
// sysctl: /proc/sys/*.
//
// Estructura plana de entradas (path + handler). Cada entrada puede ser:
//   - read-only: solo read()
//   - read-write: read() + write()
//
// El path es relativo a /proc/sys/ (p. ej. "kernel/hostname").
//
// El buffer de read() se copia tal cual (el handler ya formatea con '\n').
// El buffer de write() viene SIN '\n' final y sin padding.
// ---------------------------------------------------------------------------

typedef struct sysctl_entry {
  const char *path; // "kernel/hostname", "vm/swap_low_pct"
  uint32_t mode;    // 0444 o 0644
  int (*read)(char *buf, size_t cap, size_t *out_len);
  int (*write)(const char *buf, size_t len);
} sysctl_entry_t;

// Endurecimiento (Plan_Seguridad S4/S5). Valores por omisión seguros; se
// cambian con /proc/sys o con sec.* en la linea de comandos.
extern int g_kptr_restrict;   // 0 visible, 1 oculto sin CAP_SYSLOG, 2 siempre oculto
extern int g_aslr_mode;       // kernel.randomize_va_space: 0 sin ASLR, 2 completo
extern int g_dmesg_restrict;  // 1: leer/borrar el log exige CAP_SYSLOG
extern uint64_t g_mmap_min_addr; // direccion minima que un proceso puede mapear
// ¿Puede el proceso actual ver direcciones del kernel (%p, /proc/modules)?
int kptr_visible(void);

void sysctl_init(void);
const sysctl_entry_t *sysctl_lookup(const char *path_after_sys);
int sysctl_count(void);
const sysctl_entry_t *sysctl_get(int index);

#endif