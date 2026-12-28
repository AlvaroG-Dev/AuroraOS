#pragma once
typedef struct task task_t;
task_t *sched_current(void);
void sched_yield(void);
#include <stdint.h>
#include <stddef.h>
uint64_t sched_get_ticks(void);
size_t sched_stack_left(void);
