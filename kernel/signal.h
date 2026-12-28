#ifndef KERNEL_SIGNAL_H
#define KERNEL_SIGNAL_H

#include "idt.h"
#include <stdbool.h>
#include <stdint.h>

struct task;
struct process;

#define SIGHUP 1
#define SIGINT 2
#define SIGQUIT 3
#define SIGILL 4
#define SIGTRAP 5
#define SIGABRT 6
#define SIGBUS 7
#define SIGFPE 8
#define SIGKILL 9
#define SIGUSR1 10
#define SIGSEGV 11
#define SIGUSR2 12
#define SIGPIPE 13
#define SIGALRM 14
#define SIGTERM 15
#define SIGSTKFLT 16
#define SIGCHLD 17
#define SIGCONT 18
#define SIGSTOP 19
#define SIGTSTP 20
#define SIGTTIN 21
#define SIGTTOU 22
#define SIGURG 23
#define SIGXCPU 24
#define SIGXFSZ 25
#define SIGVTALRM 26
#define SIGPROF 27
#define SIGWINCH 28
#define SIGIO 29
#define SIGPWR 30
#define SIGSYS 31

#define SIG_MAX 64

#define SI_USER 0
#define SI_TIMER (-2) // si_code de una senal de timer_create()

#define SIG_DFL ((void (*)(int))0)
#define SIG_IGN ((void (*)(int))1)

#define SA_NOCLDSTOP 0x00000001
#define SA_NOCLDWAIT 0x00000002
#define SA_SIGINFO 0x00000004
#define SA_ONSTACK 0x08000000
#define SA_RESTART 0x10000000
#define SA_NODEFER 0x40000000
#define SA_RESETHAND 0x80000000
#define SA_RESTORER 0x04000000

// Layout compatible con el syscall rt_sigaction de Linux x86_64 (32 bytes).
typedef struct {
  void (*handler)(int);
  uint64_t flags;
  void (*restorer)(void);
  uint64_t mask;
} k_sigaction_t;

typedef enum {
  SIG_ACT_TERM = 0,
  SIG_ACT_IGN = 1,
  SIG_ACT_CORE = 2,
  SIG_ACT_STOP = 3,
  SIG_ACT_CONT = 4,
} sig_action_t;

sig_action_t signal_default_action(int sig);

// Se llama al final de syscall_handler_c, después de que el handler
// haya escrito su valor de retorno en el trap frame.
void signal_check_pending(void);

struct process;
// Devuelve `mask` sin los bits de señales ignoradas (SIG_IGN, o SIG_DFL con
// acción por defecto IGN). SIGKILL/SIGSTOP nunca se filtran.
uint64_t signal_filter_ignored(struct process *p, uint64_t mask);
// Igual, pero mirando la mascara y la espera de sigtimedwait del hilo `t`.
uint64_t signal_filter_ignored_task(struct task *t, struct process *p,
                                    uint64_t mask);

// [syscall.c] Handlers de rt_sigaction/rt_sigreturn. Se definen en
// signal.c pero se registran en la tabla de syscalls de syscall.c.
// La firma coincide con syscall_fn_t: 5 argumentos uint64_t.
int64_t k_rt_sigaction(uint64_t sig, uint64_t act, uint64_t oact,
                       uint64_t sigsetsize, uint64_t a5);
int64_t k_rt_sigreturn(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                       uint64_t a5);
int64_t k_rt_sigprocmask(uint64_t how, uint64_t set, uint64_t oldset,
                         uint64_t sigsetsize, uint64_t a5);

int64_t k_rt_sigpending(uint64_t set, uint64_t sigsetsize, uint64_t a3,
                        uint64_t a4, uint64_t a5);
int64_t k_rt_sigtimedwait(uint64_t set, uint64_t info, uint64_t timeout,
                          uint64_t sigsetsize, uint64_t a5);
int64_t k_rt_sigsuspend(uint64_t set, uint64_t sigsetsize, uint64_t a3,
                        uint64_t a4, uint64_t a5);
int64_t k_pause(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);

// Marca SIGPIPE como pendiente en el hilo actual (write sin lector).
void signal_raise_sigpipe(void);
// [S7] SIGSYS de seccomp con siginfo (SYS_SECCOMP).
void signal_raise_sigsys(uint64_t call_addr, int nr, uint32_t data);

// --- Senales por hilo -------------------------------------------------------
// Pendientes que ve el hilo `t`: las suyas y las de su proceso.
uint64_t signal_pending_of(struct task *t);
// [LinuxKPI L4] Pendientes que el hilo no bloquea (signal_pending de Linux).
uint64_t signal_unblocked_of(struct task *t);
// Quita las senales de `mask` de las pendientes de `t` y de su proceso.
void signal_dequeue_mask(struct task *t, uint64_t mask);
// tid del hilo (el pid del proceso para el hilo principal).
uint32_t task_tid(struct task *t);
// Tras marcar `mask` como pendiente en el proceso de `leader`, despierta a
// un hilo que la pueda atender (si la bloquean todos, a ninguno).
void signal_wake_process(struct task *leader, uint64_t mask);
// Senal dirigida al hilo `t` (tkill/tgkill, SIGEV_THREAD_ID). 0 o -errno.
int signal_send_thread(struct task *t, int sig);
// Envia `sig` al hilo con ese tid (o al principal si tid es un pid).
int signal_send_tid(uint32_t tid, int sig);
// `sig` esta pendiente en el propio hilo `tid` (no en su proceso).
bool signal_tid_is_pending(uint32_t tid, int sig);
// true si la disposicion de `sig` en `p` es ignorarla (SIG_IGN, o SIG_DFL
// con accion por defecto de ignorar).
bool signal_is_ignored(struct process *p, int sig);

// [4.3] Entrega una señal al proceso actual usando los regs del fault.
int signal_deliver_from_exception(int sig, registers_t *regs);
// Excepción de CPU en userland -> señal con trapno/err/cr2 y si_code/si_addr.
int signal_force_fault(int sig, int code, uint64_t addr, registers_t *regs);

// Las mascaras internas (blocked_signals, pending_signals, sa_mask...) usan
// el bit `sig`; el sigset_t de Linux usa el bit `sig - 1`. Toda mascara que
// cruce la frontera con userland (sigprocmask, sigaction, signalfd,
// epoll_pwait, ucontext, /proc) pasa por estas dos funciones.
static inline uint64_t sigset_from_user(uint64_t u) { return u << 1; }
static inline uint64_t sigset_to_user(uint64_t k) { return k >> 1; }

// Mascara temporal de ppoll, pselect6 y epoll_pwait. push: 0, o -EFAULT/-EINVAL.
// pop(r): si la espera acabo con -EINTR la deja puesta hasta entregar la senal
// (signal_check_pending restaura la anterior, como en sigsuspend).
int sigmask_push(uint64_t set_uptr, uint64_t sigsetsize);
void sigmask_pop(int64_t r);

#endif
