// kernel/random.h — generador de números aleatorios del kernel (CSPRNG).
//
// ChaCha20 con borrado rápido de clave (fast key erasure) sembrado con
// RDSEED/RDRAND cuando la CPU los tiene (CPUID) y, en cualquier caso, con
// jitter de TSC. Se realimenta con eventos (teclado/ratón, red).
// Sustituye al xorshift sobre rdtsc que usaban getrandom, AT_RANDOM y el ISN.
#ifndef KERNEL_RANDOM_H
#define KERNEL_RANDOM_H

#include <stddef.h>
#include <stdint.h>

// Siembra el generador. Idempotente; se llama también de forma perezosa.
void random_init(void);
// Rellena buf con n bytes aleatorios criptográficamente fuertes. Nunca bloquea.
void random_bytes(void *buf, size_t n);
uint64_t random_u64(void);
uint32_t random_u32(void);
// Mezcla entropía externa (tiempos de eventos, etc.). Segura desde IRQ.
void random_add_entropy(uint64_t v);
// 1 si hay fuente hardware (RDSEED/RDRAND) además del jitter.
int random_hw_seeded(void);

#endif
