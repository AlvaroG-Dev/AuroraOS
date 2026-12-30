// kernel/seccomp.c — seccomp (Plan_Seguridad S7).
//
// Modo estricto (prctl PR_SET_SECCOMP=1): solo read, write, exit, exit_group y
// rt_sigreturn. Modo filtro: programas BPF clasicos (cBPF) que se evaluan en
// cada syscall; se combinan todos los filtros del proceso y manda la accion
// mas restrictiva (KILL_PROCESS < KILL_THREAD < TRAP < ERRNO < USER_NOTIF <
// TRACE < LOG < ALLOW, comparando como int32 igual que Linux).
//
// Diferencias con Linux (documentadas en docs/Plan_Seguridad.md):
//  - los filtros son del proceso entero (TSYNC implicito);
//  - SECCOMP_RET_USER_NOTIF y TRACE se tratan como ERRNO(ENOSYS).

#include "seccomp.h"
#include "heap.h"
#include "klog.h"
#include "process.h"
#include "string.h"
#include "uaccess.h"

#define AUDIT_ARCH_X86_64 0xC000003Eu
#define BPF_MAXINSNS 4096
#define BPF_MEMWORDS 16
#define SECCOMP_MAX_TOTAL_INSNS (BPF_MAXINSNS * 8)

#define SECCOMP_FILTER_FLAG_TSYNC 1u
#define SECCOMP_FILTER_FLAG_LOG 2u
#define SECCOMP_FILTER_FLAG_SPEC_ALLOW 4u
#define SECCOMP_FILTER_FLAG_NEW_LISTENER 8u
#define SECCOMP_FILTER_FLAG_TSYNC_ESRCH 16u

struct seccomp_filter {
  int refs;
  unsigned len;
  unsigned total; // instrucciones acumuladas de la cadena
  struct seccomp_filter *prev;
  struct sock_filter insns[];
};

struct seccomp_data {
  int32_t nr;
  uint32_t arch;
  uint64_t instruction_pointer;
  uint64_t args[6];
};

// Clases y campos BPF (linux/filter.h).
#define BPF_CLASS(c) ((c) & 0x07)
#define BPF_LD 0x00
#define BPF_LDX 0x01
#define BPF_ST 0x02
#define BPF_STX 0x03
#define BPF_ALU 0x04
#define BPF_JMP 0x05
#define BPF_RET 0x06
#define BPF_MISC 0x07
#define BPF_SIZE(c) ((c) & 0x18)
#define BPF_W 0x00
#define BPF_H 0x08
#define BPF_B 0x10
#define BPF_MODE(c) ((c) & 0xe0)
#define BPF_IMM 0x00
#define BPF_ABS 0x20
#define BPF_IND 0x40
#define BPF_MEM 0x60
#define BPF_LEN 0x80
#define BPF_MSH 0xa0
#define BPF_OP(c) ((c) & 0xf0)
#define BPF_ADD 0x00
#define BPF_SUB 0x10
#define BPF_MUL 0x20
#define BPF_DIV 0x30
#define BPF_OR 0x40
#define BPF_AND 0x50
#define BPF_LSH 0x60
#define BPF_RSH 0x70
#define BPF_NEG 0x80
#define BPF_MOD 0x90
#define BPF_XOR 0xa0
#define BPF_JA 0x00
#define BPF_JEQ 0x10
#define BPF_JGT 0x20
#define BPF_JGE 0x30
#define BPF_JSET 0x40
#define BPF_SRC(c) ((c) & 0x08)
#define BPF_K 0x00
#define BPF_X 0x08
#define BPF_RVAL(c) ((c) & 0x18)
#define BPF_A 0x10
#define BPF_MISCOP(c) ((c) & 0xf8)
#define BPF_TAX 0x00
#define BPF_TXA 0x80

// ---------------------------------------------------------------------------
// Validacion (como sk_chk_filter + seccomp_check_filter de Linux)
// ---------------------------------------------------------------------------
int seccomp_bpf_validate(const struct sock_filter *f, unsigned len) {
  if (!f || len == 0 || len > BPF_MAXINSNS)
    return -EINVAL;
  for (unsigned pc = 0; pc < len; pc++) {
    uint16_t code = f[pc].code;
    uint32_t k = f[pc].k;
    switch (BPF_CLASS(code)) {
    case BPF_LD:
      if (BPF_SIZE(code) == BPF_W && BPF_MODE(code) == BPF_ABS) {
        // Solo palabras alineadas dentro de seccomp_data.
        if (k & 3 || k >= sizeof(struct seccomp_data))
          return -EINVAL;
      } else if (BPF_SIZE(code) == BPF_W &&
                 (BPF_MODE(code) == BPF_IMM || BPF_MODE(code) == BPF_LEN)) {
        // ok
      } else if (BPF_SIZE(code) == BPF_W && BPF_MODE(code) == BPF_MEM) {
        if (k >= BPF_MEMWORDS)
          return -EINVAL;
      } else {
        return -EINVAL; // IND, H y B no estan permitidos en seccomp
      }
      break;
    case BPF_LDX:
      if (BPF_SIZE(code) != BPF_W)
        return -EINVAL;
      if (BPF_MODE(code) == BPF_MEM) {
        if (k >= BPF_MEMWORDS)
          return -EINVAL;
      } else if (BPF_MODE(code) != BPF_IMM && BPF_MODE(code) != BPF_LEN) {
        return -EINVAL;
      }
      break;
    case BPF_ST:
    case BPF_STX:
      if (code != (BPF_CLASS(code) | BPF_MEM) || k >= BPF_MEMWORDS)
        return -EINVAL;
      break;
    case BPF_ALU:
      switch (BPF_OP(code)) {
      case BPF_ADD: case BPF_SUB: case BPF_MUL: case BPF_OR: case BPF_AND:
      case BPF_LSH: case BPF_RSH: case BPF_XOR:
        if (BPF_SRC(code) == BPF_K && 0)
          return -EINVAL;
        if ((BPF_OP(code) == BPF_LSH || BPF_OP(code) == BPF_RSH) &&
            BPF_SRC(code) == BPF_K && k >= 32)
          return -EINVAL;
        break;
      case BPF_DIV:
      case BPF_MOD:
        if (BPF_SRC(code) == BPF_K && k == 0)
          return -EINVAL;
        break;
      case BPF_NEG:
        break;
      default:
        return -EINVAL;
      }
      break;
    case BPF_JMP:
      switch (BPF_OP(code)) {
      case BPF_JA:
        if (k >= len - pc - 1)
          return -EINVAL;
        break;
      case BPF_JEQ: case BPF_JGT: case BPF_JGE: case BPF_JSET:
        if (pc + 1 + f[pc].jt >= len || pc + 1 + f[pc].jf >= len)
          return -EINVAL;
        break;
      default:
        return -EINVAL;
      }
      break;
    case BPF_RET:
      if (BPF_RVAL(code) != BPF_K && BPF_RVAL(code) != BPF_A)
        return -EINVAL;
      break;
    case BPF_MISC:
      if (BPF_MISCOP(code) != BPF_TAX && BPF_MISCOP(code) != BPF_TXA)
        return -EINVAL;
      break;
    default:
      return -EINVAL;
    }
  }
  // El ultimo debe ser un RET (todo camino acaba en RET).
  if (BPF_CLASS(f[len - 1].code) != BPF_RET)
    return -EINVAL;
  return 0;
}

// ---------------------------------------------------------------------------
// Interprete
// ---------------------------------------------------------------------------
uint32_t seccomp_bpf_run(const struct sock_filter *f, unsigned len,
                         const void *data, unsigned data_len) {
  uint32_t A = 0, X = 0, mem[BPF_MEMWORDS];
  memset(mem, 0, sizeof(mem));
  for (unsigned pc = 0; pc < len; pc++) {
    const struct sock_filter *i = &f[pc];
    uint16_t c = i->code;
    switch (BPF_CLASS(c)) {
    case BPF_LD:
      if (BPF_MODE(c) == BPF_ABS) {
        if (i->k + 4 > data_len)
          return SECCOMP_RET_KILL_PROCESS;
        memcpy(&A, (const uint8_t *)data + i->k, 4);
      } else if (BPF_MODE(c) == BPF_IMM) {
        A = i->k;
      } else if (BPF_MODE(c) == BPF_LEN) {
        A = data_len;
      } else if (BPF_MODE(c) == BPF_MEM) {
        A = mem[i->k & (BPF_MEMWORDS - 1)];
      }
      break;
    case BPF_LDX:
      if (BPF_MODE(c) == BPF_IMM)
        X = i->k;
      else if (BPF_MODE(c) == BPF_LEN)
        X = data_len;
      else
        X = mem[i->k & (BPF_MEMWORDS - 1)];
      break;
    case BPF_ST:
      mem[i->k & (BPF_MEMWORDS - 1)] = A;
      break;
    case BPF_STX:
      mem[i->k & (BPF_MEMWORDS - 1)] = X;
      break;
    case BPF_ALU: {
      uint32_t s = BPF_SRC(c) == BPF_X ? X : i->k;
      switch (BPF_OP(c)) {
      case BPF_ADD: A += s; break;
      case BPF_SUB: A -= s; break;
      case BPF_MUL: A *= s; break;
      case BPF_DIV:
        if (s == 0) return SECCOMP_RET_KILL_PROCESS;
        A /= s;
        break;
      case BPF_MOD:
        if (s == 0) return SECCOMP_RET_KILL_PROCESS;
        A %= s;
        break;
      case BPF_OR: A |= s; break;
      case BPF_AND: A &= s; break;
      case BPF_XOR: A ^= s; break;
      case BPF_LSH: A = s >= 32 ? 0 : A << s; break;
      case BPF_RSH: A = s >= 32 ? 0 : A >> s; break;
      case BPF_NEG: A = (uint32_t)-(int32_t)A; break;
      }
      break;
    }
    case BPF_JMP: {
      uint32_t s = BPF_SRC(c) == BPF_X ? X : i->k;
      int t = 0;
      switch (BPF_OP(c)) {
      case BPF_JA: pc += i->k; continue;
      case BPF_JEQ: t = A == s; break;
      case BPF_JGT: t = A > s; break;
      case BPF_JGE: t = A >= s; break;
      case BPF_JSET: t = (A & s) != 0; break;
      }
      pc += t ? i->jt : i->jf;
      break;
    }
    case BPF_RET:
      return BPF_RVAL(c) == BPF_A ? A : i->k;
    case BPF_MISC:
      if (BPF_MISCOP(c) == BPF_TAX)
        X = A;
      else
        A = X;
      break;
    }
  }
  return SECCOMP_RET_KILL_PROCESS;
}

// ---------------------------------------------------------------------------
// Cadena de filtros
// ---------------------------------------------------------------------------
static void filter_put(struct seccomp_filter *f) {
  while (f) {
    struct seccomp_filter *prev = f->prev;
    if (__atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL) > 0)
      return;
    kfree(f);
    f = prev;
  }
}

static int cap_ok_for_filter(process_t *p) {
  return p->no_new_privs || capable(CAP_SYS_ADMIN);
}

int seccomp_install_filter(process_t *p, uint64_t uprog, uint32_t flags) {
  if (flags & ~(SECCOMP_FILTER_FLAG_TSYNC | SECCOMP_FILTER_FLAG_LOG |
                SECCOMP_FILTER_FLAG_SPEC_ALLOW | SECCOMP_FILTER_FLAG_TSYNC_ESRCH))
    return (flags & SECCOMP_FILTER_FLAG_NEW_LISTENER) ? -EINVAL : -EINVAL;
  struct {
    uint16_t len;
    uint16_t pad[3];
    uint64_t filter;
  } prog;
  if (!uprog || copy_from_user(&prog, (const void *)uprog, sizeof(prog)) != 0)
    return -EFAULT;
  if (prog.len == 0 || prog.len > BPF_MAXINSNS)
    return -EINVAL;
  // Mismo orden que Linux: EFAULT (copia del programa) y EINVAL antes que
  // EACCES. Firefox detecta TSYNC con seccomp(FILTER, TSYNC, NULL) esperando
  // EFAULT; con EACCES creia que no habia TSYNC, repartia el filtro hilo a
  // hilo con la senal 64 (que aqui no existe) y el proceso de video moria.
  if (!cap_ok_for_filter(p))
    return -EACCES;
  if (p->seccomp_mode == SECCOMP_MODE_STRICT)
    return -EINVAL;
  uint32_t prev_total = p->seccomp ? p->seccomp->total : 0;
  if (prev_total + prog.len > SECCOMP_MAX_TOTAL_INSNS)
    return -ENOMEM;
  struct seccomp_filter *f =
      (struct seccomp_filter *)kmalloc(sizeof(*f) + prog.len * sizeof(struct sock_filter));
  if (!f)
    return -ENOMEM;
  if (copy_from_user(f->insns, (const void *)prog.filter,
                     prog.len * sizeof(struct sock_filter)) != 0) {
    kfree(f);
    return -EFAULT;
  }
  int rc = seccomp_bpf_validate(f->insns, prog.len);
  if (rc != 0) {
    kfree(f);
    return rc;
  }
  f->refs = 1;
  f->len = prog.len;
  f->total = prev_total + prog.len;
  f->prev = p->seccomp; // la referencia del proceso pasa al nuevo eslabon
  p->seccomp = f;
  p->seccomp_mode = SECCOMP_MODE_FILTER;
  return 0;
}

int seccomp_install_strict(process_t *p) {
  if (p->seccomp_mode == SECCOMP_MODE_FILTER)
    return -EINVAL;
  p->seccomp_mode = SECCOMP_MODE_STRICT;
  return 0;
}

void seccomp_inherit(process_t *child, const process_t *parent) {
  child->seccomp_mode = parent->seccomp_mode;
  child->seccomp = parent->seccomp;
  if (child->seccomp)
    __atomic_add_fetch(&child->seccomp->refs, 1, __ATOMIC_ACQ_REL);
}

void seccomp_release(process_t *p) {
  struct seccomp_filter *f = p->seccomp;
  p->seccomp = NULL;
  p->seccomp_mode = 0;
  filter_put(f);
}

int seccomp_action_avail(uint32_t a) {
  switch (a) {
  case SECCOMP_RET_KILL_PROCESS: case SECCOMP_RET_KILL_THREAD:
  case SECCOMP_RET_TRAP: case SECCOMP_RET_ERRNO: case SECCOMP_RET_TRACE:
  case SECCOMP_RET_LOG: case SECCOMP_RET_ALLOW:
    return 0;
  }
  return -EOPNOTSUPP;
}

// ---------------------------------------------------------------------------
// Evaluacion en cada syscall
// ---------------------------------------------------------------------------
int64_t seccomp_check(process_t *p, const registers_t *regs, uint64_t nr,
                      const uint64_t args[6], int *trap, uint32_t *data) {
  *trap = 0;
  *data = 0;
  if (p->seccomp_mode == SECCOMP_MODE_STRICT) {
    // read=0 write=1 exit=60 exit_group=231 rt_sigreturn=15
    if (nr == 0 || nr == 1 || nr == 60 || nr == 231 || nr == 15)
      return 0;
    return INT64_MIN; // KILL
  }
  if (p->seccomp_mode != SECCOMP_MODE_FILTER || !p->seccomp)
    return 0;

  struct seccomp_data sd;
  sd.nr = (int32_t)nr;
  sd.arch = AUDIT_ARCH_X86_64;
  sd.instruction_pointer = regs->rip;
  for (int i = 0; i < 6; i++)
    sd.args[i] = args[i];

  int32_t worst = (int32_t)SECCOMP_RET_ALLOW;
  uint32_t worst_ret = SECCOMP_RET_ALLOW;
  for (struct seccomp_filter *f = p->seccomp; f; f = f->prev) {
    uint32_t r = seccomp_bpf_run(f->insns, f->len, &sd, sizeof(sd));
    uint32_t act = r & SECCOMP_RET_ACTION_FULL;
    if ((int32_t)act < worst || ((int32_t)act == worst && 0)) {
      worst = (int32_t)act;
      worst_ret = r;
    }
  }
  switch (worst_ret & SECCOMP_RET_ACTION_FULL) {
  case SECCOMP_RET_ALLOW:
  case SECCOMP_RET_LOG:
    return 0;
  case SECCOMP_RET_ERRNO: {
    uint32_t e = worst_ret & SECCOMP_RET_DATA;
    if (e > 4095)
      e = 4095;
    return -(int64_t)e;
  }
  case SECCOMP_RET_TRAP:
    *trap = 1;
    *data = worst_ret & SECCOMP_RET_DATA;
    return -38; // ENOSYS en rax mientras corre el manejador
  case SECCOMP_RET_KILL_THREAD:
  case SECCOMP_RET_KILL_PROCESS:
    return INT64_MIN;
  default: // TRACE, USER_NOTIF: sin soporte
    return -38;
  }
}
