// kernel/ipi.h
#ifndef KERNEL_IPI_H
#define KERNEL_IPI_H

#include <stdint.h>

// Vectores de IPI. Deben estar libres en idt.c (no colisionar con
// excepciones 0-31, IRQs 32-47, LAPIC timer 48, espurio 0xFF).
#define IPI_VECTOR_RESCHED 0xFB
#define IPI_VECTOR_TLB 0xFC
#define IPI_VECTOR_CALL 0xFD
#define IPI_VECTOR_HALT 0xFE

// Inicializa el subsistema. Llamar tras apic_init().
void ipi_init(void);

// Envía una IPI a un CPU concreto (por APIC ID).
void ipi_send(uint32_t apic_id, uint8_t vector);

// Envía una IPI a todos los CPUs menos al actual.
void ipi_send_allbutself(uint8_t vector);

// Para los demas CPUs (IPI_VECTOR_HALT: cli; hlt para siempre). Para el
// apagado/reinicio; no hace nada si no hay APs en marcha.
void ipi_halt_others(void);

// Envía una IPI a todos los CPUs.
void ipi_send_all(uint8_t vector);

// Handlers invocados desde los stubs de isr_stubs.asm.
void ipi_handler_resched(void);
void ipi_handler_tlb(void);

// [H3] TLB shootdown cross-CPU.
//
// Invalida el TLB en todos los CPUs online (local + IPI a los demás,
// esperando sus acks):
//   - addr != 0: invalida la página concreta (invlpg) en cada CPU.
//   - addr == 0: flush completo del TLB (reload CR3) en cada CPU.
//
// Devuelve cuando todos los CPUs han hecho el ack. Sin APs activos
// degenera en una invalidación local.
//
// IMPORTANTE: debe llamarse con IRQs HABILITADOS. La espera del ack
// requiere atender las IPIs de otros CPUs que puedan estar haciendo
// su propio shootdown; con IRQs off hay riesgo de deadlock entre dos
// shootdowns concurrentes.
void ipi_tlb_shootdown(uint64_t addr);

// [SMP-FIX] Full TLB shootdown cross-CPU. Equivalente a
// ipi_tlb_shootdown(0): recarga CR3 en todos los CPUs online para
// invalidar todo el TLB no-global.
//
// IMPORTANTE: mismas restricciones que ipi_tlb_shootdown. Requiere
// IRQs HABILITADOS. Si se llama con IRQs off y otro CPU está a punto
// de mandarnos una IPI de shootdown, ambos se quedan esperando ack
// mutuamente → deadlock.
void ipi_tlb_shootdown_all(void);

// Mapeos de USUARIO de un espacio (pml4_phys): invalida [start, end) solo en las
// CPUs que lo tienen cargado. Con pocas paginas usa invlpg; si no, recarga CR3.
// `tables`: ademas se van a liberar tablas de paginas (avisa tambien a las CPUs
// ociosas que lo conservan). Llamar tras escribir los PTE, sin spinlocks.
void tlb_flush_mm(uint64_t pml4_phys, uint64_t start, uint64_t end, int tables);
// Solo en esta CPU: basta cuando los permisos se amplian.
void tlb_flush_mm_local(uint64_t pml4_phys, uint64_t start, uint64_t end);
// Ninguna CPU ociosa conserva ya este espacio (antes de liberar sus tablas).
void tlb_release_mm(uint64_t pml4_phys);
// Carga el espacio de `next_cr3` en esta CPU, con las IRQ cortadas. `idle`: la
// tarea que entra es la ociosa; se queda con el que hubiera.
void tlb_switch(uint64_t next_cr3, int idle);

#endif