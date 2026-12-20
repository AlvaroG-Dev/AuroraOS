// kernel/sysvipc.c — Semáforos y colas de mensajes System V.
//
//   semget/semop/semtimedop/semctl y msgget/msgsnd/msgrcv/msgctl
//
// (la memoria compartida System V está en sysvshm.c). Las usan PostgreSQL,
// Apache (accept mutex), X servers antiguos, programas de IPC clásicos y
// las pruebas de LTP. Antes devolvían ENOSYS.
//
// Diseño:
//   - Tablas estáticas de SEM_SETS conjuntos y MSG_QUEUES colas, ids
//     seq*N + índice (un id viejo no vale para un objeto nuevo).
//   - Un mutex global protege las dos tablas. Quien debe esperar anota la
//     "generación" global, suelta el mutex y duerme hasta que cambie; todo
//     cambio (semop, msgsnd, msgrcv, RMID, SETVAL...) la incrementa y
//     despierta a todos. Simple y sin pérdidas de aviso.
//   - Sin SEM_UNDO (se acepta el flag y no se deshace nada al salir).
//   - Permisos como sysvshm.c: dueño/creador/root para IPC_SET/IPC_RMID;
//     bits rwx de dueño/grupo/otros para el resto.
#include "heap.h"
#include "klog.h"
#include "mutex.h"
#include "process.h"
#include "rtc.h"
#include "sched.h"
#include "string.h"
#include "time.h"
#include "uaccess.h"
#include "wait.h"
#include <stddef.h>
#include <stdint.h>

#ifndef ENOMSG
#define ENOMSG 42
#endif
#ifndef EIDRM
#define EIDRM 43
#endif

#define SEM_SETS 128
#define SEM_NSEMS_MAX 250 // SEMMSL
#define SEM_OPS_MAX 500   // SEMOPM... (Linux: 500)
#define SEM_VALUE_MAX 32767
#define MSG_QUEUES 128
#define MSG_MAX 8192       // MSGMAX
#define MSG_QBYTES 16384   // MSGMNB

#define IPC_PRIVATE 0
#define IPC_CREAT 01000
#define IPC_EXCL 02000
#define IPC_NOWAIT 04000
#define IPC_RMID 0
#define IPC_SET 1
#define IPC_STAT 2
#define IPC_INFO 3

#define GETPID 11
#define GETVAL 12
#define GETALL 13
#define GETNCNT 14
#define GETZCNT 15
#define SETVAL 16
#define SETALL 17
#define SEM_STAT 18
#define SEM_INFO 19
#define SEM_STAT_ANY 20

#define MSG_STAT 11
#define MSG_INFO 12
#define MSG_STAT_ANY 13
#define MSG_NOERROR 010000
#define MSG_EXCEPT 020000

#define SEM_UNDO 0x1000

typedef struct {
  int32_t key;
  uint32_t uid, gid, cuid, cgid, mode;
  uint16_t seq, pad2;
  uint64_t unused1, unused2;
} k_ipc64_perm_t;
_Static_assert(sizeof(k_ipc64_perm_t) == 48, "ipc64_perm x86_64");

typedef struct {
  k_ipc64_perm_t perm;
  int64_t otime;
  uint64_t unused1;
  int64_t ctime;
  uint64_t unused2;
  uint64_t nsems;
  uint64_t unused3, unused4;
} k_semid64_ds_t;
_Static_assert(sizeof(k_semid64_ds_t) == 104, "semid64_ds x86_64");

typedef struct {
  k_ipc64_perm_t perm;
  int64_t stime, rtime, ctime;
  uint64_t cbytes, qnum, qbytes;
  int32_t lspid, lrpid;
  uint64_t unused4, unused5;
} k_msqid64_ds_t;
_Static_assert(sizeof(k_msqid64_ds_t) == 120, "msqid64_ds x86_64");

typedef struct {
  int32_t semmap, semmni, semmns, semmnu, semmsl, semopm, semume, semusz, semvmx, semaem;
} k_seminfo_t;

typedef struct {
  int32_t msgpool, msgmap, msgmax, msgmnb, msgmni, msgssz, msgtql;
  uint16_t msgseg;
} k_msginfo_t;

typedef struct {
  uint16_t sem_num;
  int16_t sem_op;
  int16_t sem_flg;
} k_sembuf_t;

typedef struct {
  int64_t sec, nsec;
} k_ts_t;

typedef struct {
  int used;
  uint16_t seq;
  int32_t key;
  uint32_t ipcns; // [S7] espacio IPC
  uint32_t uid, gid, cuid, cgid, mode;
  int64_t otime, ctime;
  int nsems;
  uint16_t *val;
  int32_t *pid;
  uint16_t *ncnt, *zcnt;
} sem_set_t;

typedef struct msg_ent {
  struct msg_ent *next;
  int64_t type;
  size_t size;
  uint8_t data[];
} msg_ent_t;

typedef struct {
  int used;
  uint16_t seq;
  int32_t key;
  uint32_t ipcns;
  uint32_t uid, gid, cuid, cgid, mode;
  int64_t stime, rtime, ctime;
  uint64_t cbytes, qnum, qbytes;
  int32_t lspid, lrpid;
  msg_ent_t *head, *tail;
} msg_q_t;

static sem_set_t g_sems[SEM_SETS];
static msg_q_t g_msgs[MSG_QUEUES];
static mutex_t g_ipc_lock = {0};
static wait_queue_t g_ipc_wq;
static uint64_t g_ipc_gen = 1;
static int g_ipc_init;

static void ipc_lock(void) {
  mutex_lock(&g_ipc_lock);
  if (!g_ipc_init) {
    wait_queue_init(&g_ipc_wq);
    g_ipc_init = 1;
  }
}
static void ipc_unlock(void) { mutex_unlock(&g_ipc_lock); }

// Con el mutex cogido: avisa de un cambio.
static void ipc_changed(void) {
  __atomic_add_fetch(&g_ipc_gen, 1, __ATOMIC_SEQ_CST);
  wake_up_all(&g_ipc_wq);
}

struct gen_wait {
  uint64_t seen;
};
static bool gen_cond(void *a) {
  return __atomic_load_n(&g_ipc_gen, __ATOMIC_SEQ_CST) != ((struct gen_wait *)a)->seen;
}

// Duerme (sin el mutex) hasta que cambie la generación `seen`.
// deadline_ticks: 0 = sin límite. Devuelve 0 listo, -EINTR, -EAGAIN (timeout).
static int ipc_sleep(uint64_t seen, uint64_t timeout_ticks) {
  struct gen_wait w = {seen};
  long r = wait_event_interruptible_timeout(&g_ipc_wq, gen_cond, &w, timeout_ticks);
  if (r < 0)
    return -EINTR;
  if (r == 0)
    return -EAGAIN;
  return 0;
}

static int is_owner(const process_t *p, uint32_t uid, uint32_t cuid) {
  return p->euid == 0 || p->euid == uid || p->euid == cuid;
}

// want: 4 = leer, 2 = escribir.
static int may_access(const process_t *p, uint32_t uid, uint32_t cuid, uint32_t gid,
                      uint32_t cgid, uint32_t mode, int want) {
  if (p->euid == 0)
    return 1;
  uint32_t bits;
  if (p->euid == uid || p->euid == cuid)
    bits = (mode >> 6) & 7;
  else if (p->egid == gid || p->egid == cgid)
    bits = (mode >> 3) & 7;
  else
    bits = mode & 7;
  return (bits & (uint32_t)want) == (uint32_t)want;
}

static void fill_perm(k_ipc64_perm_t *o, int32_t key, uint32_t uid, uint32_t gid, uint32_t cuid,
                      uint32_t cgid, uint32_t mode, uint16_t seq) {
  memset(o, 0, sizeof(*o));
  o->key = key;
  o->uid = uid;
  o->gid = gid;
  o->cuid = cuid;
  o->cgid = cgid;
  o->mode = mode;
  o->seq = seq;
}

// ===========================================================================
// Semáforos
// ===========================================================================
static int sem_id(int i) { return (int)g_sems[i].seq * SEM_SETS + i; }
static sem_set_t *sem_by_id(int id) {
  if (id < 0)
    return NULL;
  sem_set_t *s = &g_sems[id % SEM_SETS];
  if (!s->used || s->seq != (uint16_t)(id / SEM_SETS))
    return NULL;
  return s;
}

static void sem_free_set(sem_set_t *s) {
  kfree(s->val);
  kfree(s->pid);
  kfree(s->ncnt);
  kfree(s->zcnt);
  uint16_t seq = s->seq;
  memset(s, 0, sizeof(*s));
  s->seq = seq;
}

int64_t k_semget(uint64_t key_u, uint64_t nsems, uint64_t flg, uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  int32_t key = (int32_t)key_u;
  int ns = (int)nsems;
  ipc_lock();
  int found = -1;
  if (key != IPC_PRIVATE)
    for (int i = 0; i < SEM_SETS; i++)
      if (g_sems[i].used && g_sems[i].key == key && g_sems[i].ipcns == p->ipcns) {
        found = i;
        break;
      }
  int64_t rc;
  if (found >= 0) {
    sem_set_t *s = &g_sems[found];
    if ((flg & IPC_CREAT) && (flg & IPC_EXCL))
      rc = -EEXIST;
    else if (ns < 0 || ns > s->nsems)
      rc = -EINVAL;
    else if (!may_access(p, s->uid, s->cuid, s->gid, s->cgid, s->mode, (flg & 0400) ? 4 : 0) ||
             !may_access(p, s->uid, s->cuid, s->gid, s->cgid, s->mode, (flg & 0200) ? 2 : 0))
      rc = -EACCES;
    else
      rc = sem_id(found);
    ipc_unlock();
    return rc;
  }
  if (key != IPC_PRIVATE && !(flg & IPC_CREAT)) {
    ipc_unlock();
    return -ENOENT;
  }
  if (ns <= 0 || ns > SEM_NSEMS_MAX) {
    ipc_unlock();
    return -EINVAL;
  }
  int slot = -1;
  for (int i = 0; i < SEM_SETS; i++)
    if (!g_sems[i].used) {
      slot = i;
      break;
    }
  if (slot < 0) {
    ipc_unlock();
    return -ENOSPC;
  }
  sem_set_t *s = &g_sems[slot];
  s->val = kzalloc((size_t)ns * sizeof(uint16_t));
  s->pid = kzalloc((size_t)ns * sizeof(int32_t));
  s->ncnt = kzalloc((size_t)ns * sizeof(uint16_t));
  s->zcnt = kzalloc((size_t)ns * sizeof(uint16_t));
  if (!s->val || !s->pid || !s->ncnt || !s->zcnt) {
    kfree(s->val);
    kfree(s->pid);
    kfree(s->ncnt);
    kfree(s->zcnt);
    s->val = NULL;
    s->pid = NULL;
    s->ncnt = s->zcnt = NULL;
    ipc_unlock();
    return -ENOMEM;
  }
  uint16_t seq = (uint16_t)(s->seq + 1);
  s->used = 1;
  s->seq = seq;
  s->key = key;
  s->ipcns = p->ipcns;
  s->nsems = ns;
  s->uid = s->cuid = p->euid;
  s->gid = s->cgid = p->egid;
  s->mode = (uint32_t)(flg & 0777);
  s->ctime = rtc_get_epoch();
  s->otime = 0;
  rc = sem_id(slot);
  ipc_unlock();
  return rc;
}

// Con el mutex cogido. 1 = aplicable ahora; 0 = habría que esperar;
// -ERANGE etc. = error. *blocker = índice del semáforo y 'zero' si espera a 0.
static int sem_try(sem_set_t *s, const k_sembuf_t *ops, int n, int *wait_sem, int *wait_zero) {
  int32_t tmp[SEM_NSEMS_MAX];
  for (int i = 0; i < s->nsems; i++)
    tmp[i] = s->val[i];
  for (int i = 0; i < n; i++) {
    int sn = ops[i].sem_num;
    int op = ops[i].sem_op;
    if (op > 0) {
      if (tmp[sn] + op > SEM_VALUE_MAX)
        return -ERANGE;
      tmp[sn] += op;
    } else if (op == 0) {
      if (tmp[sn] != 0) {
        *wait_sem = sn;
        *wait_zero = 1;
        return 0;
      }
    } else {
      if (tmp[sn] + op < 0) {
        *wait_sem = sn;
        *wait_zero = 0;
        return 0;
      }
      tmp[sn] += op;
    }
  }
  return 1;
}

int64_t k_semtimedop(uint64_t id, uint64_t sops_u, uint64_t nsops, uint64_t ts_u, uint64_t a5) {
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  if (nsops == 0 || nsops > SEM_OPS_MAX)
    return -E2BIG;
  k_sembuf_t *ops = kmalloc(nsops * sizeof(k_sembuf_t));
  if (!ops)
    return -ENOMEM;
  if (!access_ok((void *)sops_u, nsops * sizeof(k_sembuf_t)) ||
      copy_from_user(ops, (void *)sops_u, nsops * sizeof(k_sembuf_t)) < 0) {
    kfree(ops);
    return -EFAULT;
  }
  uint64_t timeout_ticks = 0;
  int have_to = 0;
  if (ts_u) {
    k_ts_t ts;
    if (!access_ok((void *)ts_u, sizeof(ts)) || copy_from_user(&ts, (void *)ts_u, sizeof(ts)) < 0) {
      kfree(ops);
      return -EFAULT;
    }
    if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000LL) {
      kfree(ops);
      return -EINVAL;
    }
    uint64_t ms = (uint64_t)ts.sec * 1000 + (uint64_t)ts.nsec / 1000000;
    if (ms == 0 && (ts.sec || ts.nsec))
      ms = 1;
    timeout_ticks = ms * KERNEL_HZ / 1000;
    have_to = 1;
    if (timeout_ticks == 0)
      timeout_ticks = 1; // timeout nulo = no esperar (se trata abajo)
  }
  int alter = 0;
  for (uint64_t i = 0; i < nsops; i++)
    if (ops[i].sem_op != 0)
      alter = 1;
  uint64_t deadline = have_to ? sched_get_ticks() + timeout_ticks : 0;
  int64_t rc;
  for (;;) {
    ipc_lock();
    sem_set_t *s = sem_by_id((int)id);
    if (!s) {
      ipc_unlock();
      rc = -EINVAL;
      break;
    }
    // Se recomprueba en cada vuelta: el conjunto pudo borrarse (EIDRM).
    int bad = 0;
    for (uint64_t i = 0; i < nsops; i++)
      if (ops[i].sem_num >= (uint16_t)s->nsems)
        bad = 1;
    if (bad) {
      ipc_unlock();
      rc = -EFBIG;
      break;
    }
    if (!may_access(p, s->uid, s->cuid, s->gid, s->cgid, s->mode, alter ? 2 : 4)) {
      ipc_unlock();
      rc = -EACCES;
      break;
    }
    int ws = 0, wz = 0;
    int r = sem_try(s, ops, (int)nsops, &ws, &wz);
    if (r < 0) {
      ipc_unlock();
      rc = r;
      break;
    }
    if (r == 1) {
      for (uint64_t i = 0; i < nsops; i++) {
        s->val[ops[i].sem_num] = (uint16_t)((int)s->val[ops[i].sem_num] + ops[i].sem_op);
        s->pid[ops[i].sem_num] = (int32_t)p->pid;
      }
      s->otime = rtc_get_epoch();
      ipc_changed();
      ipc_unlock();
      rc = 0;
      break;
    }
    // Hay que esperar.
    int nowait = 0;
    for (uint64_t i = 0; i < nsops; i++)
      if (ops[i].sem_flg & IPC_NOWAIT)
        nowait = 1;
    if (nowait) {
      ipc_unlock();
      rc = -EAGAIN;
      break;
    }
    uint64_t left = 0;
    if (have_to) {
      uint64_t now = sched_get_ticks();
      if (now >= deadline) {
        ipc_unlock();
        rc = -EAGAIN;
        break;
      }
      left = deadline - now;
    }
    if (wz)
      s->zcnt[ws]++;
    else
      s->ncnt[ws]++;
    uint64_t seen = __atomic_load_n(&g_ipc_gen, __ATOMIC_SEQ_CST);
    uint16_t seq = s->seq;
    ipc_unlock();
    int w = ipc_sleep(seen, left);
    ipc_lock();
    sem_set_t *s2 = sem_by_id((int)id);
    if (s2 && s2->seq == seq) {
      if (wz)
        s2->zcnt[ws]--;
      else
        s2->ncnt[ws]--;
    }
    int gone = (!s2 || s2->seq != seq);
    ipc_unlock();
    if (gone) {
      rc = -EIDRM;
      break;
    }
    if (w == -EINTR) {
      rc = -EINTR;
      break;
    }
    if (w == -EAGAIN) {
      rc = -EAGAIN;
      break;
    }
  }
  kfree(ops);
  return rc;
}

int64_t k_semop(uint64_t id, uint64_t sops, uint64_t nsops, uint64_t a4, uint64_t a5) {
  (void)a4;
  return k_semtimedop(id, sops, nsops, 0, a5);
}

int64_t k_semctl(uint64_t id, uint64_t semnum, uint64_t cmd_u, uint64_t arg, uint64_t a5) {
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  int cmd = (int)cmd_u & 0xff; // IPC_64 (0x100) viene en los glibc viejos
  int sn = (int)semnum;

  if (cmd == IPC_INFO || cmd == SEM_INFO) {
    k_seminfo_t in;
    memset(&in, 0, sizeof(in));
    in.semmni = SEM_SETS;
    in.semmns = SEM_SETS * SEM_NSEMS_MAX;
    in.semmsl = SEM_NSEMS_MAX;
    in.semopm = SEM_OPS_MAX;
    in.semvmx = SEM_VALUE_MAX;
    in.semaem = SEM_VALUE_MAX;
    in.semume = SEM_OPS_MAX;
    ipc_lock();
    int hi = 0, used = 0, tot = 0;
    for (int i = 0; i < SEM_SETS; i++)
      if (g_sems[i].used) {
        hi = i;
        used++;
        tot += g_sems[i].nsems;
      }
    ipc_unlock();
    if (cmd == SEM_INFO) {
      in.semusz = used; // semusz = sets en uso
      in.semaem = tot;  // semaem = semáforos en uso
    }
    if (!arg || copy_to_user((void *)arg, &in, sizeof(in)) < 0)
      return -EFAULT;
    return hi;
  }

  ipc_lock();
  sem_set_t *s;
  if (cmd == SEM_STAT || cmd == SEM_STAT_ANY)
    s = ((int)id >= 0 && (int)id < SEM_SETS && g_sems[id].used) ? &g_sems[id] : NULL;
  else
    s = sem_by_id((int)id);
  if (!s) {
    ipc_unlock();
    return -EINVAL;
  }
  int64_t rc = 0;
  switch (cmd) {
  case IPC_STAT:
  case SEM_STAT:
  case SEM_STAT_ANY: {
    if (cmd != SEM_STAT_ANY &&
        !may_access(p, s->uid, s->cuid, s->gid, s->cgid, s->mode, 4)) {
      rc = -EACCES;
      break;
    }
    k_semid64_ds_t d;
    memset(&d, 0, sizeof(d));
    fill_perm(&d.perm, s->key, s->uid, s->gid, s->cuid, s->cgid, s->mode, s->seq);
    d.otime = s->otime;
    d.ctime = s->ctime;
    d.nsems = (uint64_t)s->nsems;
    if (!arg || copy_to_user((void *)arg, &d, sizeof(d)) < 0)
      rc = -EFAULT;
    else if (cmd != IPC_STAT)
      rc = sem_id((int)(s - g_sems));
    break;
  }
  case IPC_SET: {
    k_semid64_ds_t d;
    if (!is_owner(p, s->uid, s->cuid)) {
      rc = -EPERM;
      break;
    }
    if (!arg || copy_from_user(&d, (void *)arg, sizeof(d)) < 0) {
      rc = -EFAULT;
      break;
    }
    s->uid = d.perm.uid;
    s->gid = d.perm.gid;
    s->mode = (s->mode & ~0777u) | (d.perm.mode & 0777u);
    s->ctime = rtc_get_epoch();
    break;
  }
  case IPC_RMID:
    if (!is_owner(p, s->uid, s->cuid)) {
      rc = -EPERM;
      break;
    }
    sem_free_set(s);
    ipc_changed(); // los que esperan reciben EIDRM
    break;
  case GETVAL:
  case GETPID:
  case GETNCNT:
  case GETZCNT:
    if (sn < 0 || sn >= s->nsems) {
      rc = -EINVAL;
      break;
    }
    if (!may_access(p, s->uid, s->cuid, s->gid, s->cgid, s->mode, 4)) {
      rc = -EACCES;
      break;
    }
    rc = cmd == GETVAL ? s->val[sn] : cmd == GETPID ? s->pid[sn] : cmd == GETNCNT ? s->ncnt[sn]
                                                                                    : s->zcnt[sn];
    break;
  case GETALL: {
    if (!may_access(p, s->uid, s->cuid, s->gid, s->cgid, s->mode, 4)) {
      rc = -EACCES;
      break;
    }
    if (!arg || !access_ok((void *)arg, (size_t)s->nsems * 2) ||
        copy_to_user((void *)arg, s->val, (size_t)s->nsems * 2) < 0)
      rc = -EFAULT;
    break;
  }
  case SETVAL: {
    if (sn < 0 || sn >= s->nsems) {
      rc = -EINVAL;
      break;
    }
    if (!may_access(p, s->uid, s->cuid, s->gid, s->cgid, s->mode, 2)) {
      rc = -EACCES;
      break;
    }
    int32_t v = (int32_t)arg; // union semun.val (int)
    if (v < 0 || v > SEM_VALUE_MAX) {
      rc = -ERANGE;
      break;
    }
    s->val[sn] = (uint16_t)v;
    s->ctime = rtc_get_epoch();
    ipc_changed();
    break;
  }
  case SETALL: {
    if (!may_access(p, s->uid, s->cuid, s->gid, s->cgid, s->mode, 2)) {
      rc = -EACCES;
      break;
    }
    uint16_t tmp[SEM_NSEMS_MAX];
    size_t nb = (size_t)s->nsems * 2;
    if (!arg || !access_ok((void *)arg, nb) || copy_from_user(tmp, (void *)arg, nb) < 0) {
      rc = -EFAULT;
      break;
    }
    int bad = 0;
    for (int i = 0; i < s->nsems; i++)
      if (tmp[i] > SEM_VALUE_MAX)
        bad = 1;
    if (bad) {
      rc = -ERANGE;
      break;
    }
    memcpy(s->val, tmp, nb);
    s->ctime = rtc_get_epoch();
    ipc_changed();
    break;
  }
  default:
    rc = -EINVAL;
  }
  ipc_unlock();
  return rc;
}

// ===========================================================================
// Colas de mensajes
// ===========================================================================
static int msg_id(int i) { return (int)g_msgs[i].seq * MSG_QUEUES + i; }
static msg_q_t *msg_by_id(int id) {
  if (id < 0)
    return NULL;
  msg_q_t *q = &g_msgs[id % MSG_QUEUES];
  if (!q->used || q->seq != (uint16_t)(id / MSG_QUEUES))
    return NULL;
  return q;
}

static void msg_flush(msg_q_t *q) {
  msg_ent_t *m = q->head;
  while (m) {
    msg_ent_t *n = m->next;
    kfree(m);
    m = n;
  }
  uint16_t seq = q->seq;
  memset(q, 0, sizeof(*q));
  q->seq = seq;
}

int64_t k_msgget(uint64_t key_u, uint64_t flg, uint64_t a3, uint64_t a4, uint64_t a5) {
  (void)a3;
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  int32_t key = (int32_t)key_u;
  ipc_lock();
  int found = -1;
  if (key != IPC_PRIVATE)
    for (int i = 0; i < MSG_QUEUES; i++)
      if (g_msgs[i].used && g_msgs[i].key == key && g_msgs[i].ipcns == p->ipcns) {
        found = i;
        break;
      }
  int64_t rc;
  if (found >= 0) {
    msg_q_t *q = &g_msgs[found];
    if ((flg & IPC_CREAT) && (flg & IPC_EXCL))
      rc = -EEXIST;
    else if (!may_access(p, q->uid, q->cuid, q->gid, q->cgid, q->mode, (flg & 0400) ? 4 : 0) ||
             !may_access(p, q->uid, q->cuid, q->gid, q->cgid, q->mode, (flg & 0200) ? 2 : 0))
      rc = -EACCES;
    else
      rc = msg_id(found);
    ipc_unlock();
    return rc;
  }
  if (key != IPC_PRIVATE && !(flg & IPC_CREAT)) {
    ipc_unlock();
    return -ENOENT;
  }
  int slot = -1;
  for (int i = 0; i < MSG_QUEUES; i++)
    if (!g_msgs[i].used) {
      slot = i;
      break;
    }
  if (slot < 0) {
    ipc_unlock();
    return -ENOSPC;
  }
  msg_q_t *q = &g_msgs[slot];
  uint16_t seq = (uint16_t)(q->seq + 1);
  memset(q, 0, sizeof(*q));
  q->used = 1;
  q->seq = seq;
  q->key = key;
  q->ipcns = p->ipcns;
  q->uid = q->cuid = p->euid;
  q->gid = q->cgid = p->egid;
  q->mode = (uint32_t)(flg & 0777);
  q->qbytes = MSG_QBYTES;
  q->ctime = rtc_get_epoch();
  rc = msg_id(slot);
  ipc_unlock();
  return rc;
}

int64_t k_msgsnd(uint64_t id, uint64_t msgp, uint64_t sz, uint64_t flg, uint64_t a5) {
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  if ((int64_t)sz < 0 || sz > MSG_MAX)
    return -EINVAL;
  int64_t type;
  if (!access_ok((void *)msgp, sizeof(int64_t) + sz) ||
      copy_from_user(&type, (void *)msgp, sizeof(type)) < 0)
    return -EFAULT;
  if (type < 1)
    return -EINVAL;
  msg_ent_t *m = kmalloc(sizeof(msg_ent_t) + sz);
  if (!m)
    return -ENOMEM;
  m->next = NULL;
  m->type = type;
  m->size = sz;
  if (sz && copy_from_user(m->data, (void *)(msgp + sizeof(int64_t)), sz) < 0) {
    kfree(m);
    return -EFAULT;
  }
  for (;;) {
    ipc_lock();
    msg_q_t *q = msg_by_id((int)id);
    if (!q) {
      ipc_unlock();
      kfree(m);
      return -EINVAL;
    }
    if (!may_access(p, q->uid, q->cuid, q->gid, q->cgid, q->mode, 2)) {
      ipc_unlock();
      kfree(m);
      return -EACCES;
    }
    if (sz > q->qbytes) {
      ipc_unlock();
      kfree(m);
      return -EINVAL;
    }
    if (q->cbytes + sz <= q->qbytes) {
      if (q->tail)
        q->tail->next = m;
      else
        q->head = m;
      q->tail = m;
      q->cbytes += sz;
      q->qnum++;
      q->lspid = (int32_t)p->pid;
      q->stime = rtc_get_epoch();
      ipc_changed();
      ipc_unlock();
      return 0;
    }
    if (flg & IPC_NOWAIT) {
      ipc_unlock();
      kfree(m);
      return -EAGAIN;
    }
    uint64_t seen = __atomic_load_n(&g_ipc_gen, __ATOMIC_SEQ_CST);
    uint16_t seq = q->seq;
    ipc_unlock();
    int w = ipc_sleep(seen, 0);
    ipc_lock();
    msg_q_t *q2 = msg_by_id((int)id);
    int gone = (!q2 || q2->seq != seq);
    ipc_unlock();
    if (gone) {
      kfree(m);
      return -EIDRM;
    }
    if (w == -EINTR) {
      kfree(m);
      return -EINTR;
    }
  }
}

int64_t k_msgrcv(uint64_t id, uint64_t msgp, uint64_t sz, uint64_t type, uint64_t flg) {
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  if ((int64_t)sz < 0)
    return -EINVAL;
  int64_t want = (int64_t)type;
  if (!access_ok((void *)msgp, sizeof(int64_t) + sz))
    return -EFAULT;
  for (;;) {
    ipc_lock();
    msg_q_t *q = msg_by_id((int)id);
    if (!q) {
      ipc_unlock();
      return -EINVAL;
    }
    if (!may_access(p, q->uid, q->cuid, q->gid, q->cgid, q->mode, 4)) {
      ipc_unlock();
      return -EACCES;
    }
    // Elegir el mensaje según `type`.
    msg_ent_t *prev = NULL, *pick = NULL, *pick_prev = NULL;
    for (msg_ent_t *m = q->head; m; prev = m, m = m->next) {
      int ok;
      if (want == 0)
        ok = 1;
      else if (want > 0)
        ok = (flg & MSG_EXCEPT) ? (m->type != want) : (m->type == want);
      else
        ok = m->type <= -want;
      if (!ok)
        continue;
      if (want < 0) { // el de menor tipo; a igualdad, el más antiguo
        if (!pick || m->type < pick->type) {
          pick = m;
          pick_prev = prev;
        }
      } else {
        pick = m;
        pick_prev = prev;
        break;
      }
    }
    if (pick) {
      if (pick->size > sz && !(flg & MSG_NOERROR)) {
        ipc_unlock();
        return -E2BIG;
      }
      size_t n = pick->size < sz ? pick->size : sz;
      // Se saca de la cola antes de copiar (la copia puede fallar por fallo
      // de página; en ese caso Linux también pierde el mensaje).
      if (pick_prev)
        pick_prev->next = pick->next;
      else
        q->head = pick->next;
      if (q->tail == pick)
        q->tail = pick_prev;
      q->cbytes -= pick->size;
      q->qnum--;
      q->lrpid = (int32_t)p->pid;
      q->rtime = rtc_get_epoch();
      ipc_changed();
      ipc_unlock();
      int64_t rc = (int64_t)n;
      if (copy_to_user((void *)msgp, &pick->type, sizeof(int64_t)) < 0 ||
          (n && copy_to_user((void *)(msgp + sizeof(int64_t)), pick->data, n) < 0))
        rc = -EFAULT;
      kfree(pick);
      return rc;
    }
    if (flg & IPC_NOWAIT) {
      ipc_unlock();
      return -ENOMSG;
    }
    uint64_t seen = __atomic_load_n(&g_ipc_gen, __ATOMIC_SEQ_CST);
    uint16_t seq = q->seq;
    ipc_unlock();
    int w = ipc_sleep(seen, 0);
    ipc_lock();
    msg_q_t *q2 = msg_by_id((int)id);
    int gone = (!q2 || q2->seq != seq);
    ipc_unlock();
    if (gone)
      return -EIDRM;
    if (w == -EINTR)
      return -EINTR;
  }
}

int64_t k_msgctl(uint64_t id, uint64_t cmd_u, uint64_t buf, uint64_t a4, uint64_t a5) {
  (void)a4;
  (void)a5;
  process_t *p = process_current();
  if (!p)
    return -EFAULT;
  int cmd = (int)cmd_u & 0xff;

  if (cmd == IPC_INFO || cmd == MSG_INFO) {
    k_msginfo_t in;
    memset(&in, 0, sizeof(in));
    in.msgmax = MSG_MAX;
    in.msgmnb = MSG_QBYTES;
    in.msgmni = MSG_QUEUES;
    in.msgssz = 16;
    in.msgtql = 32768;
    in.msgseg = 0xffff;
    ipc_lock();
    int hi = 0, used = 0, nmsg = 0;
    uint64_t bytes = 0;
    for (int i = 0; i < MSG_QUEUES; i++)
      if (g_msgs[i].used) {
        hi = i;
        used++;
        nmsg += (int)g_msgs[i].qnum;
        bytes += g_msgs[i].cbytes;
      }
    ipc_unlock();
    if (cmd == MSG_INFO) {
      in.msgpool = used;
      in.msgmap = nmsg;
      in.msgtql = (int32_t)bytes;
    }
    if (!buf || copy_to_user((void *)buf, &in, sizeof(in)) < 0)
      return -EFAULT;
    return hi;
  }

  ipc_lock();
  msg_q_t *q;
  if (cmd == MSG_STAT || cmd == MSG_STAT_ANY)
    q = ((int)id >= 0 && (int)id < MSG_QUEUES && g_msgs[id].used) ? &g_msgs[id] : NULL;
  else
    q = msg_by_id((int)id);
  if (!q) {
    ipc_unlock();
    return -EINVAL;
  }
  int64_t rc = 0;
  switch (cmd) {
  case IPC_STAT:
  case MSG_STAT:
  case MSG_STAT_ANY: {
    if (cmd != MSG_STAT_ANY &&
        !may_access(p, q->uid, q->cuid, q->gid, q->cgid, q->mode, 4)) {
      rc = -EACCES;
      break;
    }
    k_msqid64_ds_t d;
    memset(&d, 0, sizeof(d));
    fill_perm(&d.perm, q->key, q->uid, q->gid, q->cuid, q->cgid, q->mode, q->seq);
    d.stime = q->stime;
    d.rtime = q->rtime;
    d.ctime = q->ctime;
    d.cbytes = q->cbytes;
    d.qnum = q->qnum;
    d.qbytes = q->qbytes;
    d.lspid = q->lspid;
    d.lrpid = q->lrpid;
    if (!buf || copy_to_user((void *)buf, &d, sizeof(d)) < 0)
      rc = -EFAULT;
    else if (cmd != IPC_STAT)
      rc = msg_id((int)(q - g_msgs));
    break;
  }
  case IPC_SET: {
    k_msqid64_ds_t d;
    if (!is_owner(p, q->uid, q->cuid)) {
      rc = -EPERM;
      break;
    }
    if (!buf || copy_from_user(&d, (void *)buf, sizeof(d)) < 0) {
      rc = -EFAULT;
      break;
    }
    if (d.qbytes > q->qbytes && p->euid != 0) {
      rc = -EPERM; // subir msg_qbytes por encima de MSGMNB: solo root
      break;
    }
    q->qbytes = d.qbytes;
    q->uid = d.perm.uid;
    q->gid = d.perm.gid;
    q->mode = (q->mode & ~0777u) | (d.perm.mode & 0777u);
    q->ctime = rtc_get_epoch();
    ipc_changed();
    break;
  }
  case IPC_RMID:
    if (!is_owner(p, q->uid, q->cuid)) {
      rc = -EPERM;
      break;
    }
    msg_flush(q);
    ipc_changed(); // los que esperan reciben EIDRM
    break;
  default:
    rc = -EINVAL;
  }
  ipc_unlock();
  return rc;
}
