#pragma once
typedef struct task task_t;
task_t *sched_current(void);
void sched_yield(void);
