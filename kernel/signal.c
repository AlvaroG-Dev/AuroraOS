#include "signal.h"
#include "ktime.h"
#include "gdt.h"
#include "klog.h"
#include "process.h"
#include "sched.h"
#include "ptimer.h"
#include "signalfd.h"
#include "string.h"
#include "syscall.h"
#include "uaccess.h"
#include "wait.h"
#include "rseq.h"
#include "cpu.h"
#include <stdbool.h>

extern registers_t *syscall_current_regs(void);

sig_action_t signal_default_action(int sig) {
  switch (sig) {
  case SIGCHLD:
  case SIGCONT:
  case SIGWINCH:
  case SIGURG:
    return SIG_ACT_IGN;
  case SIGSTOP:
  case SIGTSTP:
  case SIGTTIN:
  case SIGTTOU:
    return SIG_ACT_STOP;
  case SIGHUP:
  case SIGINT:
  case SIGKILL:
  case SIGTERM:
  case SIGPIPE:
  case SIGALRM:
  case SIGUSR1:
  case SIGUSR2:
  case SIGVTALRM:
  case SIGPROF:
  case SIGIO:
  case SIGPWR:
  case SIGSTKFLT:
    return SIG_ACT_TERM;
  case SIGQUIT:
  case SIGILL:
  case SIGABRT:
  case SIGFPE:
  case SIGSEGV:
  case SIGBUS:
  case SIGTRAP:
  case SIGSYS:
  case SIGXCPU:
  case SIGXFSZ:
    return SIG_ACT_CORE;
  default:
    // Senales de tiempo real (32-63): terminar, como Linux. Antes se
    // ignoraban, y eso permitia descartarlas al enviarlas.
    if (sig >= 32 && sig < SIG_MAX)
      return SIG_ACT_TERM;
    return SIG_ACT_IGN;
  }
}

// ---------------------------------------------------------------------------
// Layout del rt_sigframe (offsets desde frame_va).
//
//   +0x000  pretcode          (8)
//   +0x008  ucontext          (304)
//      +0x008  uc_flags       (8)
//      +0x010  uc_link        (8)
//      +0x018  uc_stack       (24)
//      +0x030  uc_mcontext    (256, = struct sigcontext)
//         +0x030  gregs[0]  r8
//         ...
//         +0x0a8  gregs[15] rsp
//         +0x0b0  gregs[16] rip
//         +0x0b8  gregs[17] eflags
//         +0x0c0  gregs[18] cs/gs/fs
//         +0x0c8  gregs[19] err
//         +0x0d0  gregs[20] trapno
//         +0x0d8  gregs[21] oldmask
//         +0x0e0  gregs[22] cr2
//         +0x0e8  fpstate ptr
//         +0x0f0  reserved1[8]
//      +0x130  uc_sigmask     (8)
//   +0x138  siginfo           (128)
//   +0x1b8  fpstate           (512)
//   total 0x3f8 = 1016  → alineado a 1024
// ---------------------------------------------------------------------------
#define SF_PRETCODE 0x000
#define SF_UCONTEXT 0x008
#define SF_UC_MCONTEXT (SF_UCONTEXT + 0x028)
#define SF_UC_SIGMASK (SF_UCONTEXT + 0x128)
#define SF_SIGINFO (SF_UCONTEXT + 304)
#define SF_SIZE 1024

// gregs relativos a uc_mcontext.
#define G_R8 0x00
#define G_R9 0x08
#define G_R10 0x10
#define G_R11 0x18
#define G_R12 0x20
#define G_R13 0x28
#define G_R14 0x30
#define G_R15 0x38
#define G_RDI 0x40
#define G_RSI 0x48
#define G_RBP 0x50
#define G_RBX 0x58
#define G_RDX 0x60
#define G_RAX 0x68
#define G_RCX 0x70
#define G_RSP 0x78
#define G_RIP 0x80
#define G_EFL 0x88
#define G_CSGSFS 0x90
#define G_ERR 0x98
#define G_TRAPNO 0xa0
#define G_OLDMASK 0xa8
#define G_CR2 0xb0
#define G_FPSTATE 0xb8
#define SF_FPSTATE 0x1b8 // 16-alineado: frame_va % 16 == 8

// MXCSR_MASK de la CPU (bits de MXCSR que fxrstor acepta).
static uint32_t g_mxcsr_mask;
static uint32_t mxcsr_mask(void) {
  if (!g_mxcsr_mask) {
    uint8_t raw[512 + 16];
    uint8_t *buf = (uint8_t *)(((uintptr_t)raw + 15) & ~(uintptr_t)15);
    memset(buf, 0, 512);
    __asm__ volatile("fxsave64 (%0)" ::"r"(buf) : "memory");
    uint32_t m;
    memcpy(&m, buf + 28, 4);
    g_mxcsr_mask = m ? m : 0xFFBF;
  }
  return g_mxcsr_mask;
}

static int w_u64(uint64_t va, uint64_t v) {
  return copy_to_user((void *)va, &v, 8);
}
static int w_u32(uint64_t va, uint32_t v) {
  return copy_to_user((void *)va, &v, 4);
}

// Construye el rt_sigframe en `frame_va`. Devuelve 0 o -1.
static int build_frame(uint64_t frame_va, int sig, const k_sigaction_t *act,
                       registers_t *regs, uint64_t old_mask) {
  uint64_t mc = frame_va + SF_UC_MCONTEXT;

  // pretcode
  if (w_u64(frame_va + SF_PRETCODE, (uint64_t)act->restorer) < 0)
    return -1;

  // ucontext header
  if (w_u64(frame_va + SF_UCONTEXT + 0x00, 0) < 0)
    return -1; // uc_flags
  if (w_u64(frame_va + SF_UCONTEXT + 0x08, 0) < 0)
    return -1; // uc_link
  if (w_u64(frame_va + SF_UCONTEXT + 0x10, 0) < 0)
    return -1; // ss_sp
  if (w_u64(frame_va + SF_UCONTEXT + 0x18, 0) < 0)
    return -1; // ss_flags+pad
  if (w_u64(frame_va + SF_UCONTEXT + 0x20, 0) < 0)
    return -1; // ss_size

  // gregs
  if (w_u64(mc + G_R8, regs->r8) < 0)
    return -1;
  if (w_u64(mc + G_R9, regs->r9) < 0)
    return -1;
  if (w_u64(mc + G_R10, regs->r10) < 0)
    return -1;
  if (w_u64(mc + G_R11, regs->r11) < 0)
    return -1;
  if (w_u64(mc + G_R12, regs->r12) < 0)
    return -1;
  if (w_u64(mc + G_R13, regs->r13) < 0)
    return -1;
  if (w_u64(mc + G_R14, regs->r14) < 0)
    return -1;
  if (w_u64(mc + G_R15, regs->r15) < 0)
    return -1;
  if (w_u64(mc + G_RDI, regs->rdi) < 0)
    return -1;
  if (w_u64(mc + G_RSI, regs->rsi) < 0)
    return -1;
  if (w_u64(mc + G_RBP, regs->rbp) < 0)
    return -1;
  if (w_u64(mc + G_RBX, regs->rbx) < 0)
    return -1;
  if (w_u64(mc + G_RDX, regs->rdx) < 0)
    return -1;
  if (w_u64(mc + G_RAX, regs->rax) < 0)
    return -1;
  if (w_u64(mc + G_RCX, regs->rcx) < 0)
    return -1;
  if (w_u64(mc + G_RSP, regs->rsp) < 0)
    return -1;
  if (w_u64(mc + G_RIP, regs->rip) < 0)
    return -1;
  if (w_u64(mc + G_EFL, regs->rflags) < 0)
    return -1;
  task_t *ft = sched_current();
  int fv = ft && ft->fault_valid;
  {
    // cs | gs<<16 | fs<<32 | ss<<48, como Linux (Wine mira cs y fs para
    // saber si el hilo estaba en código de 32 bits).
    uint16_t fsel = 0;
    __asm__ volatile("mov %%fs, %0" : "=r"(fsel));
    uint64_t csgsfs = (uint64_t)(uint16_t)regs->cs |
                      ((uint64_t)fsel << 32) |
                      ((uint64_t)(uint16_t)regs->ss << 48);
    if (w_u64(mc + G_CSGSFS, csgsfs) < 0)
      return -1;
  }
  if (w_u64(mc + G_ERR, fv ? ft->fault_err : 0) < 0)
    return -1;
  if (w_u64(mc + G_TRAPNO, fv ? ft->fault_trapno : 0) < 0)
    return -1;
  if (w_u64(mc + G_OLDMASK, sigset_to_user(old_mask)) < 0)
    return -1;
  if (w_u64(mc + G_CR2, fv ? ft->fault_addr : 0) < 0)
    return -1;
  {
    // Estado FPU/SSE del código interrumpido: el manejador puede usar SSE
    // y rt_sigreturn lo restaura (Wine además lo lee para el CONTEXT).
    // La pila del kernel no siempre está alineada a 16 (fxsave lo exige).
    uint8_t raw[512 + 16];
    uint8_t *fx = (uint8_t *)(((uintptr_t)raw + 15) & ~(uintptr_t)15);
    memset(fx, 0, 512);
    __asm__ volatile("fxsave64 (%0)" ::"r"(fx) : "memory");
    if (copy_to_user((void *)(frame_va + SF_FPSTATE), fx, 512) < 0)
      return -1;
    if (w_u64(mc + G_FPSTATE, frame_va + SF_FPSTATE) < 0)
      return -1;
  }

  // uc_sigmask
  if (w_u64(frame_va + SF_UC_SIGMASK, sigset_to_user(old_mask)) < 0)
    return -1;

  // siginfo (128 bytes). Solo los 3 primeros campos importan.
  uint64_t si = frame_va + SF_SIGINFO;
  if (w_u32(si + 0x00, (uint32_t)sig) < 0)
    return -1; // si_signo
  if (w_u32(si + 0x04, 0) < 0)
    return -1; // si_errno
  if (w_u32(si + 0x08, fv ? (uint32_t)ft->fault_code : 0) < 0)
    return -1; // si_code (SI_USER o el de la excepción)
  if (fv) {
    if (w_u64(si + 0x10, ft->fault_addr) < 0)
      return -1; // si_addr
    ft->fault_valid = 0;
  }

  return 0;
}

// Entrega `sig` al proceso actual, si tiene handler. Devuelve 1 si
// entregada, 0 si ignorada, y no retorna si es fatal.
static int deliver(process_t *proc, int sig, registers_t *regs) {
  rseq_signal(sched_current(), regs); // rseq: una senal aborta la seccion critica
  k_sigaction_t *act = &proc->sigactions[sig];

  if (act->handler == SIG_DFL) {
    sig_action_t def = signal_default_action(sig);
    if (def == SIG_ACT_TERM || def == SIG_ACT_CORE) {
      LOG_INFO("[SIG] PID=%u SIG %d -> terminar", proc->pid, sig);
      proc->term_signal = sig; // wait4: WIFSIGNALED/WTERMSIG
      process_exit_group_current(128 + sig);
    }
    if (def == SIG_ACT_STOP) {
      LOG_INFO("[SIG] PID=%u SIG %d -> stop", proc->pid, sig);
      process_stop_current(sig);
    }
    return 1;
  }
  if (act->handler == SIG_IGN) {
    return 1;
  }
  if (!act->restorer) {
    LOG_WARN("[SIG] PID=%u SIG %d sin restorer, ignorado", proc->pid, sig);
    return 1;
  }

  // [A.4] Si SA_ONSTACK está activo y hay altstack configurada,
  // construimos el frame en la altstack en lugar de en regs->rsp.
  // La pila crece hacia abajo, así que el frame empieza en
  // (sp + size) y baja SF_SIZE bytes.
  //
  // ss_flags == SS_DISABLE (2) significa "sin altstack".
  uint64_t sp_base = regs->rsp;
  int on_altstack = 0;
  task_t *st = sched_current();
  // Ya sobre la altstack (señal anidada): seguir debajo de rsp, como Linux.
  int already_on = st && st->ss_sp && !(st->ss_flags & 2) &&
                   regs->rsp > st->ss_sp && regs->rsp <= st->ss_sp + st->ss_size;
  if ((act->flags & SA_ONSTACK) && st && st->ss_sp != 0 &&
      !(st->ss_flags & 2) /* SS_DISABLE */ &&
      st->ss_size >= SF_SIZE + fpu_state_bytes() + 128 && !already_on) {
    sp_base = st->ss_sp + st->ss_size;
    on_altstack = 1;
  } else {
    // [FIX] Reservar 128 B de redzone. La ABI x86_64 permite al código
    // interrumpido usar [rsp-128, rsp) como scratch sin ajustar RSP
    // (funciones hoja). Si construimos el sigframe justo debajo de RSP,
    // sobrescribimos ese scratch y al reanudar el código se encuentra
    // datos basura → #GP o corrupción silenciosa.
    //
    // Linux hace lo mismo en get_sigframe(): sp -= 128 antes de alinear.
    // Solo aplica al stack del usuario; la altstack la controlamos
    // nosotros y no tiene redzone que preservar.
    sp_base -= 128;
  }

  // [FIX] Alineación de handler según SysV x86_64 ABI 3.2.2:
  // la pila debe estar a rsp%16==8 al entrar a una función (porque un
  // `call` normal empuja 8 bytes sobre una pila 16-alineada). El kernel
  // emula ese call poniendo pretcode en [frame_va] y rip=handler.
  // Si frame_va es 16-alineado, el handler entra con rsp%16==0 y el
  // primer movaps [rsp+N] que emita el compilador dispara #GP(0).
  //
  // Restamos 8 al frame_va para que el handler vea rsp%16==8.
  // k_rt_sigreturn lee mc = rsp + 0x28; al haber bajado el frame 8 bytes,
  // rsp tras el `ret` del handler vale frame_va+8, y mc = frame_va+0x30
  // = SF_UC_MCONTEXT, consistente con la nueva base.
  // Estado FPU/SSE/AVX del contexto interrumpido: va debajo del frame (a 64 B)
  // y mc.fpstate lo apunta; sigreturn lo restaura. Sin esto el handler
  // pisaba XMM/YMM del codigo interrumpido.
  uint64_t fsz = fpu_state_bytes();
  uint64_t fpu_va = (sp_base - fsz) & ~63ULL;
  uint64_t frame_va = ((fpu_va - SF_SIZE) & ~0xFULL) - 8;
  task_t *cur = sched_current();
  uint64_t old_mask = cur->sig_blocked;
  if (cur->sig_suspend_active) { // el handler vuelve a la mascara previa a sigsuspend
    old_mask = cur->sig_saved_mask;
    cur->sig_suspend_active = 0;
  }

  if (build_frame(frame_va, sig, act, regs, old_mask) < 0) {
    LOG_ERR("[SIG] PID=%u SIG %d: fallo al construir frame", proc->pid, sig);
    process_exit_group_current(128 + sig);
  }
  {
    void *area = fpu_regs_area(regs);
    if (area) {
      if (copy_to_user((void *)fpu_va, area, fsz) < 0 ||
          w_u64(frame_va + SF_UC_MCONTEXT + 0xb8, fpu_va) < 0)
        process_exit_group_current(128 + sig);
      // El handler arranca con estado FPU por omision (como Linux).
      memset(area, 0, fsz);
      *(uint16_t *)area = 0x37f;       // FCW
      *(uint32_t *)((char *)area + 24) = 0x1F80; // MXCSR
    } else if (w_u64(frame_va + SF_UC_MCONTEXT + 0xb8, 0) < 0) {
      process_exit_group_current(128 + sig);
    }
  }
  // Senal de un temporizador POSIX: si_code = SI_TIMER con id, overrun y
  // valor (la libc monta SIGEV_THREAD sobre esto).
  ptimer_siginfo_t pti;
  if (ptimer_take_siginfo(proc, sig, &pti)) {
    uint64_t si = frame_va + SF_SIGINFO;
    if (w_u32(si + 0x08, (uint32_t)SI_TIMER) < 0 ||
        w_u32(si + 0x10, (uint32_t)pti.timerid) < 0 ||
        w_u32(si + 0x14, (uint32_t)pti.overrun) < 0 ||
        w_u64(si + 0x18, pti.value) < 0)
      process_exit_group_current(128 + sig);
  }

  if (sig == SIGSYS && proc->sigsys.valid) {
    uint64_t si = frame_va + SF_SIGINFO;
    proc->sigsys.valid = 0;
    if (w_u32(si + 0x04, proc->sigsys.data) < 0 || w_u32(si + 0x08, 1 /*SYS_SECCOMP*/) < 0 ||
        w_u64(si + 0x10, proc->sigsys.addr) < 0 ||
        w_u32(si + 0x18, (uint32_t)proc->sigsys.nr) < 0 ||
        w_u32(si + 0x1c, 0xC000003Eu /*AUDIT_ARCH_X86_64*/) < 0)
      process_exit_group_current(128 + sig);
  }

  cur->sig_blocked = old_mask | act->mask | (1ULL << sig);

  regs->rip = (uint64_t)act->handler;
  regs->rsp = frame_va;
  // El manejador es código de 64 bits aunque la señal llegara en código de
  // 32 bits (WoW64).
  regs->cs = USER_CS_RING3;
  regs->ss = USER_DS_RING3;
  regs->rdi = (uint64_t)sig;
  regs->rsi = frame_va + SF_SIGINFO;
  regs->rdx = frame_va + SF_UCONTEXT;

  if (on_altstack) {
    LOG_TRACE("[SIG] PID=%u SIG %d entregada en altstack %p (size=%lu)",
              proc->pid, sig, (void *)frame_va,
              (unsigned long)st->ss_size);
  }

  return 1;
}

void signal_check_pending(void) {
  task_t *cur = sched_current();
  process_t *proc = cur ? cur->proc : NULL;
  if (!proc)
    return;

  registers_t *regs = syscall_current_regs();
  if (!regs)
    return;

  for (;;) {
    uint64_t pending = signal_pending_of(cur);
    if (pending == 0 && !cur->sig_suspend_active)
      return;

    if (pending & (1ULL << SIGKILL)) {
      signal_dequeue_mask(cur, 1ULL << SIGKILL);
      if (proc->group_exiting) // otro hilo hizo exit_group o recibio una mortal
        process_exit_current(proc->group_exit_code);
      if (proc->exec_task && proc->exec_task != cur) // otro hilo hace execve
        process_exit_current(0);
      LOG_INFO("[SIG] PID=%u SIGKILL", proc->pid);
      proc->term_signal = SIGKILL;
      process_exit_group_current(128 + SIGKILL);
    }

    uint64_t deliverable = pending & ~cur->sig_blocked;
    if (deliverable == 0) {
      if (cur->sig_suspend_active) {
        cur->sig_blocked = cur->sig_saved_mask;
        cur->sig_suspend_active = 0;
      }
      return;
    }

    int sig = __builtin_ctzll(deliverable);
    signal_dequeue_mask(cur, 1ULL << sig);
    // Una senal ignorada se descarta y se mira la siguiente (como Linux):
    // asi no se devuelve a userland con la mascara temporal de sigsuspend
    // sin haber ejecutado ningun handler.
    if (signal_is_ignored(proc, sig))
      continue;
    deliver(proc, sig, regs);
    return;
  }
}

// ---------------------------------------------------------------------------
// Senales por hilo
// ---------------------------------------------------------------------------
uint64_t signal_pending_of(task_t *t) {
  if (!t)
    return 0;
  uint64_t p = __atomic_load_n(&t->sig_pending, __ATOMIC_ACQUIRE);
  if (t->proc)
    p |= __atomic_load_n(&t->proc->pending_signals, __ATOMIC_ACQUIRE);
  return p;
}

void signal_dequeue_mask(task_t *t, uint64_t mask) {
  if (!t)
    return;
  __atomic_fetch_and(&t->sig_pending, ~mask, __ATOMIC_ACQ_REL);
  if (t->proc)
    __atomic_fetch_and(&t->proc->pending_signals, ~mask, __ATOMIC_ACQ_REL);
}

uint32_t task_tid(task_t *t) {
  if (!t)
    return 0;
  if (t->tid)
    return t->tid;
  return t->proc ? t->proc->pid : t->id;
}

bool signal_is_ignored(process_t *p, int sig) {
  if (!p || sig <= 0 || sig >= SIG_MAX || sig == SIGKILL || sig == SIGSTOP)
    return false;
  void (*h)(int) = p->sigactions[sig].handler;
  return h == SIG_IGN ||
         (h == SIG_DFL && signal_default_action(sig) == SIG_ACT_IGN);
}

void signal_wake_process(task_t *leader, uint64_t mask) {
  if (!leader || !mask)
    return;
  process_t *p = leader->proc;
  if (!p)
    return;
  // Un hilo por senal (como complete_signal de Linux); casi siempre es una.
  for (uint64_t m = mask; m; m &= m - 1) {
    task_t *t = sched_signal_target_get(p, leader, m & -m);
    if (!t)
      continue; // todos la bloquean: queda pendiente
    wait_queue_interrupt_task(t);
    task_put(t);
  }
}

int signal_send_thread(task_t *t, int sig) {
  if (!t || !t->proc || sig <= 0 || sig >= SIG_MAX)
    return -EINVAL;
  if (!signal_filter_ignored_task(t, t->proc, 1ULL << sig))
    return 0; // ignorada y ni bloqueada ni esperada: descartada, como Linux
  if (sig == SIGKILL || sig == SIGSTOP || sig == SIGCONT) {
    // Afectan al proceso entero.
    return process_kill(t->proc->pid, sig);
  }
  __atomic_fetch_or(&t->sig_pending, 1ULL << sig, __ATOMIC_RELEASE);
  signalfd_notify(t->proc, 1ULL << sig);
  if (!(__atomic_load_n(&t->sig_blocked, __ATOMIC_ACQUIRE) & (1ULL << sig)))
    wait_queue_interrupt_task(t);
  return 0;
}

bool signal_tid_is_pending(uint32_t tid, int sig) {
  bool r = false;
  task_t *t = sched_find_tid_get(tid);
  if (t) {
    r = (__atomic_load_n(&t->sig_pending, __ATOMIC_ACQUIRE) & (1ULL << sig)) != 0;
    task_put(t);
    return r;
  }
  process_t *p = process_find_by_pid(tid); // hilo principal
  if (p && p->task)
    r = (__atomic_load_n(&p->task->sig_pending, __ATOMIC_ACQUIRE) &
         (1ULL << sig)) != 0;
  return r;
}

int signal_send_tid(uint32_t tid, int sig) {
  task_t *t = sched_find_tid_get(tid);
  if (!t) {
    // tid de un hilo principal = pid de su proceso.
    process_t *p = process_find_by_pid(tid);
    if (!p || p->is_zombie || !p->task)
      return -ESRCH;
    return signal_send_thread(p->task, sig);
  }
  int r = signal_send_thread(t, sig);
  task_put(t);
  return r;
}

// ---------------------------------------------------------------------------
// [4.3] Entrega inmediata de una señal usando los registers del fault.
// La usa pf.c cuando una excepción (#PF, #GP, #UD...) en userland debe
// convertirse en señal para el proceso actual.
//
// Si el handler está instalado, redirige el trap frame al handler y
// retorna 1 (el fault ya está resuelto).
// Si es SIG_DFL, actúa según la acción por defecto (típicamente matar)
// y NO retorna.
// ---------------------------------------------------------------------------
int signal_deliver_from_exception(int sig, registers_t *regs) {
  process_t *proc = process_current();
  if (!proc || !regs)
    return 0;
  return deliver(proc, sig, regs);
}

// Señal síncrona de una excepción de CPU en userland (como force_sig_fault
// de Linux): si está bloqueada o ignorada, vuelve a la acción por omisión
// (repetir la instrucción en bucle no tiene sentido).
int signal_force_fault(int sig, int code, uint64_t addr, registers_t *regs) {
  process_t *proc = process_current();
  task_t *t = sched_current();
  if (!proc || !regs || !t)
    return 0;
  if (sig <= 0 || sig >= SIG_MAX)
    return 0;
  uint64_t bit = 1ULL << sig;
  if ((t->sig_blocked & bit) || proc->sigactions[sig].handler == SIG_IGN) {
    t->sig_blocked &= ~bit;
    proc->sigactions[sig].handler = SIG_DFL;
  }
  if (proc->sigactions[sig].handler != SIG_DFL &&
      !proc->sigactions[sig].restorer) {
    proc->term_signal = sig;
    process_exit_group_current(128 + sig);
  }
  t->fault_valid = 1;
  t->fault_trapno = regs->int_num;
  t->fault_err = regs->error_code;
  t->fault_addr = addr;
  t->fault_code = code;
  int r = deliver(proc, sig, regs);
  t->fault_valid = 0;
  return r;
}

// ---------------------------------------------------------------------------
// Syscalls
// ---------------------------------------------------------------------------
int64_t k_rt_sigaction(uint64_t sig, uint64_t act, uint64_t oact,
                       uint64_t sigsetsize, uint64_t _) {
  (void)_;
  // [FIX] Linux SIGRTMAX es 64, y glibc lo consulta/instala al
  // arrancar (nptl lo usa internamente). Nuestro SIG_MAX es 64 y el
  // array sigactions[] tiene índices 0..63, así que la 64 no cabe.
  // Aceptamos la 64 como no-op: devolvemos SIG_DFL si piden la
  // acción antigua, descartamos cualquier instalación. Nadie en
  // Aurora envía la 64, así que no perdemos nada.
  if (sig < 1 || sig > 64) {
    LOG_INFO("[RT_SIGACTION] EINVAL: sig=%lu fuera de [1,64]",
             (unsigned long)sig);
    return -EINVAL;
  }
  if (sigsetsize < 8) {
    LOG_INFO("[SIG-ACTION-EINVAL] sig=%lu sigsetsize=%lu", (unsigned long)sig,
             (unsigned long)sigsetsize);
    return -EINVAL;
  }
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;

  if (sig == 64) {
    if (oact) {
      if (!access_ok((void *)oact, sizeof(k_sigaction_t)))
        return -EFAULT;
      k_sigaction_t cur;
      memset(&cur, 0, sizeof(cur));
      cur.handler = SIG_DFL;
      if (copy_to_user((void *)oact, &cur, sizeof(cur)) < 0)
        return -EFAULT;
    }
    return 0;
  }

  if (sig == SIGKILL || sig == SIGSTOP) {
    if (act) {
      if (!access_ok((void *)act, sizeof(k_sigaction_t)))
        return -EFAULT;
      k_sigaction_t na;
      if (copy_from_user(&na, (void *)act, sizeof(k_sigaction_t)) < 0)
        return -EFAULT;
      if (na.handler != SIG_DFL) {
        LOG_INFO("[SIG-ACTION-EINVAL] sig=%lu handler=%p (no SIG_DFL)",
                 (unsigned long)sig, (void *)na.handler);
        return -EINVAL;
      }
    }
    if (oact) {
      if (!access_ok((void *)oact, sizeof(k_sigaction_t)))
        return -EFAULT;
      k_sigaction_t cur;
      memset(&cur, 0, sizeof(cur));
      cur.handler = SIG_DFL;
      if (copy_to_user((void *)oact, &cur, sizeof(cur)) < 0)
        return -EFAULT;
    }
    return 0;
  }

  if (oact) {
    if (!access_ok((void *)oact, sizeof(k_sigaction_t)))
      return -EFAULT;
    k_sigaction_t cur = proc->sigactions[sig];
    cur.mask = sigset_to_user(cur.mask);
    if (copy_to_user((void *)oact, &cur, sizeof(k_sigaction_t)) < 0)
      return -EFAULT;
  }
  if (act) {
    if (!access_ok((void *)act, sizeof(k_sigaction_t)))
      return -EFAULT;
    k_sigaction_t na;
    if (copy_from_user(&na, (void *)act, sizeof(k_sigaction_t)) < 0)
      return -EFAULT;
    na.mask = sigset_from_user(na.mask) &
              ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));
    proc->sigactions[sig] = na;
  }
  return 0;
}

int64_t k_rt_sigreturn(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                       uint64_t a5) {
  (void)a1;
  (void)a2;
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *proc = process_current();
  registers_t *regs = syscall_current_regs();
  if (!proc || !regs)
    return -EFAULT;

  // Al entrar en rt_sigreturn, RSP = frame_va + 8 (porque el `ret`
  // del handler ya ha popeado pretcode). El ucontext empieza justo
  // en RSP. uc_mcontext está a offset 0x28 desde ahí.
  uint64_t rsp = regs->rsp;
  uint64_t mc = rsp + 0x28;
  uint64_t g[24];
  if (!access_ok((void *)mc, 24 * 8))
    return -EFAULT;
  if (copy_from_user(g, (void *)mc, 24 * 8) < 0)
    return -EFAULT;

  regs->r8 = g[0];
  regs->r9 = g[1];
  regs->r10 = g[2];
  regs->r11 = g[3];
  regs->r12 = g[4];
  regs->r13 = g[5];
  regs->r14 = g[6];
  regs->r15 = g[7];
  regs->rdi = g[8];
  regs->rsi = g[9];
  regs->rbp = g[10];
  regs->rbx = g[11];
  regs->rdx = g[12];
  regs->rax = g[13];
  regs->rcx = g[14];
  regs->rsp = g[15];
  regs->rip = g[16];
  regs->rflags = g[17];
  // g[18] = cs | gs<<16 | fs<<32 | ss<<48. Como Linux: se acepta volver a
  // código de 32 bits (Wine WoW64: 0x23); cualquier otro valor, 64 bits.
  // El resto (err, trapno, oldmask, cr2) se ignora.
  regs->cs = ((uint16_t)g[18] == USER32_CS_RING3) ? USER32_CS_RING3
                                                   : USER_CS_RING3;
  regs->ss = USER_DS_RING3;
  {
    uint64_t fpp = 0;
    if (copy_from_user(&fpp, (void *)(mc + G_FPSTATE), 8) == 0 && fpp) {
      uint8_t raw[512 + 16];
      uint8_t *fx = (uint8_t *)(((uintptr_t)raw + 15) & ~(uintptr_t)15);
      if (copy_from_user(fx, (void *)fpp, 512) == 0) {
        uint32_t mx;
        memcpy(&mx, fx + 24, 4);
        mx &= mxcsr_mask();
        memcpy(fx + 24, &mx, 4);
        __asm__ volatile("fxrstor64 (%0)" ::"r"(fx) : "memory");
      }
    }
  }

  // Restaurar XMM/YMM/MXCSR del contexto interrumpido (g[23] = fpstate).
  if (g[23]) {
    void *area = fpu_regs_area(regs);
    uint32_t fsz = fpu_state_bytes();
    if (area && access_ok((void *)g[23], fsz)) {
      uint8_t tmp[512 + 64];
      uint8_t *a = (uint8_t *)area;
      // Primero el area legacy y la cabecera, luego el resto directo.
      if (copy_from_user(tmp, (void *)g[23],
                         fsz < sizeof(tmp) ? fsz : sizeof(tmp)) < 0)
        return -EFAULT;
      uint64_t bv = *(uint64_t *)(tmp + 512);
      if (fpu_use_xsave) {
        bv &= ((uint64_t)fpu_xsave_hi << 32) | fpu_xsave_lo;
        memset(tmp + 512, 0, 64);
        *(uint64_t *)(tmp + 512) = bv;
      }
      *(uint32_t *)(tmp + 24) &= 0xFFFF; // MXCSR: sin bits reservados
      memcpy(a, tmp, 512 + (fpu_use_xsave ? 64 : 0));
      if (fpu_use_xsave && fsz > 576 &&
          copy_from_user(a + 576, (void *)(g[23] + 576), fsz - 576) < 0)
        return -EFAULT;
    }
  }

  uint64_t mask = 0;
  if (copy_from_user(&mask, (void *)(rsp + 0x128), 8) < 0)
    return -EFAULT;
  sched_current()->sig_blocked =
      sigset_from_user(mask) & ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));

  return (int64_t)regs->rax;
}

// SIG_BLOCK=0, SIG_UNBLOCK=1, SIG_SETMASK=2.
int64_t k_rt_sigprocmask(uint64_t how, uint64_t set, uint64_t oldset,
                         uint64_t sigsetsize, uint64_t a5) {
  (void)a5;
  if (sigsetsize != 8)
    return -EINVAL;

  task_t *cur = sched_current();
  if (!cur || !cur->proc)
    return -EFAULT;

  if (oldset) {
    if (!access_ok((void *)oldset, 8))
      return -EFAULT;
    uint64_t old = sigset_to_user(cur->sig_blocked);
    if (copy_to_user((void *)oldset, &old, 8) < 0)
      return -EFAULT;
  }
  if (set) {
    if (!access_ok((void *)set, 8))
      return -EFAULT;
    uint64_t s = 0;
    if (copy_from_user(&s, (void *)set, 8) < 0)
      return -EFAULT;
    s = sigset_from_user(s);

    uint64_t m = cur->sig_blocked;
    if (how == 0)
      m |= s;
    else if (how == 1)
      m &= ~s;
    else if (how == 2)
      m = s;
    else
      return -EINVAL;

    // SIGKILL y SIGSTOP no son bloqueables.
    __atomic_store_n(&cur->sig_blocked,
                     m & ~((1ULL << SIGKILL) | (1ULL << SIGSTOP)),
                     __ATOMIC_RELEASE);
  }
  return 0;
}

// ---------------------------------------------------------------------------
// rt_sigpending / rt_sigtimedwait / rt_sigsuspend / pause
// ---------------------------------------------------------------------------
#define SIGMASK_UNKILLABLE ((1ULL << SIGKILL) | (1ULL << SIGSTOP))

int64_t k_rt_sigpending(uint64_t set, uint64_t sigsetsize, uint64_t a3,
                        uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  if (sigsetsize != 8)
    return -EINVAL;
  task_t *cur = sched_current();
  if (!cur || !cur->proc)
    return -EFAULT;
  uint64_t pend = signal_pending_of(cur) & cur->sig_blocked;
  uint64_t u = sigset_to_user(pend);
  if (!access_ok((void *)set, 8) || copy_to_user((void *)set, &u, 8) < 0)
    return -EFAULT;
  return 0;
}

// [S7] SIGSYS por seccomp (SECCOMP_RET_TRAP). Como force_sig_seccomp de Linux:
// si el proceso no tiene manejador o la bloquea, muere con SIGSYS.
void signal_raise_sigsys(uint64_t call_addr, int nr, uint32_t data) {
  task_t *cur = sched_current();
  process_t *proc = cur ? (process_t *)cur->proc : NULL;
  if (!proc)
    return;
  k_sigaction_t *act = &proc->sigactions[SIGSYS];
  if (act->handler == SIG_DFL || act->handler == SIG_IGN ||
      (cur->sig_blocked & (1ULL << SIGSYS))) {
    LOG_WARN("[SECCOMP] PID=%u syscall %d bloqueada (TRAP sin manejador): SIGSYS",
             proc->pid, nr);
    proc->term_signal = SIGSYS;
    process_exit_group_current(128 + SIGSYS);
    return;
  }
  proc->sigsys.valid = 1;
  proc->sigsys.data = data;
  proc->sigsys.nr = nr;
  proc->sigsys.addr = call_addr;
  __atomic_fetch_or(&cur->sig_pending, 1ULL << SIGSYS, __ATOMIC_RELEASE);
}

void signal_raise_sigpipe(void) {
  // Como en Linux, SIGPIPE va al hilo que escribio.
  task_t *cur = sched_current();
  if (cur && cur->proc)
    __atomic_fetch_or(&cur->sig_pending, 1ULL << SIGPIPE, __ATOMIC_RELEASE);
}

static bool never_true(void *a) { (void)a; return false; }
static wait_queue_t g_sigwait_wq;
static int g_sigwait_wq_init;

// Espera una senal de `set` (consume la pendiente). timeout NULL = infinito;
// timeout {0,0} = sondeo. Devuelve el numero de senal, -EAGAIN o -EINTR.
int64_t k_rt_sigtimedwait(uint64_t set, uint64_t info, uint64_t timeout,
                          uint64_t sigsetsize, uint64_t a5) {
  (void)a5;
  if (sigsetsize != 8)
    return -EINVAL;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  uint64_t want = 0;
  if (!access_ok((void *)set, 8) || copy_from_user(&want, (void *)set, 8) < 0)
    return -EFAULT;
  want = sigset_from_user(want) & ~SIGMASK_UNKILLABLE;

  uint64_t deadline = 0; // ktime_ns(); 0 = sin plazo
  if (timeout) {
    struct { int64_t s, ns; } ts;
    if (!access_ok((void *)timeout, 16) || copy_from_user(&ts, (void *)timeout, 16) < 0)
      return -EFAULT;
    if (ts.s < 0 || ts.ns < 0 || ts.ns >= 1000000000LL)
      return -EINVAL;
    deadline = ktime_after(ktime_from_ts(ts.s, ts.ns));
  }
  if (!g_sigwait_wq_init) {
    wait_queue_init(&g_sigwait_wq);
    g_sigwait_wq_init = 1;
  }

  task_t *cur = sched_current();
  for (;;) {
    uint64_t pend = signal_pending_of(cur) & want;
    if (pend) {
      int sig = __builtin_ctzll(pend);
      signal_dequeue_mask(cur, 1ULL << sig);
      ptimer_siginfo_t pti;
      bool from_timer = ptimer_take_siginfo(proc, sig, &pti);
      if (info) {
        uint8_t si[128];
        memset(si, 0, sizeof(si));
        *(int32_t *)(si + 0) = sig;
        if (from_timer) {
          *(int32_t *)(si + 8) = SI_TIMER;
          *(int32_t *)(si + 16) = pti.timerid;
          *(int32_t *)(si + 20) = pti.overrun;
          memcpy(si + 24, &pti.value, 8);
        } else {
          *(int32_t *)(si + 8) = 0; // SI_USER
          *(int32_t *)(si + 16) = (int32_t)proc->pid;
          *(int32_t *)(si + 20) = (int32_t)proc->uid;
        }
        if (!access_ok((void *)info, 128) || copy_to_user((void *)info, si, 128) < 0)
          return -EFAULT;
      }
      return sig;
    }
    if (deadline && ktime_ns() >= deadline)
      return -EAGAIN;
    // Mientras se espera, las senales pedidas se desbloquean en este hilo
    // (como Linux) para que una senal de proceso lo elija a el y lo
    // despierte; se consumen aqui (nunca llegan a un handler).
    uint64_t saved = cur->sig_blocked;
    __atomic_store_n(&cur->sig_waiting, want, __ATOMIC_RELEASE);
    __atomic_store_n(&cur->sig_blocked, saved & ~want, __ATOMIC_RELEASE);
    int r = wait_event_interruptible_until(&g_sigwait_wq, never_true, NULL, deadline);
    __atomic_store_n(&cur->sig_blocked, saved, __ATOMIC_RELEASE);
    __atomic_store_n(&cur->sig_waiting, 0, __ATOMIC_RELEASE);
    if (r < 0 && !(signal_pending_of(cur) & want))
      return -EINTR; // otra senal (con handler) interrumpio la espera
  }
}

int sigmask_push(uint64_t set_uptr, uint64_t sigsetsize) {
  uint64_t m;
  if (!set_uptr)
    return 0;
  if (sigsetsize != 8)
    return -EINVAL;
  if (!access_ok((void *)set_uptr, 8) ||
      copy_from_user(&m, (void *)set_uptr, 8) < 0)
    return -EFAULT;
  task_t *cur = sched_current();
  cur->sig_saved_mask = cur->sig_blocked;
  cur->sig_suspend_active = 1;
  __atomic_store_n(&cur->sig_blocked, sigset_from_user(m) & ~SIGMASK_UNKILLABLE,
                   __ATOMIC_RELEASE);
  return 0;
}

void sigmask_pop(int64_t r) {
  task_t *cur = sched_current();
  if (r == -EINTR || !cur->sig_suspend_active)
    return;
  __atomic_store_n(&cur->sig_blocked, cur->sig_saved_mask, __ATOMIC_RELEASE);
  cur->sig_suspend_active = 0;
}

// Sustituye la mascara del hilo y duerme hasta que llegue una senal no
// bloqueada que no se ignore. La mascara original se restaura al volver del
// handler (ver deliver()) o en signal_check_pending().
static int64_t suspend_with_mask(process_t *proc, uint64_t newmask) {
  if (!g_sigwait_wq_init) {
    wait_queue_init(&g_sigwait_wq);
    g_sigwait_wq_init = 1;
  }
  task_t *cur = sched_current();
  cur->sig_saved_mask = cur->sig_blocked;
  cur->sig_suspend_active = 1;
  __atomic_store_n(&cur->sig_blocked, newmask & ~SIGMASK_UNKILLABLE,
                   __ATOMIC_RELEASE);
  for (;;) {
    long r = wait_event_interruptible_timeout(&g_sigwait_wq, never_true, NULL, 0);
    if (r >= 0)
      continue;
    // Como Linux, una senal ignorada (p. ej. SIGCHLD con SIG_DFL) no saca
    // de sigsuspend: se descarta y se sigue esperando. Antes volvia con
    // -EINTR sin ejecutar nada y dejaba puesta la mascara temporal.
    uint64_t d = signal_pending_of(cur) & ~cur->sig_blocked;
    uint64_t ign = 0;
    for (uint64_t m = d; m; m &= m - 1) {
      int sig = __builtin_ctzll(m);
      if (signal_is_ignored(proc, sig))
        ign |= 1ULL << sig;
    }
    if (d & ~ign)
      return -EINTR; // signal_check_pending() ejecuta el handler y restaura la mascara
    signal_dequeue_mask(cur, ign);
  }
}

int64_t k_rt_sigsuspend(uint64_t set, uint64_t sigsetsize, uint64_t a3,
                        uint64_t a4, uint64_t a5) {
  (void)a3; (void)a4; (void)a5;
  if (sigsetsize != 8)
    return -EINVAL;
  process_t *proc = process_current();
  if (!proc)
    return -EFAULT;
  uint64_t m = 0;
  if (!access_ok((void *)set, 8) || copy_from_user(&m, (void *)set, 8) < 0)
    return -EFAULT;
  return suspend_with_mask(proc, sigset_from_user(m));
}

int64_t k_pause(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
  task_t *cur = sched_current();
  if (!cur || !cur->proc)
    return -EFAULT;
  return suspend_with_mask(cur->proc, cur->sig_blocked);
}

uint64_t signal_filter_ignored(process_t *p, uint64_t mask) {
  return signal_filter_ignored_task(p ? p->task : NULL, p, mask);
}

uint64_t signal_filter_ignored_task(task_t *t, process_t *p, uint64_t mask) {
  if (!p)
    return mask;
  // Como sig_ignored() de Linux: una senal que el hilo bloquea o espera en
  // sigtimedwait no se descarta, aunque se ignore (el handler puede cambiar
  // antes de desbloquearla, y sigwaitinfo la recoge igual). musl monta
  // SIGEV_THREAD sobre esto: SIGTIMER con SIG_DFL, bloqueada y recogida
  // con sigwaitinfo.
  uint64_t keep = t ? (__atomic_load_n(&t->sig_blocked, __ATOMIC_ACQUIRE) |
                       __atomic_load_n(&t->sig_waiting, __ATOMIC_ACQUIRE))
                    : 0;
  for (int sig = 1; sig < SIG_MAX; sig++) {
    if (!(mask & (1ULL << sig)))
      continue;
    if (sig == SIGKILL || sig == SIGSTOP)
      continue;
    if (keep & (1ULL << sig))
      continue;

    // SIGCHLD como las demas: con SIG_DFL se ignora y no corta poll() ni
    // sleep(). El shell que quiere enterarse instala un handler (entonces no
    // se filtra) y wait4() despierta por child_wq, no por la senal.

    // [FIX JOB] SIGCONT no se filtra. Si el proceso estaba stopped,
    // process_signal_pid_ex ya lo reanudó antes de llegar aquí; si
    // no, es un no-op que Linux descarta sin encolarlo. Filtrarlo
    // aquí evita un EINTR espurio en wait_common (bug original de
    // nanosleep + bg).
    if (sig == SIGCONT)
      continue;

    void (*h)(int) = p->sigactions[sig].handler;
    if (h == SIG_IGN ||
        (h == SIG_DFL && signal_default_action(sig) == SIG_ACT_IGN))
      mask &= ~(1ULL << sig);
  }
  return mask;
}
// [LinuxKPI L4] signal_pending() de Linux: pendientes (del hilo y del
// proceso) que el hilo no bloquea. SIGKILL y SIGSTOP no se pueden bloquear.
// Bit `sig` como el resto de mascaras del kernel. 0 en hilos del kernel.
uint64_t signal_unblocked_of(task_t *t) {
  if (!t || !t->proc)
    return 0;
  uint64_t blocked = __atomic_load_n(&t->sig_blocked, __ATOMIC_ACQUIRE);
  blocked &= ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));
  return signal_pending_of(t) & ~blocked;
}
