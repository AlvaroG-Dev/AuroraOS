// kernel/nmi_wd.h - vigilante de bloqueos duros por NMI (aur.nmiwd=1)
#ifndef NMI_WD_H
#define NMI_WD_H
#include "idt.h"

// Se llama desde cada tick de timer: arma el contador de rendimiento de esa CPU
// la primera vez (si aur.nmiwd=1 y la CPU tiene PMU arquitectonico).
void nmi_wd_tick_init(void);
// Primer filtro del vector 2 (NMI). Devuelve 1 si lo atendio el vigilante.
int nmi_wd_handle(registers_t *regs);
// Ultimas muestras (rip) de cada CPU para el resumen del panic.
void nmi_wd_dump(void);
#endif
