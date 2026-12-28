// kernel/ktime.h
//
// Reloj del kernel en nanosegundos. ktime_ns() es CLOCK_MONOTONIC: sale del TSC
// (ajustado contra el PM timer de ACPI) y tick_count es ktime_ns() / 1 ms, asi
// que plazos en ticks y en ns hablan del mismo reloj. Sin un TSC fiable vuelve
// a contar ticks (resolucion de 1 ms).
#ifndef KERNEL_KTIME_H
#define KERNEL_KTIME_H

#include <stdint.h>

#define NSEC_PER_TICK 1000000ULL // KERNEL_HZ = 1000
#define KTIME_FOREVER UINT64_MAX

// Arranca el reloj por TSC (tras calibrarlo). Lo llama lapic_timer_init.
void ktime_init(uint64_t tsc_hz);
// 1 = ktime_ns() va por TSC; 0 = por ticks.
int ktime_hres(void);

uint64_t ktime_ns(void);
// CLOCK_REALTIME en ns desde 1970.
int64_t ktime_real_ns(void);
int64_t ktime_real_offset_ns(void);
void ktime_set_real_ns(int64_t real_ns);

// Frecuencia del TSC medida contra el PM timer de ACPI entre dos muestras.
// ktime_pm_sample devuelve 0 si no hay PM timer; ktime_pm_tsc_hz, 0 si la medida
// no vale (contador parado o intervalo de mas de una vuelta).
int ktime_pm_sample(uint64_t *tsc, uint64_t *pm);
uint64_t ktime_pm_tsc_hz(uint64_t tsc_a, uint64_t pm_a, uint64_t tsc_b,
                         uint64_t pm_b);

// Plazo absoluto = ahora + rel, sin desbordar (KTIME_FOREVER si no cabe).
uint64_t ktime_after(uint64_t rel_ns);
// timespec {sec, nsec} ya validado -> ns, con tope en KTIME_FOREVER - 1.
uint64_t ktime_from_ts(int64_t sec, int64_t nsec);

// Desde el tick de cada CPU: comprueba que los TSC de las CPUs van a la par y,
// en la CPU 0, afina la frecuencia contra el PM timer.
void ktime_tick(int cpu);

// Publica los parametros del reloj en la pagina vvar del vDSO.
struct vdso_vvar;
void ktime_fill_vvar(struct vdso_vvar *v);

#endif
