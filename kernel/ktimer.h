// kernel/ktimer.h
//
// Temporizadores de un disparo con resolucion de nanosegundos (los hrtimer de
// Linux, en pequeno). Cada CPU tiene su monticulo; el temporizador se arma en
// la CPU que llama y la funcion corre en la IRQ del LAPIC de esa CPU, sin
// ningun cerrojo de ktimer cogido.
//
// El dueno del ktimer_t serializa start/cancel: no se pueden llamar a la vez
// desde dos sitios sobre el mismo temporizador.
#ifndef KERNEL_KTIMER_H
#define KERNEL_KTIMER_H

#include <stdint.h>

typedef struct ktimer {
  struct ktimer *child, *next, *prev; // monticulo de emparejamiento
  uint64_t expires;                   // ktime_ns() absoluto
  void (*fn)(struct ktimer *);
  int cpu;
  volatile int queued;
} ktimer_t;

void ktimer_init(ktimer_t *t, void (*fn)(ktimer_t *));

// Arma (o rearma) `t` para `expires_ns`. Un plazo ya pasado dispara enseguida.
void ktimer_start(ktimer_t *t, uint64_t expires_ns);

// Desarma y, si la funcion esta corriendo en otra CPU, espera a que acabe.
// Devuelve 1 si estaba armado. No llamar con cerrojos que use la funcion.
int ktimer_cancel_sync(ktimer_t *t);

// --- Uso interno del tick (time.c) ---
// Ejecuta los vencidos de esta CPU; devuelve cuantos. IRQ desactivadas.
int ktimers_run(uint64_t now);
// Plazo del primero de esta CPU (UINT64_MAX si no hay).
uint64_t ktimers_next(void);
// Lo define time.c: adelanta la IRQ del timer de esta CPU a `expires_ns` si
// iba a llegar mas tarde. IRQ desactivadas.
void time_program_event(uint64_t expires_ns);

#endif
