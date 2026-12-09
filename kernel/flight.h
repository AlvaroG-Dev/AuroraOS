// kernel/flight.h - registrador de vuelo: anillo en RAM con los ultimos eventos
// (ioctls DRM, mmap/munmap de procesos con GPU, fork/exec/exit, mapeos de
// paginas de dispositivo). Sin locks ni asignaciones; el panic lo vuelca.
#ifndef FLIGHT_H
#define FLIGHT_H
#include <stdint.h>

void flight_rec(const char *tag, uint64_t a, uint64_t b, uint64_t c);
// Vuelca los ultimos n eventos con LOG_PANIC (n <= 0: todos los que haya).
void flight_dump(int n);
// Marca un pid como "usuario de GPU": sus mmap/munmap/mprotect tambien se anotan.
void flight_mark_gpu_pid(int pid);
int flight_is_gpu_pid(int pid);

#endif
