// kernel/hangdump.h - detector de congelacion por software (aur.hangdump=1)
#ifndef HANGDUMP_H
#define HANGDUMP_H
// Desde time_tick: si el compositor deja de presentar fotogramas (>6 s) vuelca
// estado de tareas, pilas, registrador de vuelo y muestras NMI a pantalla y log.
void hangdump_tick(void);
#endif
