// kernel/idt.c
// IDT, ISR handlers y PIC

#include "nmi_wd.h"
#include "idt.h"
#include "gdt.h"
#include "rseq.h"
#include "ipi.h"
#include "irq_threaded.h"
#include "klog.h"
#include "uaccess.h"
#include "paging.h"
#include "panic.h"
#include "process.h"
#include "sched.h"
#include "serial.h"
#include "signal.h"
#include "spinlock.h"
#include "string.h"
#include <stdint.h>

struct idt_entry {
  uint16_t offset_low;
  uint16_t selector;
  uint8_t ist;
  uint8_t type_attr;
  uint16_t offset_mid;
  uint32_t offset_high;
  uint32_t zero;
} __attribute__((packed));

struct idt_ptr {
  uint16_t limit;
  uint64_t base;
} __attribute__((packed));

static struct idt_entry idt[IDT_ENTRIES];
static struct idt_ptr idt_ptr;
static void (*irq_ack_handlers[16])(void) = {NULL};
static void (*irq_process_handlers[16])(void) = {NULL};
static void (*irq_handlers[16])(void) = {NULL}; // legacy

// Forward-decl: dispatch unificado. Vive en irq_threaded.c para poder
// compartirse entre el path IOAPIC y el path MSI.
extern irqreturn_t irq_threaded_dispatch(int irq);

// ---------------------------------------------------------------------------
// Stubs de ISR/IRQ (definidos en isr_stubs.asm).
// ---------------------------------------------------------------------------
extern void isr0(void);
extern void isr1(void);
extern void isr2(void);
extern void isr3(void);
extern void isr4(void);
extern void isr5(void);
extern void isr6(void);
extern void isr7(void);
extern void isr8(void);
extern void isr9(void);
extern void isr10(void);
extern void isr11(void);
extern void isr12(void);
extern void isr13(void);
extern void isr14(void);
extern void isr15(void);
extern void isr16(void);
extern void isr17(void);
extern void isr18(void);
extern void isr19(void);
extern void isr20(void);
extern void isr21(void);
extern void isr22(void);
extern void isr23(void);
extern void isr24(void);
extern void isr25(void);
extern void isr26(void);
extern void isr27(void);
extern void isr28(void);
extern void isr29(void);
extern void isr30(void);
extern void isr31(void);

extern void irq0(void);
extern void irq1(void);
extern void irq2(void);
extern void irq3(void);
extern void irq4(void);
extern void irq5(void);
extern void irq6(void);
extern void irq7(void);
extern void irq8(void);
extern void irq9(void);
extern void irq10(void);
extern void irq11(void);
extern void irq12(void);
extern void irq13(void);
extern void irq14(void);
extern void irq15(void);

// LAPIC timer (vector 48).
extern void irq48(void);

// Vector espurio del LAPIC (0xFF).
extern void isr_spurious(void);

// Implementado en pf.c
extern int handle_page_fault(registers_t *regs);

extern void ipi_stub_resched(void);
extern void ipi_stub_tlb(void);
extern void ipi_stub_halt(void);

extern void ioapic_mask_irq(uint8_t irq, int masked);

extern void msi_stub_0x60(void);
extern void msi_stub_0x61(void);
extern void msi_stub_0x62(void);
extern void msi_stub_0x63(void);
extern void msi_stub_0x64(void);
extern void msi_stub_0x65(void);
extern void msi_stub_0x66(void);
extern void msi_stub_0x67(void);
extern void msi_stub_0x68(void);
extern void msi_stub_0x69(void);
extern void msi_stub_0x6A(void);
extern void msi_stub_0x6B(void);
extern void msi_stub_0x6C(void);
extern void msi_stub_0x6D(void);
extern void msi_stub_0x6E(void);
extern void msi_stub_0x6F(void);
extern void msi_stub_0x70(void);
extern void msi_stub_0x71(void);
extern void msi_stub_0x72(void);
extern void msi_stub_0x73(void);
extern void msi_stub_0x74(void);
extern void msi_stub_0x75(void);
extern void msi_stub_0x76(void);
extern void msi_stub_0x77(void);
extern void msi_stub_0x78(void);
extern void msi_stub_0x79(void);
extern void msi_stub_0x7A(void);
extern void msi_stub_0x7B(void);
extern void msi_stub_0x7C(void);
extern void msi_stub_0x7D(void);
extern void msi_stub_0x7E(void);
extern void msi_stub_0x7F(void);

static const uint64_t msi_stub_table[MSI_VECTOR_COUNT] = {
    (uint64_t)msi_stub_0x60, (uint64_t)msi_stub_0x61, (uint64_t)msi_stub_0x62,
    (uint64_t)msi_stub_0x63, (uint64_t)msi_stub_0x64, (uint64_t)msi_stub_0x65,
    (uint64_t)msi_stub_0x66, (uint64_t)msi_stub_0x67, (uint64_t)msi_stub_0x68,
    (uint64_t)msi_stub_0x69, (uint64_t)msi_stub_0x6A, (uint64_t)msi_stub_0x6B,
    (uint64_t)msi_stub_0x6C, (uint64_t)msi_stub_0x6D, (uint64_t)msi_stub_0x6E,
    (uint64_t)msi_stub_0x6F,
    (uint64_t)msi_stub_0x70,
    (uint64_t)msi_stub_0x71,
    (uint64_t)msi_stub_0x72,
    (uint64_t)msi_stub_0x73,
    (uint64_t)msi_stub_0x74,
    (uint64_t)msi_stub_0x75,
    (uint64_t)msi_stub_0x76,
    (uint64_t)msi_stub_0x77,
    (uint64_t)msi_stub_0x78,
    (uint64_t)msi_stub_0x79,
    (uint64_t)msi_stub_0x7A,
    (uint64_t)msi_stub_0x7B,
    (uint64_t)msi_stub_0x7C,
    (uint64_t)msi_stub_0x7D,
    (uint64_t)msi_stub_0x7E,
    (uint64_t)msi_stub_0x7F,
};
// ---------------------------------------------------------------------------
// Tabla de stubs en el mismo orden en que se colocan en la IDT:
//   0..31  → isr0..isr31   (excepciones CPU)
//   32..47 → irq0..irq15   (IRQs del IOAPIC)
// ---------------------------------------------------------------------------
static const uint64_t isr_stub_table[48] = {
    (uint64_t)isr0,  (uint64_t)isr1,  (uint64_t)isr2,  (uint64_t)isr3,
    (uint64_t)isr4,  (uint64_t)isr5,  (uint64_t)isr6,  (uint64_t)isr7,
    (uint64_t)isr8,  (uint64_t)isr9,  (uint64_t)isr10, (uint64_t)isr11,
    (uint64_t)isr12, (uint64_t)isr13, (uint64_t)isr14, (uint64_t)isr15,
    (uint64_t)isr16, (uint64_t)isr17, (uint64_t)isr18, (uint64_t)isr19,
    (uint64_t)isr20, (uint64_t)isr21, (uint64_t)isr22, (uint64_t)isr23,
    (uint64_t)isr24, (uint64_t)isr25, (uint64_t)isr26, (uint64_t)isr27,
    (uint64_t)isr28, (uint64_t)isr29, (uint64_t)isr30, (uint64_t)isr31,
    (uint64_t)irq0,  (uint64_t)irq1,  (uint64_t)irq2,  (uint64_t)irq3,
    (uint64_t)irq4,  (uint64_t)irq5,  (uint64_t)irq6,  (uint64_t)irq7,
    (uint64_t)irq8,  (uint64_t)irq9,  (uint64_t)irq10, (uint64_t)irq11,
    (uint64_t)irq12, (uint64_t)irq13, (uint64_t)irq14, (uint64_t)irq15,
};

static const char *exception_names[] = {"Division by zero",
                                        "Debug",
                                        "Non-maskable interrupt",
                                        "Breakpoint",
                                        "Into detected overflow",
                                        "Out of bounds",
                                        "Invalid opcode",
                                        "No coprocessor",
                                        "Double fault",
                                        "Coprocessor segment overrun",
                                        "Bad TSS",
                                        "Segment not present",
                                        "Stack fault",
                                        "General protection fault",
                                        "Page fault",
                                        "Unknown interrupt",
                                        "Coprocessor fault",
                                        "Alignment check",
                                        "Machine check",
                                        "Reserved",
                                        "Reserved",
                                        "Reserved",
                                        "Reserved",
                                        "Reserved",
                                        "Reserved",
                                        "Reserved",
                                        "Reserved",
                                        "Reserved",
                                        "Reserved",
                                        "Reserved",
                                        "Reserved",
                                        "Reserved"};

void idt_set_gate(uint8_t num, uint64_t base, uint16_t sel, uint8_t flags) {
  idt[num].offset_low = base & 0xFFFF;
  idt[num].offset_mid = (base >> 16) & 0xFFFF;
  idt[num].offset_high = (base >> 32);
  idt[num].selector = sel;
  idt[num].ist = num == 8 ? 1 : num == 2 ? 2 : 0; // #DF y NMI, pila propia
  idt[num].type_attr = flags;
  idt[num].zero = 0;
}

void idt_load(void) {
  idt_ptr.limit = sizeof(idt) - 1;
  idt_ptr.base = (uint64_t)&idt;
  __asm__ volatile("lidt (%0)" : : "r"(&idt_ptr));
}

void pic_init(void) {
  __asm__ volatile("outb %0, $0x20" : : "a"((uint8_t)0x11));
  __asm__ volatile("outb %0, $0xA0" : : "a"((uint8_t)0x11));
  __asm__ volatile("outb %0, $0x21" : : "a"((uint8_t)0x20));
  __asm__ volatile("outb %0, $0xA1" : : "a"((uint8_t)0x28));
  __asm__ volatile("outb %0, $0x21" : : "a"((uint8_t)0x04));
  __asm__ volatile("outb %0, $0xA1" : : "a"((uint8_t)0x02));
  __asm__ volatile("outb %0, $0x21" : : "a"((uint8_t)0x01));
  __asm__ volatile("outb %0, $0xA1" : : "a"((uint8_t)0x01));
  __asm__ volatile("outb %0, $0x21" : : "a"((uint8_t)0xFF));
  __asm__ volatile("outb %0, $0xA1" : : "a"((uint8_t)0xFF));
}

void pic_eoi(uint8_t irq) {
  if (irq >= 8)
    __asm__ volatile("outb %0, $0xA0" : : "a"((uint8_t)0x20));
  __asm__ volatile("outb %0, $0x20" : : "a"((uint8_t)0x20));
}

void irq_install_handler(uint8_t irq, void (*handler)(void)) {
  irq_handlers[irq] = handler;

  // Con IOAPIC, desenmascaramos la IRQ en el IOAPIC.
  // El PIC ya está enmascarado (apic_init lo hizo).
  ioapic_mask_irq(irq, 0);
}

void irq_uninstall_handler(uint8_t irq) {
  irq_handlers[irq] = 0;
  ioapic_mask_irq(irq, 1);
}

void idt_init(void) {
  memset(&idt, 0, sizeof(idt));

  for (uint8_t i = 0; i < 48; i++) {
    idt_set_gate(i, isr_stub_table[i], 0x08, 0x8E);
  }
  // int3 / into desde userland (DPL 3), como Linux: SIGTRAP en vez de #GP.
  idt_set_gate(3, isr_stub_table[3], 0x08, 0xEE);
  idt_set_gate(4, isr_stub_table[4], 0x08, 0xEE);

  // Vector 48: LAPIC timer.
  idt_set_gate(48, (uint64_t)irq48, 0x08, 0x8E);
  {
    extern void isr128(void);
    // DPL 3: int 0x80 desde userland (ABI i386 de Linux).
    idt_set_gate(0x80, (uint64_t)isr128, 0x08, 0xEE);
  }

  // [SMP 4.4] IPIs. Vectores 0xFB (resched) y 0xFC (TLB).
  idt_set_gate(IPI_VECTOR_RESCHED, (uint64_t)ipi_stub_resched, 0x08, 0x8E);
  idt_set_gate(IPI_VECTOR_TLB, (uint64_t)ipi_stub_tlb, 0x08, 0x8E);
  idt_set_gate(IPI_VECTOR_HALT, (uint64_t)ipi_stub_halt, 0x08, 0x8E);

  // Vector 0xFF: espurio del LAPIC.
  idt_set_gate(0xFF, (uint64_t)isr_spurious, 0x08, 0x8E);

  // Vectores MSI (0x60-0x7F). Cada uno tiene su propia IDT entry y su
  // propio stub, porque el vector identifica quién disparó.
  for (int i = 0; i < MSI_VECTOR_COUNT; i++) {
    idt_set_gate(MSI_VECTOR_BASE + i, msi_stub_table[i], 0x08, 0x8E);
  }

  pic_init();
  idt_load();
  LOG_INFO("[IDT] IDT y PIC inicializados (256 entradas)");
}

// ---------------------------------------------------------------------------
// ISR handler principal
// ---------------------------------------------------------------------------
// Diagnostico (Electron/V8 abortan con int3/ud2 o SIGSEGV sin dejar mensaje):
// registros y direcciones de retorno halladas en lo alto de la pila (las que
// caen en el binario PIE 0x5555_5555_4000..0x5555_8000_0000).
void sysring_dump_current(void); // syscall.c

void user_diag_stack(registers_t *regs) {
  uint64_t st[256];
  size_t n = sizeof(st);
  while (n >= 64 && copy_from_user(st, (const void *)regs->rsp, n) != 0)
    n /= 2;
  LOG_INFO("[ISR-DIAG] rip=%lx rdi=%lx rsi=%lx rdx=%lx rax=%lx rbx=%lx rbp=%lx",
           (unsigned long)regs->rip, (unsigned long)regs->rdi,
           (unsigned long)regs->rsi, (unsigned long)regs->rdx,
           (unsigned long)regs->rax, (unsigned long)regs->rbx,
           (unsigned long)regs->rbp);
  LOG_INFO("[ISR-DIAG] rcx=%lx r8=%lx r9=%lx r10=%lx r11=%lx r12=%lx r13=%lx r14=%lx r15=%lx",
           (unsigned long)regs->rcx, (unsigned long)regs->r8,
           (unsigned long)regs->r9, (unsigned long)regs->r10,
           (unsigned long)regs->r11, (unsigned long)regs->r12,
           (unsigned long)regs->r13, (unsigned long)regs->r14,
           (unsigned long)regs->r15);
  {
    // Bytes de codigo realmente en memoria alrededor de rip (16 antes, 16
    // desde rip): permite comparar con el fichero y detectar paginas de
    // texto corruptas o saltos a mitad de instruccion.
    uint8_t cb[32];
    if (copy_from_user(cb, (const void *)(regs->rip - 16), 32) == 0)
      LOG_INFO("[ISR-DIAG] code[rip-16]=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x"
               " rip: %02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x",
               cb[0], cb[1], cb[2], cb[3], cb[4], cb[5], cb[6], cb[7], cb[8],
               cb[9], cb[10], cb[11], cb[12], cb[13], cb[14], cb[15], cb[16],
               cb[17], cb[18], cb[19], cb[20], cb[21], cb[22], cb[23], cb[24],
               cb[25], cb[26], cb[27], cb[28], cb[29], cb[30], cb[31]);
    else
      LOG_INFO("[ISR-DIAG] code en rip no legible");
  }
  {
    // Hash FNV-1a de las paginas de codigo alrededor de rip (mismo calculo
    // offline sobre el fichero: detecta paginas de texto desplazadas/corruptas).
    static uint8_t pgbuf[4096];
    uint64_t base = regs->rip & ~0xFFFULL;
    for (int k = 0; k <= 0; k++) {
      uint64_t va = base + (int64_t)k * 4096;
      if (va < 0x0000555555554000ULL || va >= 0x0000555580000000ULL)
        continue;
      if (copy_from_user(pgbuf, (const void *)va, 4096) != 0)
        continue;
      uint64_t h = 0xcbf29ce484222325ULL;
      for (int b = 0; b < 4096; b++)
        h = (h ^ pgbuf[b]) * 0x100000001b3ULL;
      LOG_INFO("[ISR-DIAG] pg+%d va=%lx fnv=%016lx", k, (unsigned long)va,
               (unsigned long)h);
    }
  }
  for (size_t i = 0; i + 3 < n / 8 && i < 40; i += 4)
    LOG_INFO("[ISR-DIAG] raw[%lu] %lx %lx %lx %lx", (unsigned long)i,
             (unsigned long)st[i], (unsigned long)st[i + 1],
             (unsigned long)st[i + 2], (unsigned long)st[i + 3]);
  int shown = 0;
  for (size_t i = 0; n >= 64 && i < n / 8 && shown < 24; i++) {
    if (st[i] >= 0x0000555555554000ULL && st[i] < 0x0000555580000000ULL) {
      LOG_INFO("[ISR-DIAG] pila[%lu]=%lx (code+%lx)", (unsigned long)i,
               (unsigned long)st[i],
               (unsigned long)(st[i] - 0x0000555555554000ULL));
      shown++;
    }
  }
}

void isr_handler(registers_t *regs) {
  if (regs->int_num == 2 && nmi_wd_handle(regs))
    return;
  // [DEBUG] Escribir al puerto 0xE9 sin locks ni buffers.
  {
    uint8_t _c = 'I';
    __asm__ volatile("outb %0, $0xE9" : : "a"(_c));
  }

  // [FIX SMP] Usar `regs` directamente. La versión anterior copiaba
  // a un `static registers_t saved_regs` compartido entre CPUs.
  // Con dos #PF simultáneos en CPUs distintas, el segundo pisaba el
  // frame del primero y el panic posterior leía basura. Ya se arregló
  // para el path del panic hace tiempo; ahora también para el
  // dispatch normal (que es el camino caliente del demand paging).
  if (regs->int_num != 14) {
    LOG_DEBUG("[ISR] int_num=%lu error=0x%lx rip=%p rsp=%p cs=0x%lx ss=0x%lx",
              (unsigned long)regs->int_num, (unsigned long)regs->error_code,
              (void *)regs->rip, (void *)regs->rsp, (unsigned long)regs->cs,
              (unsigned long)regs->ss);
  }

  if (regs->int_num == 14) {
    if (handle_page_fault(regs)) {
      return;
    }
  }

  if (regs->int_num == 0x80 && (regs->cs & 3) == 3) {
    // ABI i386: eax = número, ebx/ecx/edx/esi/edi/ebp = argumentos.
    // Solo lo que usa Wine desde 64 bits (TLS de 32 bits); punteros de
    // 32 bits como en Linux.
    uint32_t nr = (uint32_t)regs->rax;
    void *arg = (void *)(uint64_t)(uint32_t)regs->rbx;
    int64_t r;
    if (nr == 243)
      r = gdt_set_thread_area(sched_current(), arg);
    else if (nr == 244)
      r = gdt_get_thread_area(sched_current(), arg);
    else {
      LOG_WARN("[SYSCALL-GAP] int 0x80 nr=%u (i386) no implementada", nr);
      r = -38; // ENOSYS
    }
    regs->rax = (uint64_t)r;
    return;
  }

  if ((regs->cs & 3) == 3) {
    // Como Linux: la excepción llega al proceso como señal (Wine las
    // convierte en excepciones de Windows: SEH).
    int sig = 0, code = 0x80; // SI_KERNEL
    switch (regs->int_num) {
    case 0: sig = SIGFPE; code = 1; break;   // FPE_INTDIV
    case 1: sig = SIGTRAP; code = 2; break;  // TRAP_TRACE
    case 3: sig = SIGTRAP; break;            // int3
    case 4: case 5: case 10: case 11: case 12: case 13:
      sig = SIGSEGV; break;
    case 6: sig = SIGILL; code = 2; break;   // ILL_ILLOPN
    case 16: case 19: sig = SIGFPE; code = 0; break;
    case 17: sig = SIGBUS; code = 1; break;  // BUS_ADRALN
    default: break;
    }
    if (sig) {
      LOG_INFO("[ISR] excepción #%lu (%s) en userspace: rip=%p err=0x%lx -> señal %d",
               (unsigned long)regs->int_num,
               (regs->int_num < 32) ? exception_names[regs->int_num] : "?",
               (void *)regs->rip, (unsigned long)regs->error_code, sig);
      if (regs->int_num == 3 || regs->int_num == 6)
        user_diag_stack(regs);
      if (regs->int_num == 3) // int3 = CHECK/abort de Chromium: ultimas syscalls del proceso
        sysring_dump_current();
      signal_force_fault(sig, code, (regs->int_num == 3) ? 0 : regs->rip, regs);
      return;
    }
    LOG_ERR("[ISR] excepción #%lu (%s) en userspace: rip=%p rsp=%p err=0x%lx",
            (unsigned long)regs->int_num,
            (regs->int_num < 32) ? exception_names[regs->int_num] : "?",
            (void *)regs->rip, (void *)regs->rsp,
            (unsigned long)regs->error_code);
    process_exit_group_current(-1);
    return;
  }

  LOG_ERR("[ISR] ahora: int_num=%lu rip=%p rsp=%p ss=0x%lx",
          (unsigned long)regs->int_num, (void *)regs->rip, (void *)regs->rsp,
          (unsigned long)regs->ss);

  panic(regs, "unhandled exception #%lu (%s)", (unsigned long)regs->int_num,
        (regs->int_num < 32) ? exception_names[regs->int_num] : "?");
}

void irq_install_handler_ex(uint8_t irq, void (*ack)(void),
                            void (*process)(void)) {
  if (irq >= 16)
    return;
  irq_ack_handlers[irq] = ack;
  irq_process_handlers[irq] = process;
  // No tocar irq_handlers[irq] (legacy), o ponerlo a NULL.
  irq_handlers[irq] = NULL;
  ioapic_mask_irq(irq, 0); // desenmascarar
}

// ---------------------------------------------------------------------------
// [SIG] Entrega de señales pendientes al proceso actual si la IRQ va a
// volver a ring 3.
//
// Motivo: signal_check_pending() solo se llamaba desde syscall_handler_c,
// así que un proceso CPU-bound que nunca hace syscalls (p. ej.
// `for(;;) x++;`) nunca veía SIGINT/SIGSTOP/SIGCONT. Linux lo resuelve
// con TIF_SIGPENDING: se comprueba en CUALQUIER retorno a userland, no
// solo en syscalls. Aquí replicamos eso para el camino de IRQ.
//
// El LAPIC timer nos trae a este punto 1000 veces por segundo, así que
// un busy-loop reacciona a señales con latencia sub-milisegundo.
//
// syscall_current_regs() vive en task_t, así que lo guardamos y lo
// restauramos alrededor de la llamada. Si deliver() cambia de tarea
// (p. ej. SIGSTOP → process_stop_current), el frame de IRQ que hay en
// esta pila se conserva hasta que SIGCONT reactive la tarea; al volver,
// regs sigue apuntando al frame de userland correcto.
// ---------------------------------------------------------------------------
static void irq_try_deliver_signals(registers_t *regs) {
  // Solo si volvemos a userland. IRQs tomadas en ring 0 no entregan
  // señales de userland (no las hay pendientes para el kernel).
  if (!regs || (regs->cs & 3) != 3)
    return;

  task_t *cur = sched_current();
  if (!cur || !cur->proc)
    return;

  rseq_exit_to_user(cur, regs); // rseq: cpu_id y abort de la seccion critica

  // Fast path: sin señales pendientes, ni tocamos syscall_regs.
  if (signal_pending_of(cur) == 0 && !cur->sig_suspend_active)
    return;

  registers_t *saved = cur->syscall_regs;
  cur->syscall_regs = regs;
  signal_check_pending();
  cur->syscall_regs = saved;
}

void irq_handler(registers_t *regs) {
  // LAPIC timer (vector 48): igual que antes.
  if (regs->int_num == 48) {
    extern void lapic_timer_handler(void);
    extern void lapic_eoi(void);
    lapic_eoi();
    {
      extern void sched_prof_rip(const registers_t *);
      sched_prof_rip(regs);
      extern void sched_spin_check(registers_t *);
      sched_spin_check(regs);
    }
    lapic_timer_handler();
    irq_try_deliver_signals(regs);
    return;
  }

  uint8_t irq = (uint8_t)(regs->int_num - 32);

  if (irq < 16) {
    // [IRQ-THREADED] Primero la tabla nueva. Si devuelve IRQ_NONE es
    // que nadie ha registrado este irq en la capa threaded; caemos al
    // path legacy (que sigue soportando irq_install_handler y
    // irq_install_handler_ex).
    irqreturn_t tr = irq_threaded_dispatch(irq);

    if (tr == IRQ_NONE) {
      // Path legacy sin cambios.
      if (irq_ack_handlers[irq]) {
        irq_ack_handlers[irq]();
      } else if (irq_handlers[irq]) {
        irq_handlers[irq]();
      }
      extern void lapic_eoi(void);
      lapic_eoi();
      if (irq_process_handlers[irq]) {
        irq_process_handlers[irq]();
      }
    } else {
      // Path threaded: ack ya atendió la fuente; el thread_fn correrá
      // en su kthread. Mandamos EOI aquí para que IOAPIC no retenga
      // la línea mientras el thread_fn procesa.
      extern void lapic_eoi(void);
      lapic_eoi();
      // El wake del kthread ya lo hizo irq_threaded_dispatch.
    }
  } else {
    // Fuera de 32..47, no es una IRQ IOAPIC.
    extern void lapic_eoi(void);
    lapic_eoi();
  }

  irq_try_deliver_signals(regs);
}

// ===========================================================================
// MSI handlers.
// ===========================================================================
static void (*msi_handlers[MSI_VECTOR_COUNT])(void) = {NULL};

void msi_install_handler(uint8_t vector, void (*handler)(void)) {
  if (vector < MSI_VECTOR_BASE || vector > MSI_VECTOR_END)
    return;
  msi_handlers[vector - MSI_VECTOR_BASE] = handler;
}

// Asignador de vectores MSI/MSI-X para drivers de kernel. Fuera quedan los que
// ya están fijos en los drivers (0x60 AHCI, 0x61 e1000e, 0x62 xHCI) y el pool
// de drivers de usuario (0x68..0x6F, ver msi_user.c).
static spinlock_t g_msi_alloc_lock;
static uint32_t g_msi_used;

static int msi_vector_reserved(uint8_t vector) {
  return vector <= 0x62 || (vector >= 0x68 && vector <= 0x6F);
}

int msi_vector_alloc(void) {
  unsigned long fl = spin_lock_irqsave(&g_msi_alloc_lock);
  int found = -1;
  for (int i = 0; i < MSI_VECTOR_COUNT; i++) {
    uint8_t v = (uint8_t)(MSI_VECTOR_BASE + i);
    if (msi_vector_reserved(v) || (g_msi_used & (1u << i)))
      continue;
    g_msi_used |= 1u << i;
    found = v;
    break;
  }
  spin_unlock_irqrestore(&g_msi_alloc_lock, fl);
  return found;
}

void msi_vector_free(uint8_t vector) {
  if (vector < MSI_VECTOR_BASE || vector > MSI_VECTOR_END ||
      msi_vector_reserved(vector))
    return;
  msi_install_handler(vector, NULL);
  unsigned long fl = spin_lock_irqsave(&g_msi_alloc_lock);
  g_msi_used &= ~(1u << (vector - MSI_VECTOR_BASE));
  spin_unlock_irqrestore(&g_msi_alloc_lock, fl);
}

void msi_dispatch(uint8_t vector) {
  if (vector < MSI_VECTOR_BASE || vector > MSI_VECTOR_END)
    return;
  void (*h)(void) = msi_handlers[vector - MSI_VECTOR_BASE];
  if (h) {
    h();
  } else {
    // MSI disparado sin handler: o hemos instalado el stub en la IDT
    // y olvidado msi_install_handler(), o hay un vector fantasma.
    // No lo silenciamos: queremos verlo durante el bring-up.
    LOG_WARN("[MSI] vector 0x%02x sin handler registrado", vector);
  }
}

// ===========================================================================
// msi_handler: entrada del stub MSI (msi_stub_0x60).
//
// El stub empuja int_num=0x60 en el stack y salta a msi_common, que
// salva los registros y llama aquí con el registers_t en RDI.
//
// Este handler despacha el vector MSI al handler registrado y manda
// el EOI al LAPIC.
// ===========================================================================
void msi_handler(registers_t *regs) {
  uint8_t vector = (uint8_t)(regs->int_num & 0xFF);

  // [IRQ-THREADED] Mismo dispatch unificado. Si nadie ha registrado
  // este vector en la capa threaded, caemos al msi_dispatch legacy.
  irqreturn_t tr = irq_threaded_dispatch((int)vector);

  if (tr == IRQ_NONE) {
    msi_dispatch(vector);
  }
  // else: ack ya atendió la fuente; el thread_fn correrá en su kthread.

  extern void lapic_eoi(void);
  lapic_eoi();
}
#include "test.h"

// El asignador nunca entrega vectores fijos ni del pool de usuario, no repite
// vectores y se agota limpiamente.
static void test_msi_vector_alloc(void) {
  int got[MSI_VECTOR_COUNT];
  int n = 0;
  int v;
  while (n < MSI_VECTOR_COUNT && (v = msi_vector_alloc()) >= 0) {
    TEST_ASSERT(v >= MSI_VECTOR_BASE && v <= MSI_VECTOR_END, "dentro de rango");
    TEST_ASSERT(v > 0x62 && !(v >= 0x68 && v <= 0x6F), "no es reservado");
    for (int i = 0; i < n; i++)
      TEST_ASSERT(got[i] != v, "sin repetidos");
    got[n++] = v;
  }
  TEST_ASSERT(n > 0, "al menos un vector libre");
  TEST_ASSERT_EQ(msi_vector_alloc(), -1); // agotado
  for (int i = 0; i < n; i++)
    msi_vector_free((uint8_t)got[i]);
  v = msi_vector_alloc();
  TEST_ASSERT(v >= 0, "reutilizable tras liberar");
  msi_vector_free((uint8_t)v);
}
REGISTER_TEST("idt: asignador de vectores MSI", test_msi_vector_alloc);
