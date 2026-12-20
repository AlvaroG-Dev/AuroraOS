// kernel/aurora_vm.h — API de /dev/aurora-vm (mini-VM de AuroraOS).
//
// Compartida entre el kernel (kernel/vmx.c) y el VMM de espacio de usuario
// (user/musl/apps/aurora-vm). Ver Plan_MiniVM.md. Un open() del dispositivo es
// una VM con un vCPU.
#ifndef AURORA_VM_H
#define AURORA_VM_H

#include <stdint.h>

#define AVM_IOC_BASE 0xA700UL
#define AVM_GET_CAPS (AVM_IOC_BASE + 1)    // struct avm_caps *
#define AVM_SET_MEMORY (AVM_IOC_BASE + 2)  // const struct avm_memory *
#define AVM_SET_REGS (AVM_IOC_BASE + 3)    // const struct avm_regs *
#define AVM_GET_REGS (AVM_IOC_BASE + 4)    // struct avm_regs *
#define AVM_RUN (AVM_IOC_BASE + 5)         // struct avm_exit *
#define AVM_INJECT_IRQ (AVM_IOC_BASE + 6)  // vector | AVM_IRQ_* (por valor); -EBUSY si ya hay una pendiente.
// La interrupcion queda pendiente en el kernel hasta que el huesped puede recibirla
// (IF=1, sin sombra de STI/MOV SS y, si lleva AVM_IRQ_TPR, vector por encima del TPR).
// Cada salida dice en avm_exit.irq_pending si sigue pendiente (-1 = ya entregada):
// el VMM solo debe pasarla al ISR de su PIC/LAPIC cuando el kernel la entrego.
#define AVM_IRQ_TPR (1u << 8)              // viene del LAPIC: respeta el TPR (CR8)
#define AVM_SET_TIMEOUT (AVM_IOC_BASE + 7) // ms (por valor): AVM_RUN devuelve AVM_EXIT_SIGNAL tras ese tiempo; 0 = sin limite

#define AVM_SET_DEBUG (AVM_IOC_BASE + 8)   // flags (por valor): bit0 = interceptar #UD/#DF/#GP/#PF y registrarlos en el log del kernel

#define AVM_SET_FLAGS (AVM_IOC_BASE + 9)   // AVM_VMF_* (por valor)
#define AVM_VMF_APIC (1u << 0)             // CPUID anuncia el APIC local y IA32_APIC_BASE = 0xFEE00900 (el VMM emula el LAPIC por MMIO)
// Sin VPID (para descartar que la TLB etiquetada del huesped cause problemas):
// cada entrada y salida vuelve a vaciar la TLB del huesped, como antes.
#define AVM_VMF_NO_VPID (1u << 1)
// Con VPID (AURORA_VM_VPID=1): la TLB del huesped sobrevive a cada salida. Ya no
// va por omision: con varios hipervisores anidados (log53) el huesped ejecuto
// paginas que ya no eran las suyas; sin VPID cada entrada vacia su TLB.
#define AVM_VMF_VPID (1u << 2)
#define AVM_VMF_ALL (AVM_VMF_APIC | AVM_VMF_NO_VPID | AVM_VMF_VPID)

// TPR del LAPIC (registro 0x80; CR8 = TPR >> 4). El kernel lo mantiene porque
// MOV CR8 (Windows de 64 bits, en cada cambio de IRQL) se resuelve sin salir al VMM.
#define AVM_SET_TPR (AVM_IOC_BASE + 10)      // valor del registro TPR (por valor): escrituras MMIO del huesped
// Clase (1..15) del vector que el LAPIC del VMM tiene bloqueado por el TPR; 0 = ninguno.
// Cuando el huesped baja CR8 por debajo, AVM_RUN sale con AVM_EXIT_TPR.
#define AVM_SET_TPR_WAIT (AVM_IOC_BASE + 11)
// Retira la interrupcion pendiente sin entregar. Devuelve su valor (vector | flags) o -1.
#define AVM_WITHDRAW_IRQ (AVM_IOC_BASE + 12)

// Estadisticas de rendimiento acumuladas (struct avm_stats *). Los tiempos van
// en ciclos de TSC: el VMM los pasa a microsegundos comparando con su reloj.
// Como GET/SET_REGS pero sin leer todo el VMCS (con KVM anidado cuesta ~130 us):
// GET_REGS_LITE garantiza al dia los registros generales, RIP, RSP, RFLAGS,
// CR0/CR3/CR4, EFER, CS/SS (AR y base) y las bases de ES/DS/FS/GS; el resto puede
// estar viejo. SET_REGS_LITE solo aplica los generales, RSP, RIP y RFLAGS. Para
// emular MMIO e INS/OUTS. Un kernel sin ellas devuelve error: usar GET/SET_REGS.
#define AVM_GET_REGS_LITE (AVM_IOC_BASE + 14)
#define AVM_SET_REGS_LITE (AVM_IOC_BASE + 15)
#define AVM_GET_STATS (AVM_IOC_BASE + 13)
struct avm_stats {
  uint64_t runs;      // llamadas a AVM_RUN
  uint64_t windows;   // ventanas (VMCLEAR/VMPTRLD + estado completo + VMLAUNCH)
  uint64_t exits;     // salidas de VM (todas)
  uint64_t ext_exits; // por IRQ del host
  uint64_t ept_maps;  // violaciones EPT resueltas en el kernel
  uint64_t tsc_run;   // dentro de AVM_RUN
  uint64_t tsc_setup; // preparando cada ventana (hasta la primera entrada)
  uint64_t tsc_guest; // entre VMLAUNCH/VMRESUME y la salida
  uint64_t tsc_leave; // al salir de la ventana (leer estado, VMCLEAR)
  uint64_t bp_skipped; // INT3 del huesped en anillo 0 saltados (sin depurador)
  uint64_t bp_rip;     // RIP del ultimo
  uint64_t msr_unk;    // RDMSR/WRMSR de MSR sin emular (lectura 0 / escritura ignorada)
  uint32_t msr_unk_list[8]; // los primeros distintos: indice | bit 31 = escritura
  uint64_t msr_gp;     // RDMSR/WRMSR que dieron #GP
  uint32_t msr_gp_last;
  uint32_t pad0;
  uint64_t mem_waits;  // fallos EPT sin RAM libre en el anfitrion (se libero cache y se reintento)
  uint64_t tsc_mem;    // liberando cache / esperando RAM
  uint64_t tsc_yield;  // cediendo la CPU a otras tareas del anfitrion dentro de AVM_RUN
  // #UD/#GP del huesped: antes de entregarlos se vacian TLB y EPT cacheados y se
  // repite la instruccion una vez (una traduccion vieja ejecuta bytes que no son
  // los de la RAM). exc_retry_fail = los que volvieron a fallar (eran de verdad).
  uint64_t exc_retry, exc_retry_fail, exc_retry_rip;
  uint32_t exc_retry_vec, pad1;
  uint64_t ept_resets; // EPT tirado entero (slot movido/quitado: LFB o ROM de la VGA, reinicio)
};

// Reinicio de la CPU virtual (tras AVM_SET_REGS con el estado de encendido):
// descarta el evento a medio entregar, el IN pendiente, la interrupcion
// pedida, el TPR y su espera, la sombra de STI/MOV SS, CR2 y el estado FPU/SSE.
#define AVM_RESET_CPU (AVM_IOC_BASE + 17)

// Auditoria del EPT (struct avm_ept_check *): recorre todas las paginas mapeadas
// y comprueba que cada una apunta a la pagina del memfd de su slot (una pagina
// mapeada a la fisica equivocada corromperia la RAM del huesped en silencio).
#define AVM_EPT_CHECK (AVM_IOC_BASE + 16)
struct avm_ept_check {
  uint64_t mapped; // paginas presentes en el EPT
  uint64_t bad;    // apuntan a otra fisica que la del memfd
  uint64_t orphan; // presentes pero fuera de todo slot
  uint64_t gpa[4], have[4], want[4]; // las primeras malas (want = 0: huerfana)
  // Paginas de memfd (la RAM del huesped) que otro camino del kernel intento
  // liberar o volver a entregar (rechazado; ver pmm.c, paginas fijadas).
  uint64_t pin_bad_free, pin_bad_alloc, pin_phys;
  uint32_t pin_kind, pin_pad; // 0 = free, 1 = asignacion
  uint64_t pin_callers[6];    // direcciones de retorno en el kernel del ultimo
  // Entrada: donde tiene el VMM mapeado el memfd de la RAM (offset 0). Si uva
  // no es 0, el kernel comprueba que cada pagina presente de ese mapeo es la
  // misma fisica que la del memfd (la que ve el huesped por el EPT). Si el VMM
  // escribiera en otra (copia COW, TLB o PTE viejo), el huesped no veria el DMA.
  uint64_t uva, ulen;
  uint64_t uchecked, ubad, uoff, uhave, uwant;
};

#define AVM_CAP_VMX (1u << 0)
#define AVM_CAP_EPT (1u << 1)
#define AVM_CAP_UNRESTRICTED (1u << 2) // modo real / paginacion sin sombras
#define AVM_CAP_VPID (1u << 3)
#define AVM_CAP_USABLE (1u << 31)      // todo lo necesario para correr un huesped

struct avm_caps {
  uint32_t flags;
  uint32_t vmcs_revision;
  uint64_t ept_vpid_cap; // IA32_VMX_EPT_VPID_CAP
  uint32_t max_memory_mb;
  uint32_t reserved;
};

// Mapea [gpa, gpa+size) del huesped sobre un memfd del VMM (size = 0 quita el slot). El kernel rellena el
// EPT por demanda. gpa/size/offset: multiplos de 4 KiB.
struct avm_memory {
  int32_t fd;
  uint32_t slot; // 0..AVM_MAX_SLOTS-1; reusar el numero reemplaza el slot
  uint64_t gpa;
  uint64_t size;
  uint64_t offset; // dentro del memfd
};
#define AVM_MAX_SLOTS 8

struct avm_seg {
  uint64_t base;
  uint32_t limit;
  uint16_t selector;
  uint16_t pad;
  uint32_t ar; // bytes de acceso VT-x (tipo, S, DPL, P, AVL, L, D/B, G); bit 16 = inutilizable
};

struct avm_regs {
  uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp, rsp;
  uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
  uint64_t rip, rflags;
  uint64_t cr0, cr2, cr3, cr4, efer;
  struct avm_seg cs, ds, es, fs, gs, ss, tr, ldtr;
  uint64_t gdt_base, idt_base;
  uint32_t gdt_limit, idt_limit;
};

#define AVM_EXIT_NONE 0
#define AVM_EXIT_IO 1        // io.*
#define AVM_EXIT_MMIO 2      // mmio.*
#define AVM_EXIT_HLT 3
#define AVM_EXIT_SHUTDOWN 4  // triple fallo / apagado
#define AVM_EXIT_INTR_WINDOW 5
#define AVM_EXIT_SIGNAL 6    // el VMM tiene una senal o un plazo
#define AVM_EXIT_FAIL 7      // fail.* (error de VMX; hay detalle en el log del kernel)
#define AVM_EXIT_TPR 8       // el huesped cambio CR8: reevaluar interrupciones (y retirar la pendiente si ya no cabe)

struct avm_exit {
  uint32_t reason; // AVM_EXIT_*
  uint32_t hw_reason; // motivo VMX bruto (para depurar)
  union {
    struct {
      uint16_t port;
      uint8_t size;     // 1, 2 o 4
      uint8_t is_write; // 1 = OUT
      uint32_t count;   // 1 salvo INS/OUTS con REP
      uint32_t data;    // OUT: valor. IN: el VMM lo rellena antes del siguiente AVM_RUN
      // INS/OUTS (string=1): el VMM transfiere `count` elementos de `size` bytes
      // desde/hacia la direccion lineal `linear` (ES:rDI en INS, DS:rSI en OUTS) y
      // luego ajusta RSI/RDI y RCX (si rep) con AVM_SET_REGS. RIP ya avanzo.
      // asize: 0 = direcciones de 16 bits, 1 = 32, 2 = 64. ilen: longitud de la
      // instruccion (RIP - ilen = la propia INS/OUTS). Con KVM anidado asize y
      // linear pueden llegar mal: el VMM decodifica los prefijos y los rehace.
      uint8_t string;
      uint8_t asize;
      uint8_t rep;
      uint8_t ilen;
      uint64_t linear;
    } io;
    struct {
      uint64_t gpa;
      uint8_t size;
      uint8_t is_write;
      uint8_t pad[6];
      uint64_t data;
    } mmio;
    struct {
      uint64_t code;  // VM-instruction error o motivo de fallo de entrada
      uint64_t qual;
    } fail;
    uint64_t raw[4];
  };
  int32_t irq_pending; // AVM_INJECT_IRQ aun sin entregar (vector | flags) o -1
  uint32_t tpr;        // TPR actual del huesped (formato del registro 0x80)
  // Atajos en el kernel (sin volver al VMM). Con KVM anidado cada vuelta al VMM
  // cuesta ~150 us y la interrupcion de reloj de Windows (RTC a 1024 Hz) hacia
  // ~5 por tick: el huesped no avanzaba. El VMM los rellena antes de cada
  // AVM_RUN y recoge lo que el kernel cambio.
  struct avm_fast {
    uint32_t flags;          // VMM -> kernel: AVM_FAST_*
    uint32_t eoi_count;      // kernel -> VMM: EOI del LAPIC absorbidos (aplicarlos)
    uint8_t rtc_index;       // E/S: indice del puerto 0x70 (con el bit 7 = NMI)
    uint8_t rtc_c;           // E/S: registro C
    uint8_t rtc_pie;         // VMM -> kernel: PIE (registro B bit 6)
    uint8_t rtc_dirty;       // kernel -> VMM: bit0 = cambio el indice, bit1 = se leyo C,
                             // bit2 = el kernel genero ticks (C y rtc_next_tsc al dia)
    // Ticks del RTC en el kernel: con rtc_vec != 0 (IRQ8 por el IOAPIC, de flanco,
    // a ese vector; nada pendiente en el VMM) el kernel inyecta el tick del reloj
    // de Windows y absorbe su EOI sin volver al VMM (antes: una vuelta por tick, a
    // 1024 Hz). Al salir, rtc_kstate dice si se quedo un tick a medias: 1 =
    // pedido sin entregar (sigue en irq_pending), 2 = en servicio (falta su EOI).
    uint8_t rtc_vec;         // VMM -> kernel
    uint8_t rtc_kstate;      // kernel -> VMM
    uint16_t rtc_ticks;      // kernel -> VMM: ticks completos (inyectado + EOI)
    uint64_t rtc_next_tsc;   // E/S: proximo PF en el TSC
    uint64_t rtc_period_tsc; // VMM -> kernel: periodo en ciclos de TSC (0 = sin PF)
    // Escrituras OUT diferidas (AVM_FAST_POST): a los puertos de post_port (0 =
    // hueco) el kernel no sale; las apunta en post[] y sigue. El VMM las aplica en
    // orden nada mas volver AVM_RUN, antes de atender la salida: como cualquier
    // otro acceso al dispositivo (una lectura) sale al VMM, el huesped nunca ve el
    // dispositivo sin ellas. Solo para registros sin efecto inmediato (los de
    // parametros del IDE, la direccion de la tabla PRD...).
    uint16_t post_port[16];  // VMM -> kernel
    uint32_t npost;          // kernel -> VMM
    uint32_t pad2;
    struct avm_post {
      uint16_t port;
      uint8_t size;
      uint8_t pad;
      uint32_t val;
    } post[32];
  } fast;
};
#define AVM_FAST_RTC (1u << 0) // OUT 0x70 e IN 0x71 del registro C en el kernel
#define AVM_FAST_EOI (1u << 1) // escritura del EOI del LAPIC (0xFEE000B0) en el kernel
#define AVM_FAST_POST (1u << 2) // OUT diferidos a los puertos de post_port
#define AVM_POST_MAX 32

#endif
