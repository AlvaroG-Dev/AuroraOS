// kernel/futex.h
#pragma once
#include <stdint.h>

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_REQUEUE 3
#define FUTEX_CMP_REQUEUE 4
#define FUTEX_WAKE_OP 5
#define FUTEX_LOCK_PI 6
#define FUTEX_UNLOCK_PI 7
#define FUTEX_TRYLOCK_PI 8
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define FUTEX_LOCK_PI2 13
#define FUTEX_PRIVATE_FLAG 128
#define FUTEX_CLOCK_REALTIME 256

void futex_init(void);
// [CLONE_CHILD_CLEARTID] Lo llama process.c al morir un hilo.
void futex_wake_user(uint64_t uaddr, int nr_wake);
// Al morir un hilo, con su memoria aun mapeada: libera sus mutex robustos.
void futex_exit_robust(void);

int64_t sys_futex(uint64_t uaddr, uint64_t op, uint64_t val,
                  uint64_t timeout_uptr, uint64_t uaddr2, uint64_t val3);
int64_t sys_futex_waitv(uint64_t waiters, uint64_t nr, uint64_t flags,
                        uint64_t timeout_uptr, uint64_t clockid);
