// kernel/seccomp.h — seccomp (modo estricto y filtros BPF clasicos).
// Plan_Seguridad S7. Los filtros son del proceso (todos sus hilos), como si
// siempre se pidiera SECCOMP_FILTER_FLAG_TSYNC.
#ifndef KERNEL_SECCOMP_H
#define KERNEL_SECCOMP_H

#include "idt.h"
#include <stdint.h>

struct process;

#define SECCOMP_MODE_DISABLED 0
#define SECCOMP_MODE_STRICT 1
#define SECCOMP_MODE_FILTER 2

#define SECCOMP_RET_KILL_PROCESS 0x80000000u
#define SECCOMP_RET_KILL_THREAD 0x00000000u
#define SECCOMP_RET_TRAP 0x00030000u
#define SECCOMP_RET_ERRNO 0x00050000u
#define SECCOMP_RET_USER_NOTIF 0x7fc00000u
#define SECCOMP_RET_TRACE 0x7ff00000u
#define SECCOMP_RET_LOG 0x7ffc0000u
#define SECCOMP_RET_ALLOW 0x7fff0000u
#define SECCOMP_RET_ACTION_FULL 0xffff0000u
#define SECCOMP_RET_DATA 0x0000ffffu

struct seccomp_filter;

// Resultado de seccomp_check: 0 = ejecutar la syscall; si no, el valor a devolver
// en rax (-errno) y *trap = 1 si hay que entregar SIGSYS.
int64_t seccomp_check(struct process *p, const registers_t *regs, uint64_t nr,
                      const uint64_t args[6], int *trap, uint32_t *data);

int seccomp_install_filter(struct process *p, uint64_t uprog, uint32_t flags);
int seccomp_install_strict(struct process *p);
void seccomp_inherit(struct process *child, const struct process *parent);
void seccomp_release(struct process *p);
int seccomp_action_avail(uint32_t action);

// Interprete BPF para pruebas: ejecuta `prog` sobre un seccomp_data.
struct sock_filter {
  uint16_t code;
  uint8_t jt, jf;
  uint32_t k;
};
int seccomp_bpf_validate(const struct sock_filter *f, unsigned len);
uint32_t seccomp_bpf_run(const struct sock_filter *f, unsigned len,
                         const void *data, unsigned data_len);

#endif
