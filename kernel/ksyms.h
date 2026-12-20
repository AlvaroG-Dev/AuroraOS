// kernel/ksyms.h - simbolos de funciones del propio kernel (para panic/backtrace)
#ifndef KSYMS_H
#define KSYMS_H
#include <stddef.h>
#include <stdint.h>

// Escribe "funcion+0xoff" (kernel) o "modulo: funcion+0xoff" (.kur) en buf.
// Devuelve la longitud, o 0 si la direccion no pertenece a ningun simbolo.
// Sin locks ni asignaciones: se puede llamar desde panic().
int kernel_symbolize(uint64_t addr, char *buf, size_t len);

#endif
