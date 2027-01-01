// kernel/procfs.c
//
// procfs: /proc, generado on-demand. Cada lookup construye el
// contenido del fichero en un buffer kmalloc'd y lo guarda en
// node->priv. ops->read lo copia, ops->close lo libera.
//
// No usamos inodos ni caching: cada vfs_lookup() regenera. Es simple,
// correcto, y coherente con el modelo "reconstruir el árbol en cada
// acceso" del VFS de Aurora.

#include "pidfd_inotify.h"
#include "ktime.h"
#include "syscall.h"
#include "cmdline.h"
#include "plog.h"
#include "procfs.h"
#include "memfd.h"
#include "bootdev.h"
#include "lkpi_boot.h"
#include "procfs_dyn.h"
#include "block.h"
#include "cpu.h"
#include "bcache.h"
#include "heap.h"
#include "kmod_sys.h"
#include "klog.h"
#include "net/netif.h"
#include "net/filter.h"
#include "net/tcp.h"
#include "pf.h"
#include "ksyms.h" // vma_t, VMA_ELF, VMA_STACK, VMA_FILE, VMA_ANON
#include "pmm.h"
#include "process.h"
#include "userns.h"
#include "pty.h"
#include "sched.h"
#include "smp_boot.h"
#include "string.h"
#include "swap.h"
#include "sysctl.h"
#include "sysfs.h" // [FIX] sysfs_pci_count / sysfs_pci_get
#include "time.h"
#include "uaccess.h"
#include "vfs.h"
#include <stddef.h>
#include <stdint.h>

// ===========================================================================
// Nodo priv: buffer de contenido + longitud.
// ===========================================================================
typedef struct {
  char *buf;
  size_t len;
} procfs_data_t;

extern uint64_t fs_dev_id(const void *fs);

// ===========================================================================
// Node ops
// ===========================================================================
static int64_t procfs_read(vfs_node_t *node, uint64_t offset, size_t size,
                           void *dst) {
  if (!node || !node->priv || !dst)
    return -EINVAL;
  procfs_data_t *pd = (procfs_data_t *)node->priv;
  if (offset >= pd->len)
    return 0;

  size_t n = pd->len - offset;
  if (n > size)
    n = size;
  memcpy(dst, pd->buf + offset, n);
  return (int64_t)n;
}

static int64_t procfs_write(vfs_node_t *node, uint64_t offset, size_t size,
                            const void *buf) {
  (void)node;
  (void)offset;
  (void)size;
  (void)buf;
  return -EROFS;
}

static int procfs_open(vfs_node_t *node, int flags) {
  LOG_TRACE("[PROCFS-OPEN] path='%s' flags=0x%x", node ? node->name : "?",
            flags);
  if ((flags & O_WRONLY) || (flags & O_RDWR))
    return -EROFS;
  return 0;
}

static int procfs_close(vfs_node_t *node) {
  if (!node)
    return 0;
  procfs_data_t *pd = (procfs_data_t *)node->priv;
  if (pd) {
    if (pd->buf)
      kfree(pd->buf);
    kfree(pd);
    node->priv = NULL;
  }
  return 0;
}

typedef struct {
  char *buf;
  size_t len;
  const sysctl_entry_t *entry; // solo lo usa procfs_sysctl_write
} procfs_sysctl_data_t;

static int64_t procfs_sysctl_write(vfs_node_t *node, uint64_t offset,
                                   size_t size, const void *buf) {
  if (!node || !node->priv || !buf)
    return -EINVAL;
  procfs_sysctl_data_t *sd = (procfs_sysctl_data_t *)node->priv;
  if (!sd->entry || !sd->entry->write)
    return -EIO;

  // Quitar '\n' final si lo hay (Linux sysctl no lo incluye)
  size_t n = size;
  if (n > 0 && ((const char *)buf)[n - 1] == '\n')
    n--;

  int rc = sd->entry->write((const char *)buf, n);
  if (rc != 0)
    return rc;
  return (int64_t)size;
}

static int procfs_sysctl_close(vfs_node_t *node) {
  if (!node)
    return 0;
  procfs_sysctl_data_t *sd = (procfs_sysctl_data_t *)node->priv;
  if (sd) {
    if (sd->buf)
      kfree(sd->buf);
    kfree(sd);
    node->priv = NULL;
  }
  return 0;
}

// [FIX] procfs_open rechaza cualquier O_WRONLY (comportamiento correcto
// para los ficheros read-only de procfs). Los nodos sysctl rw deben
// usar este open permisivo, que deja pasar lectura y escritura.
static int procfs_sysctl_open(vfs_node_t *node, int flags) {
  (void)node;
  (void)flags;
  return 0;
}


// [S7] /proc/<pid>/{uid_map,gid_map,setgroups}
typedef struct {
  char *buf;
  size_t len;
  const sysctl_entry_t *entry;
  uint32_t pid;
  int kind; // 0 uid_map, 1 gid_map, 2 setgroups
} procfs_idmap_data_t;

static int64_t procfs_idmap_write(vfs_node_t *node, uint64_t offset, size_t size,
                                  const void *buf) {
  (void)offset;
  if (!node || !node->priv || !buf)
    return -EINVAL;
  procfs_idmap_data_t *d = (procfs_idmap_data_t *)node->priv;
  process_t *t = process_find_by_pid(d->pid);
  process_t *w = process_current();
  if (!t || !w || !t->userns)
    return -EPERM;
  int rc = d->kind == 2
               ? userns_setgroups_write(w, t->userns, (const char *)buf, size)
               : userns_map_write(w, t->userns, d->kind, (const char *)buf, size);
  if (rc < 0)
    return rc;
  return (int64_t)size;
}

static vfs_ops_t procfs_idmap_ops = {
    .read = procfs_read,
    .write = procfs_idmap_write,
    .open = procfs_sysctl_open,
    .close = procfs_sysctl_close,
};

static vfs_node_t *make_idmap_node(const char *name, uint32_t pid, int kind) {
  process_t *t = process_find_by_pid(pid);
  if (!t)
    return NULL;
  char *b = (char *)kmalloc(512);
  if (!b)
    return NULL;
  int l;
  if (kind == 2)
    l = snprintf(b, 512, "%s\n",
                 (t->userns && t->userns->setgroups_deny) ? "deny" : "allow");
  else
    l = userns_map_read(t->userns, kind, b, 512);
  if (l < 0)
    l = 0;
  vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
  procfs_idmap_data_t *d = (procfs_idmap_data_t *)kzalloc(sizeof(*d));
  if (!n || !d) {
    kfree(b);
    if (n)
      kfree(n);
    if (d)
      kfree(d);
    return NULL;
  }
  strcpy(n->name, name);
  n->flags = VFS_FILE;
  n->ops = &procfs_idmap_ops;
  n->mode = S_IFREG | 0644;
  n->uid = t->euid; // como Linux: dueno el propio proceso
  n->gid = t->egid;
  d->buf = b;
  d->len = (size_t)l;
  d->pid = pid;
  d->kind = kind;
  n->size = (uint64_t)l;
  n->priv = d;
  return n;
}

static int fw_write_cb(const char *buf, size_t len) {
  return fw_command(buf, len);
}

static int lkpi_boot_write_cb(const char *buf, size_t len) {
  if (!capable(CAP_SYS_MODULE))
    return -EPERM;
  return lkpi_boot_command(buf, len);
}

static vfs_ops_t procfs_sysctl_rw_ops = {
    .read = procfs_read,
    .write = procfs_sysctl_write,
    .open = procfs_sysctl_open, // ← antes procfs_open
    .close = procfs_sysctl_close,
};

static vfs_ops_t procfs_file_ops = {
    .read = procfs_read,
    .write = procfs_write,
    .open = procfs_open,
    .close = procfs_close,
    .readable = NULL,
};

// ===========================================================================
// Helpers de formato
// ===========================================================================
static size_t kfmt_u64(char *out, size_t cap, uint64_t v) {
  char tmp[24];
  int n = 0;
  if (v == 0) {
    tmp[n++] = '0';
  } else {
    while (v > 0 && n < (int)sizeof(tmp)) {
      tmp[n++] = (char)('0' + (v % 10));
      v /= 10;
    }
  }
  size_t o = 0;
  while (n > 0 && o + 1 < cap)
    out[o++] = tmp[--n];
  out[o] = '\0';
  return o;
}

// Formato hex con ancho mínimo (min_width dígitos, relleno con '0').
// Linux usa "%08lx" para direcciones: mínimo 8, natural arriba de 8.
static size_t kfmt_hex_min(char *out, size_t cap, uint64_t v, int min_width) {
  static const char hex[] = "0123456789abcdef";
  char tmp[16];
  int n = 0;
  if (v == 0) {
    tmp[n++] = '0';
  } else {
    while (v && n < 16) {
      tmp[n++] = hex[v & 0xF];
      v >>= 4;
    }
  }
  while (n < min_width && n < 16)
    tmp[n++] = '0';
  size_t o = 0;
  while (n > 0 && o + 1 < cap)
    out[o++] = tmp[--n];
  out[o] = '\0';
  return o;
}

static size_t kfmt_i64(char *out, size_t cap, int64_t v) {
  if (v < 0) {
    if (cap < 2)
      return 0;
    out[0] = '-';
    size_t n = kfmt_u64(out + 1, cap - 1, (uint64_t)(-v));
    return n + 1;
  }
  return kfmt_u64(out, cap, (uint64_t)v);
}

static size_t kappend(char *buf, size_t len, size_t cap, const char *s) {
  while (*s && len + 1 < cap)
    buf[len++] = *s++;
  buf[len] = '\0';
  return len;
}

// ===========================================================================
// Estado del proceso en formato Linux.
// ===========================================================================
static char procfs_state_char(const process_t *p, const char **desc_out) {
  if (p->is_zombie) {
    if (desc_out)
      *desc_out = "zombie";
    return 'Z';
  }
  if (p->stopped) {
    if (desc_out)
      *desc_out = "stopped";
    return 'T';
  }
  task_state_t ts = p->task ? p->task->state : TASK_RUNNING;
  if (ts == TASK_BLOCKED) {
    if (desc_out)
      *desc_out = "sleeping";
    return 'S';
  }
  if (desc_out)
    *desc_out = "running";
  return 'R';
}

// ===========================================================================
// Constructores de contenido (cada uno devuelve un buffer kmalloc'd
// con su longitud en *out_len, o NULL).
// ===========================================================================
static char *gen_uptime(size_t *out_len) {
  char *buf = (char *)kmalloc(64);
  if (!buf)
    return NULL;
  uint64_t ticks = sched_get_ticks();
  uint64_t sec = ticks / 1000;
  uint64_t centi = (ticks % 1000) / 10;

  size_t o = 0;
  o += kfmt_u64(buf + o, 64 - o, sec);
  buf[o++] = '.';
  if (centi < 10)
    buf[o++] = '0';
  o += kfmt_u64(buf + o, 64 - o, centi);
  o = kappend(buf, o, 64, " ");
  o = kappend(buf, o, 64, "0.00\n");
  buf[o] = '\0';
  *out_len = o;
  return buf;
}

// /proc/aurora-prof: syscalls con mas tiempo acumulado y fallos de pagina
// por tipo de VMA, en microsegundos. Escribir no hace falta: se compara
// leyendo antes y despues.
uint64_t g_prof_rip_stash[30];
static char *gen_aurora_prof(size_t *out_len) {
  size_t cap = 32768, o = 0;
  char *buf = (char *)kmalloc(cap);
  if (!buf)
    return NULL;
  uint64_t f = klog_get_tsc_freq();
  if (!f)
    f = 1;
  o = kappend(buf, o, cap, "syscall llamadas us\n");
  for (int i = 0; i < 512 && o < cap - 80; i++) {
    uint64_t cyc, cnt = prof_sys_read(i, &cyc);
    if (!cnt)
      continue;
    o += kfmt_u64(buf + o, cap - o, (uint64_t)i);
    o = kappend(buf, o, cap, " ");
    o += kfmt_u64(buf + o, cap - o, cnt);
    o = kappend(buf, o, cap, " ");
    o += kfmt_u64(buf + o, cap - o, cyc / (f / 1000000 ? f / 1000000 : 1));
    o = kappend(buf, o, cap, "\n");
  }
  {
    extern uint64_t g_prof_ticks_user, g_prof_ticks_sys, g_prof_ticks_idle,
        g_prof_ticks_kthread;
    o = kappend(buf, o, cap, "ticks_usuario 1 ");
    o += kfmt_u64(buf + o, cap - o, g_prof_ticks_user);
    o = kappend(buf, o, cap, "\nticks_syscall 1 ");
    o += kfmt_u64(buf + o, cap - o, g_prof_ticks_sys);
    o = kappend(buf, o, cap, "\nticks_kthread 1 ");
    o += kfmt_u64(buf + o, cap - o, g_prof_ticks_kthread);
    o = kappend(buf, o, cap, "\nticks_idle 1 ");
    o += kfmt_u64(buf + o, cap - o, g_prof_ticks_idle);
    o = kappend(buf, o, cap, "\n");
    // Ticks de CPU dentro de cada syscall (muestreo del temporizador): el
    // tiempo que de verdad gasta el kernel, sin contar las esperas.
    extern uint64_t g_prof_sys_ticks[512];
    for (int i = 0; i < 512 && o < cap - 80; i++) {
      if (!g_prof_sys_ticks[i])
        continue;
      o = kappend(buf, o, cap, "t");
      o += kfmt_u64(buf + o, cap - o, (uint64_t)i);
      o = kappend(buf, o, cap, " ");
      o += kfmt_u64(buf + o, cap - o, g_prof_sys_ticks[i]);
      o = kappend(buf, o, cap, " ");
      o += kfmt_u64(buf + o, cap - o, g_prof_sys_ticks[i]);
      o = kappend(buf, o, cap, "\n");
    }
  }
  {
    extern uint64_t g_prof_ep_cyc, g_prof_ep_cnt;
    o = kappend(buf, o, cap, "epoll_eval ");
    o += kfmt_u64(buf + o, cap - o, g_prof_ep_cnt);
    o = kappend(buf, o, cap, " ");
    o += kfmt_u64(buf + o, cap - o, g_prof_ep_cyc / (f / 1000000 ? f / 1000000 : 1));
    o = kappend(buf, o, cap, "\n");
    extern uint64_t prof_lk_read(int k, uint64_t *cyc);
    for (int i = 0; i < 9; i++) {
      uint64_t lcyc, lcnt = prof_lk_read(i, &lcyc);
      if (!lcnt)
        continue;
      o = kappend(buf, o, cap, "lk");
      o += kfmt_u64(buf + o, cap - o, (uint64_t)i);
      o = kappend(buf, o, cap, " ");
      o += kfmt_u64(buf + o, cap - o, lcnt);
      o = kappend(buf, o, cap, " ");
      o += kfmt_u64(buf + o, cap - o, lcyc / (f / 1000000 ? f / 1000000 : 1));
      o = kappend(buf, o, cap, "\n");
    }
  }
  {
    extern uint64_t g_prof_wr_cyc[16], g_prof_wr_cnt[16], g_prof_wr_bytes[16];
    extern uint64_t g_klog_dropped_total;
    o = kappend(buf, o, cap, "klog_descartadas ");
    o += kfmt_u64(buf + o, cap - o, g_klog_dropped_total);
    o = kappend(buf, o, cap, "\n");
    o = kappend(buf, o, cap, "wr_tipo llamadas us bytes\n");
    for (int i = 0; i < 16; i++) {
      if (!g_prof_wr_cnt[i])
        continue;
      o = kappend(buf, o, cap, "wr");
      o += kfmt_u64(buf + o, cap - o, (uint64_t)i);
      o = kappend(buf, o, cap, " ");
      o += kfmt_u64(buf + o, cap - o, g_prof_wr_cnt[i]);
      o = kappend(buf, o, cap, " ");
      o += kfmt_u64(buf + o, cap - o, g_prof_wr_cyc[i] / (f / 1000000 ? f / 1000000 : 1));
      o = kappend(buf, o, cap, " ");
      o += kfmt_u64(buf + o, cap - o, g_prof_wr_bytes[i]);
      o = kappend(buf, o, cap, "\n");
    }
  }
  {
    extern struct prof_wc { char comm[16]; uint64_t cnt, cyc; } g_prof_wc[32];
    o = kappend(buf, o, cap, "write_por_proceso llamadas us\n");
    for (int i = 0; i < 32 && o < cap - 120; i++) {
      if (!g_prof_wc[i].comm[0])
        continue;
      o = kappend(buf, o, cap, "wc ");
      o = kappend(buf, o, cap, g_prof_wc[i].comm);
      o = kappend(buf, o, cap, " ");
      o += kfmt_u64(buf + o, cap - o, g_prof_wc[i].cnt);
      o = kappend(buf, o, cap, " ");
      o += kfmt_u64(buf + o, cap - o, g_prof_wc[i].cyc / (f / 1000000 ? f / 1000000 : 1));
      o = kappend(buf, o, cap, "\n");
    }
  }
  {
    extern struct prof_rip { uint64_t key; uint64_t cnt; } g_prof_rip[1024];
    o = kappend(buf, o, cap, "kr_ticks funcion (RIP del kernel en cada tick)\n");
    for (int top = 0; top < 30 && o < cap - 160; top++) {
      int best = -1;
      uint64_t bc = 0;
      for (int i = 0; i < 1024; i++)
        if (g_prof_rip[i].key && g_prof_rip[i].cnt > bc) {
          bc = g_prof_rip[i].cnt;
          best = i;
        }
      if (best < 0)
        break;
      char sym[96];
      int sl = kernel_symbolize(g_prof_rip[best].key << 6, sym, sizeof(sym));
      if (sl <= 0)
        sym[0] = '?', sym[1] = 0;
      o = kappend(buf, o, cap, "kr ");
      o += kfmt_u64(buf + o, cap - o, bc);
      o = kappend(buf, o, cap, " ");
      o = kappend(buf, o, cap, sym);
      o = kappend(buf, o, cap, "\n");
      // se marca como ya impreso sin perder el dato original
      g_prof_rip[best].cnt = 0;
      // restaurar tras la pasada: ver abajo
      if (top < 30) {
        extern uint64_t g_prof_rip_stash[30];
        g_prof_rip_stash[top] = bc | ((uint64_t)best << 48);
      }
    }
    {
      extern uint64_t g_prof_rip_stash[30];
      for (int top = 0; top < 30; top++)
        if (g_prof_rip_stash[top]) {
          g_prof_rip[g_prof_rip_stash[top] >> 48].cnt =
              g_prof_rip_stash[top] & 0xFFFFFFFFFFFFULL;
          g_prof_rip_stash[top] = 0;
        }
    }
  }
  o = kappend(buf, o, cap, "pf_tipo fallos us us_disco\n");
  for (int i = 0; i < 8 && o < cap - 80; i++) {
    uint64_t pf_n, pf_cyc, pf_io;
    pf_prof_read(i, &pf_n, &pf_cyc, &pf_io);
    if (!pf_n)
      continue;
    o = kappend(buf, o, cap, "pf");
    o += kfmt_u64(buf + o, cap - o, (uint64_t)i);
    o = kappend(buf, o, cap, " ");
    o += kfmt_u64(buf + o, cap - o, pf_n);
    o = kappend(buf, o, cap, " ");
    o += kfmt_u64(buf + o, cap - o, pf_cyc / (f / 1000000 ? f / 1000000 : 1));
    o = kappend(buf, o, cap, " ");
    o += kfmt_u64(buf + o, cap - o, pf_io / 1000);
    o = kappend(buf, o, cap, "\n");
  }
  buf[o] = '\0';
  *out_len = o;
  return buf;
}

static char *gen_version(size_t *out_len) {
  static const char v[] = "AuroraOS version 0.1.0 (x86_64) "
                          "(built with aurora-gcc, glibc userland)\n";
  size_t n = sizeof(v) - 1;
  char *buf = (char *)kmalloc(n + 1);
  if (!buf)
    return NULL;
  memcpy(buf, v, n);
  buf[n] = '\0';
  *out_len = n;
  return buf;
}

// /proc/cpuinfo: un bloque por CPU en línea, con el formato de Linux (lo leen
// lscpu, htop, neofetch, Python os.cpu_count() en algunos casos, Configuración).
static char *gen_cpuinfo(size_t *out_len) {
  uint32_t a, b, c, d;
  char vendor[13];
  cpuid(0, 0, &a, &b, &c, &d);
  uint32_t max_leaf = a;
  memcpy(vendor, &b, 4);
  memcpy(vendor + 4, &d, 4);
  memcpy(vendor + 8, &c, 4);
  vendor[12] = 0;
  uint32_t f1a = 0, f1b = 0, f1c = 0, f1d = 0, f7b = 0;
  if (max_leaf >= 1)
    cpuid(1, 0, &f1a, &f1b, &f1c, &f1d);
  if (max_leaf >= 7)
    cpuid(7, 0, &a, &f7b, &c, &d);
  uint32_t family = (f1a >> 8) & 0xF, model = (f1a >> 4) & 0xF;
  if (family == 0xF)
    family += (f1a >> 20) & 0xFF;
  if (family == 0x6 || family >= 0xF)
    model |= ((f1a >> 16) & 0xF) << 4;
  char brand[49] = "CPU x86_64";
  cpuid(0x80000000u, 0, &a, &b, &c, &d);
  if (a >= 0x80000004u) {
    uint32_t r[12];
    for (uint32_t i = 0; i < 3; i++)
      cpuid(0x80000002u + i, 0, &r[i * 4], &r[i * 4 + 1], &r[i * 4 + 2],
            &r[i * 4 + 3]);
    memcpy(brand, r, 48);
    brand[48] = 0;
  }
  const char *bp = brand;
  while (*bp == ' ')
    bp++;
  uint64_t mhz = klog_get_tsc_freq() / 1000000ull;

  // Banderas más consultadas (no la lista completa de Linux).
  static const struct {
    uint8_t reg, bit;
    const char *name;
  } fl[] = {{0, 0, "fpu"},     {0, 4, "tsc"},      {0, 5, "msr"},
            {0, 6, "pae"},     {0, 8, "cx8"},      {0, 9, "apic"},
            {0, 15, "cmov"},   {0, 19, "clflush"}, {0, 23, "mmx"},
            {0, 24, "fxsr"},   {0, 25, "sse"},     {0, 26, "sse2"},
            {0, 28, "ht"},     {1, 0, "pni"},      {1, 1, "pclmulqdq"},
            {1, 9, "ssse3"},   {1, 12, "fma"},     {1, 13, "cx16"},
            {1, 19, "sse4_1"}, {1, 20, "sse4_2"},  {1, 22, "movbe"},
            {1, 23, "popcnt"}, {1, 25, "aes"},     {1, 26, "xsave"},
            {1, 28, "avx"},    {1, 29, "f16c"},    {1, 30, "rdrand"},
            {1, 31, "hypervisor"}, {2, 3, "bmi1"}, {2, 5, "avx2"},
            {2, 8, "bmi2"},    {2, 9, "erms"},     {2, 16, "avx512f"},
            {2, 18, "rdseed"}, {2, 19, "adx"},     {2, 29, "sha_ni"}};
  char flags[400];
  size_t fo = 0;
  flags[0] = 0;
  for (unsigned i = 0; i < sizeof(fl) / sizeof(fl[0]); i++) {
    uint32_t reg = fl[i].reg == 0 ? f1d : fl[i].reg == 1 ? f1c : f7b;
    if (reg & (1u << fl[i].bit))
      fo += (size_t)snprintf(flags + fo, sizeof(flags) - fo, "%s%s",
                             fo ? " " : "", fl[i].name);
    if (fo >= sizeof(flags) - 1)
      break;
  }

  int ncpu = smp_online_cpus();
  if (ncpu < 1)
    ncpu = 1;
  size_t cap = (size_t)ncpu * 900 + 64;
  char *buf = (char *)kmalloc(cap);
  if (!buf)
    return NULL;
  size_t o = 0;
  for (int i = 0; i < ncpu && o < cap; i++)
    o += (size_t)snprintf(
        buf + o, cap - o,
        "processor\t: %d\nvendor_id\t: %s\ncpu family\t: %u\nmodel\t\t: %u\n"
        "model name\t: %s\nstepping\t: %u\ncpu MHz\t\t: %lu.000\n"
        "physical id\t: 0\nsiblings\t: %d\ncore id\t\t: %d\ncpu cores\t: %d\n"
        "apicid\t\t: %d\nfpu\t\t: yes\nwp\t\t: yes\nflags\t\t: %s\n"
        "bogomips\t: %lu.00\nclflush size\t: 64\ncache_alignment\t: 64\n"
        "address sizes\t: 48 bits physical, 48 bits virtual\n\n",
        i, vendor, family, model, bp, f1a & 0xF,
        (unsigned long)(cpu_cur_mhz(i) ? cpu_cur_mhz(i) : mhz), ncpu, i,
        ncpu, i, flags, (unsigned long)(mhz * 2));
  if (o >= cap)
    o = cap - 1;
  buf[o] = 0;
  *out_len = o;
  return buf;
}

// /proc/last_kmsg: log del arranque anterior, conservado en RAM tras un
// reinicio caliente (panic + reset, cuelgue + boton reset). Vacio si no hay.
static char *gen_last_kmsg(size_t *out_len) {
  size_t cap = plog_prev_len();
  char *buf = (char *)kmalloc(cap + 1);
  if (!buf)
    return NULL;
  size_t n = plog_prev_read(buf, cap);
  buf[n] = '\0';
  *out_len = n;
  return buf;
}

// /proc/cmdline: la linea del kernel (cmdline= de aurora.conf) con '\n'.
static char *gen_cmdline(size_t *out_len) {
  const char *c = kernel_cmdline();
  size_t n = strlen(c);
  char *buf = (char *)kmalloc(n + 2);
  if (!buf)
    return NULL;
  memcpy(buf, c, n);
  buf[n] = '\n';
  buf[n + 1] = '\0';
  *out_len = n + 1;
  return buf;
}

static char *gen_meminfo(size_t *out_len) {
  const size_t CAP = 16 * 1024;
  char *buf = (char *)kmalloc(CAP);
  if (!buf)
    return NULL;

  uint64_t total_pages = pmm_total_usable_pages(); // [FIX B]
  uint64_t free_pages = pmm_free_pages_count();
  uint64_t used_pages =
      (total_pages > free_pages) ? (total_pages - free_pages) : 0;

  uint64_t page_kb = PAGE_SIZE / 1024;
  uint64_t total_kb = total_pages * page_kb;
  uint64_t free_kb = free_pages * page_kb;
  uint64_t used_kb = used_pages * page_kb;

  size_t o = 0;
#define APPEND_KV(key, val)                                                    \
  do {                                                                         \
    o = kappend(buf, o, CAP, key);                                             \
    o += kfmt_u64(buf + o, CAP - o, (val));                                    \
    o = kappend(buf, o, CAP, " kB\n");                                         \
  } while (0)

  // ---- Cabecera ----
  APPEND_KV("MemTotal:       ", total_kb);
  APPEND_KV("MemFree:        ", free_kb);
  // Reclamable sin matar a nadie: la cache de bloques (se devuelve bajo presion
  // en kswapd y en el fallo de pagina). Las paginas mapeadas de ext2 no se
  // cuentan como disponibles: solo se sueltan al cerrar el ultimo mapeo.
  extern size_t bc_cache_bytes(void);
  extern uint64_t ext2_cached_pages(void);
  uint64_t bc_kb = bc_cache_bytes() / 1024;
  uint64_t map_kb = ext2_cached_pages() * page_kb;
  APPEND_KV("MemAvailable:   ", free_kb + bc_kb);
  APPEND_KV("MemUsed:        ", used_kb);
  APPEND_KV("Buffers:        ", 0);
  APPEND_KV("Cached:         ", bc_kb + map_kb);
  APPEND_KV("MappedFileCache:", map_kb);

  // ---- Swap ----
  APPEND_KV("SwapCached:     ", 0);
  APPEND_KV("SwapTotal:      ", swap_total_bytes() / 1024);
  APPEND_KV("SwapFree:       ", swap_free_bytes() / 1024);

  // ---- Active/Inactive (sin reclaim) ----
  APPEND_KV("Active:         ", 0);
  APPEND_KV("Inactive:       ", 0);
  APPEND_KV("Active(anon):   ", 0);
  APPEND_KV("Inactive(anon): ", 0);
  APPEND_KV("Active(file):   ", 0);
  APPEND_KV("Inactive(file): ", 0);
  APPEND_KV("Unevictable:    ", 0);
  APPEND_KV("Mlocked:        ", 0);

  // ---- Anon / Mapped ----
  APPEND_KV("Mapped:         ", 0);
  APPEND_KV("AnonPages:      ", 0);
  APPEND_KV("Shmem:          ", 0);
  APPEND_KV("KReclaimable:   ", 0);
  APPEND_KV("Slab:           ", 0);
  APPEND_KV("SReclaimable:   ", 0);
  APPEND_KV("SUnreclaim:     ", 0);

  // ---- Commit ----
  APPEND_KV("Committed_AS:   ", 0);
  APPEND_KV("CommitLimit:    ", total_kb / 2);

  // ---- Tablas del kernel ----
  APPEND_KV("PageTables:     ", 0);
  APPEND_KV("NFS_Unstable:   ", 0);
  APPEND_KV("Bounce:         ", 0);
  APPEND_KV("WritebackTmp:   ", 0);

  // ---- Vmalloc (nuestro heap no es vmalloc) ----
  APPEND_KV("VmallocTotal:   ", 0);
  APPEND_KV("VmallocUsed:    ", 0);
  APPEND_KV("VmallocChunk:   ", 0);
  APPEND_KV("Percpu:         ", 0);

  // ---- Huge pages (no soportadas pero las claves deben existir) ----
  APPEND_KV("AnonHugePages:  ", 0);
  APPEND_KV("ShmemHugePages: ", 0);
  APPEND_KV("ShmemPmdMapped: ", 0);
  APPEND_KV("FileHugePages:  ", 0);
  APPEND_KV("FilePmdMapped:  ", 0);
  APPEND_KV("HugePages_Total:", 0);
  APPEND_KV("HugePages_Free: ", 0);
  APPEND_KV("HugePages_Rsvd: ", 0);
  APPEND_KV("HugePages_Surp: ", 0);
  APPEND_KV("Hugepagesize:   ", 2048);
  APPEND_KV("Hugetlb:        ", 0);

  // ---- DirectMap ----
  APPEND_KV("DirectMap4k:    ", total_kb);
  APPEND_KV("DirectMap2M:    ", 0);
  APPEND_KV("DirectMap1G:    ", 0);

  // ---- Resto de campos que glibc/procps buscan ----
  APPEND_KV("Dirty:          ", 0);
  APPEND_KV("Writeback:      ", 0);

#undef APPEND_KV

  buf[o] = '\0';
  *out_len = o;
  return buf;
}

// Unidad de los tiempos de /proc: 100 por segundo (AT_CLKTCK). Iban en ms, y ps,
// top o el monitor de VS Code mostraban diez veces la CPU real.
#define PROC_HZ_NS 10000000ULL

static size_t stat_cpu_line(char *buf, size_t o, size_t cap, const char *name,
                            const uint64_t v[3]) {
  char l[128];
  // user nice system idle iowait irq softirq steal guest guest_nice
  snprintf(l, sizeof(l), "%s %lu 0 %lu %lu 0 0 0 0 0 0\n", name,
           (unsigned long)(v[0] / PROC_HZ_NS), (unsigned long)(v[1] / PROC_HZ_NS),
           (unsigned long)(v[2] / PROC_HZ_NS));
  return kappend(buf, o, cap, l);
}

static char *gen_stat(size_t *out_len) {
  int ncpu = smp_online_cpus();
  if (ncpu < 1)
    ncpu = 1;
  if (ncpu > MAX_CPUS)
    ncpu = MAX_CPUS;
  const size_t CAP = 512 + (size_t)ncpu * 96;
  char *buf = (char *)kmalloc(CAP);
  if (!buf)
    return NULL;

  // Una linea por CPU, como Linux: glibc/Chromium cuentan CPUs con ellas.
  uint64_t v[3], all[3] = {0, 0, 0};
  for (int i = 0; i < ncpu; i++) {
    sched_cpu_times(i, &v[0], &v[1], &v[2]);
    for (int k = 0; k < 3; k++)
      all[k] += v[k];
  }
  size_t o = stat_cpu_line(buf, 0, CAP, "cpu ", all);
  for (int i = 0; i < ncpu; i++) {
    char name[16];
    snprintf(name, sizeof(name), "cpu%d", i);
    sched_cpu_times(i, &v[0], &v[1], &v[2]);
    o = stat_cpu_line(buf, o, CAP, name, v);
  }
  char l[64];
  snprintf(l, sizeof(l), "btime %lu\n",
           (unsigned long)((ktime_real_ns() - (int64_t)ktime_ns()) / 1000000000LL));
  o = kappend(buf, o, CAP, l);
  o = kappend(buf, o, CAP, "processes 0\n");
  o = kappend(buf, o, CAP, "procs_running 1\n");
  o = kappend(buf, o, CAP, "procs_blocked 0\n");
  buf[o] = '\0';
  *out_len = o;
  return buf;
}

// ---------------------------------------------------------------------------
// /proc/loadavg.
// ---------------------------------------------------------------------------
struct loadavg_ctx {
  uint32_t total;
  uint32_t running;
};

static int count_loadavg_cb(process_t *p, void *arg) {
  struct loadavg_ctx *c = (struct loadavg_ctx *)arg;
  c->total++;

  if (p->is_zombie || p->stopped)
    return 0;

  if (p->task &&
      (p->task->state == TASK_RUNNING || p->task->state == TASK_READY))
    c->running++;

  return 0;
}

static char *gen_loadavg(size_t *out_len) {
  const size_t CAP = 64;
  char *buf = (char *)kmalloc(CAP);
  if (!buf)
    return NULL;

  struct loadavg_ctx c = {0, 0};
  process_for_each(count_loadavg_cb, &c);

  size_t o = 0;
  o = kappend(buf, o, CAP, "0.00 0.00 0.00 ");

  if (c.running == 0)
    buf[o++] = '0';
  else
    o += kfmt_u64(buf + o, CAP - o, c.running);
  buf[o++] = '/';
  if (c.total == 0)
    buf[o++] = '0';
  else
    o += kfmt_u64(buf + o, CAP - o, c.total);

  o = kappend(buf, o, CAP, " 1\n");

  buf[o] = '\0';
  *out_len = o;
  return buf;
}

// ===========================================================================
// /proc/<pid>/*.
// ===========================================================================
struct pid_ctx {
  uint32_t target_pid;
  char *buf;
  size_t cap;
  size_t len;
  int found;
  // task/<tid>/stat: el hilo, visto antes de coger el cerrojo de procesos.
  uint32_t tid;
  char t_state;
  uint64_t t_run, t_user, t_sys;
};

static int gen_pid_stat_cb(process_t *p, void *arg) {
  struct pid_ctx *c = (struct pid_ctx *)arg;
  if (p->pid != c->target_pid)
    return 0;

  char *buf = c->buf;
  size_t cap = c->cap;
  size_t o = 0;

  // VmSize (bytes) y RSS (páginas) agregados por VMA.
  uint64_t vm_size = 0, vm_rss_pages = 0;
  unsigned long vf = vma_readers_lock(p);
  for (vma_t *v = p->vma_list; v; v = v->next)
    vm_size += (v->end - v->start);
  vma_readers_unlock(p, vf);
  vm_rss_pages = process_rss_pages(p);

  // Máscaras de señales ignoradas / capturadas.
  uint64_t sig_ign = 0, sig_catch = 0;
  for (int i = 0; i < SIG_MAX; i++) {
    if (p->sigactions[i].handler == SIG_IGN)
      sig_ign |= (1ULL << i) >> 1; // sigset_t: bit sig-1
    else if (p->sigactions[i].handler != SIG_DFL)
      sig_catch |= (1ULL << i) >> 1;
  }

  int n_threads = p->team_size > 0 ? p->team_size : 1;
  uint64_t sig_pnd = __atomic_load_n(&p->pending_signals, __ATOMIC_ACQUIRE);

  // tty_nr / tpgid: sin ctty, 0 y -1 (formato Linux).
  uint64_t tty_nr = 0;
  int64_t tpgid = -1;

  // ---- 1. pid ----
  o += kfmt_u64(buf + o, cap - o, c->tid ? c->tid : process_user_pid(p, process_current()));
  o = kappend(buf, o, cap, " ");

  // ---- 2. comm ----
  buf[o++] = '(';
  const char *cm = p->comm[0] ? p->comm : p->name; // prctl(PR_SET_NAME)
  size_t nl = strlen(cm);
  if (nl > 15)
    nl = 15;
  for (size_t i = 0; i < nl && o + 2 < cap; i++)
    buf[o++] = cm[i];
  buf[o++] = ')';
  o = kappend(buf, o, cap, " ");

  // ---- 3. state ----
  char st = c->tid ? c->t_state : procfs_state_char(p, NULL);
  buf[o++] = st;
  o = kappend(buf, o, cap, " ");

  // ---- 4. ppid ----
  o += kfmt_u64(buf + o, cap - o, process_gpid_to_user_locked(process_current(), p->ppid));
  o = kappend(buf, o, cap, " ");

  // ---- 5. pgrp ----
  o += kfmt_u64(buf + o, cap - o, process_pgid_user(p, process_current()));
  o = kappend(buf, o, cap, " ");

  // ---- 6. session ----
  o += kfmt_u64(buf + o, cap - o, process_sid_user(p, process_current()));
  o = kappend(buf, o, cap, " ");

  // ---- 7. tty_nr ----
  o += kfmt_u64(buf + o, cap - o, tty_nr);
  o = kappend(buf, o, cap, " ");

  // ---- 8. tpgid (signed) ----
  o += kfmt_i64(buf + o, cap - o, tpgid);
  o = kappend(buf, o, cap, " ");

  // ---- 9. flags ----
  o += kfmt_u64(buf + o, cap - o, 0x400000ULL);
  o = kappend(buf, o, cap, " ");

  // ---- 10-13. minflt cminflt majflt cmajflt ----
  o += kfmt_u64(buf + o, cap - o, p->ru_minflt);
  o = kappend(buf, o, cap, " 0 ");
  o += kfmt_u64(buf + o, cap - o, p->ru_majflt);
  o = kappend(buf, o, cap, " 0 ");

  // ---- 14. utime ----
  uint64_t ut, stm;
  if (c->tid)
    cputime_split(c->t_run, c->t_user, c->t_sys, &ut, &stm);
  else
    process_cpu_times(p, &ut, &stm);
  o += kfmt_u64(buf + o, cap - o, ut / PROC_HZ_NS);
  o = kappend(buf, o, cap, " ");

  // ---- 15. stime ----
  o += kfmt_u64(buf + o, cap - o, stm / PROC_HZ_NS);
  o = kappend(buf, o, cap, " ");

  // ---- 16. cutime ----
  o += kfmt_u64(buf + o, cap - o, p->child_utime / PROC_HZ_NS);
  o = kappend(buf, o, cap, " ");

  // ---- 17. cstime ----
  o += kfmt_u64(buf + o, cap - o, p->child_stime / PROC_HZ_NS);
  o = kappend(buf, o, cap, " ");

  // ---- 18. priority ----
  o += kfmt_i64(buf + o, cap - o, 20 + (int64_t)p->nice_val);
  o = kappend(buf, o, cap, " ");

  // ---- 19. nice ----
  o += kfmt_i64(buf + o, cap - o, (int64_t)p->nice_val);
  o = kappend(buf, o, cap, " ");

  // ---- 20. num_threads ----
  o += kfmt_u64(buf + o, cap - o, (uint64_t)n_threads);
  o = kappend(buf, o, cap, " ");

  // ---- 21. itrealvalue ----
  o = kappend(buf, o, cap, "0 ");

  // ---- 22. starttime ----
  o += kfmt_u64(buf + o, cap - o, p->start_tick / 10);
  o = kappend(buf, o, cap, " ");

  // ---- 23. vsize (bytes) ----
  o += kfmt_u64(buf + o, cap - o, vm_size);
  o = kappend(buf, o, cap, " ");

  // ---- 24. rss (páginas) ----
  o += kfmt_u64(buf + o, cap - o, vm_rss_pages);
  o = kappend(buf, o, cap, " ");

  // ---- 25. rsslim ----
  o += kfmt_u64(buf + o, cap - o, p->rlimits[RLIMIT_RSS].rlim_cur);
  o = kappend(buf, o, cap, " ");

  // ---- 26. startcode ----
  o += kfmt_u64(buf + o, cap - o, p->start_code);
  o = kappend(buf, o, cap, " ");

  // ---- 27. endcode ----
  o += kfmt_u64(buf + o, cap - o, p->end_code);
  o = kappend(buf, o, cap, " ");

  // ---- 28. startstack ----
  o += kfmt_u64(buf + o, cap - o, p->stack_top);
  o = kappend(buf, o, cap, " ");

  // ---- 29. kstkesp ----
  o = kappend(buf, o, cap, "0 ");

  // ---- 30. kstkeip ----
  o = kappend(buf, o, cap, "0 ");

  // ---- 31. signal (pending) ----
  o += kfmt_u64(buf + o, cap - o, sig_pnd >> 1);
  o = kappend(buf, o, cap, " ");

  // ---- 32. blocked ----
  o += kfmt_u64(buf + o, cap - o, (p->task ? p->task->sig_blocked : 0) >> 1);
  o = kappend(buf, o, cap, " ");

  // ---- 33. sigignore ----
  o += kfmt_u64(buf + o, cap - o, sig_ign);
  o = kappend(buf, o, cap, " ");

  // ---- 34. sigcatch ----
  o += kfmt_u64(buf + o, cap - o, sig_catch);
  o = kappend(buf, o, cap, " ");

  // ---- 35. wchan ----
  o = kappend(buf, o, cap, "0 ");

  // ---- 36. nswap ----
  o = kappend(buf, o, cap, "0 ");

  // ---- 37. cnswap ----
  o = kappend(buf, o, cap, "0 ");

  // ---- 38. exit_signal (SIGCHLD = 17) ----
  o = kappend(buf, o, cap, "17 ");

  // ---- 39. processor ----
  o += kfmt_u64(buf + o, cap - o, 0);
  o = kappend(buf, o, cap, " ");

  // ---- 40. rt_priority ----
  o = kappend(buf, o, cap, "0 ");

  // ---- 41. policy (SCHED_OTHER) ----
  o = kappend(buf, o, cap, "0 ");

  // ---- 42. delayacct_blkio_ticks ----
  o = kappend(buf, o, cap, "0 ");

  // ---- 43. guest_time ----
  o = kappend(buf, o, cap, "0 ");

  // ---- 44. cguest_time ----
  o = kappend(buf, o, cap, "0 ");

  // ---- 45. start_data ----
  o += kfmt_u64(buf + o, cap - o, p->start_data);
  o = kappend(buf, o, cap, " ");

  // ---- 46. end_data ----
  o += kfmt_u64(buf + o, cap - o, p->end_data);
  o = kappend(buf, o, cap, " ");

  // ---- 47. start_brk ----
  o += kfmt_u64(buf + o, cap - o, p->heap_start);
  o = kappend(buf, o, cap, " ");

  // ---- 48. arg_start ----
  o += kfmt_u64(buf + o, cap - o, p->arg_start);
  o = kappend(buf, o, cap, " ");

  // ---- 49. arg_end ----
  o += kfmt_u64(buf + o, cap - o, p->arg_end);
  o = kappend(buf, o, cap, " ");

  // ---- 50. env_start ----
  o += kfmt_u64(buf + o, cap - o, p->env_start);
  o = kappend(buf, o, cap, " ");

  // ---- 51. env_end ----
  o += kfmt_u64(buf + o, cap - o, p->env_end);
  o = kappend(buf, o, cap, " ");

  // ---- 52. exit_code (low 8 bits si es zombie) ----
  o += kfmt_u64(buf + o, cap - o,
                (uint64_t)(p->is_zombie ? (p->exit_code & 0xff) : 0));

  buf[o++] = '\n';
  buf[o] = '\0';

  c->len = o;
  c->found = 1;
  return 1;
}

// ---------------------------------------------------------------------------
// [2.1] /proc/vmstat — vmstat(8) lo lee junto con /proc/stat y /proc/meminfo.
// Sin él: "vmstat: Unable to create vmstat structure".
//
// Solo rellenamos con valores reales lo que podemos sacar de PMM y swap.
// El resto a 0. vmstat no se queja si las claves existen.
// ---------------------------------------------------------------------------
static char *gen_vmstat(size_t *out_len) {
  const size_t CAP = 8 * 1024;
  char *buf = (char *)kmalloc(CAP);
  if (!buf)
    return NULL;

  uint64_t free_pages = pmm_free_pages_count();
  uint64_t total_pages = pmm_total_usable_pages();
  uint64_t used_pages =
      (total_pages > free_pages) ? (total_pages - free_pages) : 0;

  size_t o = 0;
#define VM(key, val)                                                           \
  do {                                                                         \
    o = kappend(buf, o, CAP, key " ");                                         \
    o += kfmt_u64(buf + o, CAP - o, (val));                                    \
    buf[o++] = '\n';                                                           \
  } while (0)

  // --- Zonas / free lists ---
  VM("nr_free_pages", free_pages);
  { // cache de bloques (ext2/fat): aciertos/fallos, para medir lecturas del medio
    struct bc_stats bs;
    bc_get_stats(&bs);
    VM("aurora_bcache_hits", bs.hits);
    VM("aurora_bcache_misses", bs.misses);
    VM("aurora_bcache_evictions", bs.evictions);
    VM("aurora_bcache_bufs", bs.bufs);
    VM("aurora_bcache_dirty", bs.dirty);
  }
  VM("nr_zone_inactive_anon", 0);
  VM("nr_zone_active_anon", 0);
  VM("nr_zone_inactive_file", 0);
  VM("nr_zone_active_file", 0);
  VM("nr_zone_unevictable", 0);
  VM("nr_zone_write_pending", 0);
  VM("nr_mlock", 0);
  VM("nr_page_table_pages", 0);
  VM("nr_kernel_stack", 0);
  VM("nr_bounce", 0);
  VM("nr_zspages", 0);
  VM("nr_free_cma", 0);

  // --- NUMA (mononodo ficticio) ---
  VM("numa_hit", total_pages);
  VM("numa_miss", 0);
  VM("numa_foreign", 0);
  VM("numa_interleave", 0);
  VM("numa_local", total_pages);
  VM("numa_other", 0);

  // --- LRU / slab ---
  VM("nr_inactive_anon", 0);
  VM("nr_active_anon", 0);
  VM("nr_inactive_file", 0);
  VM("nr_active_file", 0);
  VM("nr_unevictable", 0);
  VM("nr_slab_reclaimable", 0);
  VM("nr_slab_unreclaimable", 0);
  VM("nr_isolated_anon", 0);
  VM("nr_isolated_file", 0);

  // --- Working set / anon / file pages ---
  VM("workingset_nodes", 0);
  VM("workingset_refault", 0);
  VM("workingset_activate", 0);
  VM("workingset_restore", 0);
  VM("workingset_nodereclaim", 0);
  VM("nr_anon_pages", 0);
  VM("nr_mapped", 0);
  VM("nr_file_pages", 0);
  VM("nr_dirty", 0);
  VM("nr_writeback", 0);
  VM("nr_writeback_temp", 0);
  VM("nr_shmem", 0);
  VM("nr_shmem_hugepages", 0);
  VM("nr_shmem_pmdmapped", 0);
  VM("nr_file_hugepages", 0);
  VM("nr_file_pmdmapped", 0);
  VM("nr_anon_transparent_hugepages", 0);

  // --- Reclaim / scan ---
  VM("nr_vmscan_write", 0);
  VM("nr_vmscan_immediate_reclaim", 0);
  VM("nr_dirtied", 0);
  VM("nr_written", 0);
  VM("nr_kernel_misc_reclaimable", 0);
  VM("nr_foll_pin_acquired", 0);
  VM("nr_foll_pin_released", 0);

  // --- Page in/out, swap ---
  VM("pgpgin", 0);
  VM("pgpgout", 0);
  VM("pswpin", 0);
  VM("pswpout", 0);

  // --- Alloc / free paths (per zone) ---
  VM("pgalloc_dma", 0);
  VM("pgalloc_dma32", 0);
  VM("pgalloc_normal", total_pages);
  VM("pgalloc_movable", 0);
  VM("allocstall_dma", 0);
  VM("allocstall_dma32", 0);
  VM("allocstall_normal", 0);
  VM("allocstall_movable", 0);
  VM("pgskip_dma", 0);
  VM("pgskip_dma32", 0);
  VM("pgskip_normal", 0);
  VM("pgskip_movable", 0);
  VM("pgfree", total_pages);
  VM("pgactivate", 0);
  VM("pgdeactivate", 0);
  VM("pglazyfree", 0);
  VM("pglazyfreed", 0);
  VM("pgrefill", 0);
  VM("pgreuse", 0);
  VM("pgsteal_kswapd", 0);
  VM("pgsteal_direct", 0);
  VM("pgscan_kswapd", 0);
  VM("pgscan_direct", 0);
  VM("pgscan_direct_throttle", 0);
  VM("pgscan_anon", 0);
  VM("pgscan_file", 0);
  VM("pgsteal_anon", 0);
  VM("pgsteal_file", 0);

  // --- Kswapd / reclaim events ---
  VM("zone_reclaim_failed", 0);
  VM("pginodesteal", 0);
  VM("slabs_scanned", 0);
  VM("kswapd_inodesteal", 0);
  VM("kswapd_low_wmark_hit_quickly", 0);
  VM("kswapd_high_wmark_hit_quickly", 0);
  VM("pageoutrun", 0);
  VM("allocstall", 0);
  VM("pgrotated", 0);

  // --- Debug / admin ---
  VM("drop_pagecache", 0);
  VM("drop_slab", 0);
  VM("oom_kill", 0);

  // --- Faults (los que vmstat muestra como bi/bo y si/so) ---
  VM("pgmajfault", 0);
  VM("pgfault", used_pages); // aproximación: 1 fault por página mapeada

  // --- THP ---
  VM("thp_fault_alloc", 0);
  VM("thp_collapse_alloc", 0);
  VM("thp_collapse_alloc_failed", 0);
  VM("thp_file_alloc", 0);
  VM("thp_file_mapped", 0);
  VM("thp_split_page", 0);
  VM("thp_split_page_failed", 0);
  VM("thp_deferred_split_page", 0);
  VM("thp_split_pmd", 0);
  VM("thp_split_pud", 0);
  VM("thp_zero_page_alloc", 0);
  VM("thp_zero_page_alloc_failed", 0);
  VM("thp_swpout", 0);
  VM("thp_swpout_fallback", 0);

  // --- Balloon (virtio) ---
  VM("balloon_inflate", 0);
  VM("balloon_deflate", 0);

  // --- Swap readahead ---
  VM("swap_ra", 0);
  VM("swap_ra_hit", 0);

  // --- Direct map splits ---
  VM("direct_map_level2_splits", 0);
  VM("direct_map_level3_splits", 0);

  // --- Compact (fragmentación) ---
  VM("compact_migrate_scanned", 0);
  VM("compact_free_scanned", 0);
  VM("compact_isolated", 0);
  VM("compact_stall", 0);
  VM("compact_fail", 0);
  VM("compact_success", 0);

  // --- KSM ---
  VM("ksm_rmap_items", 0);
  VM("ksm_rmap_pages", 0);
  VM("ksm_pages_sharing", 0);
  VM("ksm_pages_unshared", 0);

#undef VM

  buf[o] = '\0';
  *out_len = o;
  return buf;
}

static int gen_pid_status_cb(process_t *p, void *arg) {
  struct pid_ctx *c = (struct pid_ctx *)arg;
  if (p->pid != c->target_pid)
    return 0;

  char *buf = c->buf;
  size_t cap = c->cap;
  size_t o = 0;

  const char *desc = "running";
  char st = procfs_state_char(p, &desc);

  // --- Memoria agregada por VMA ---
  uint64_t vm_size = 0, vm_rss = 0;
  uint64_t vm_data = 0, vm_stk = 0, vm_exe = 0, vm_lib = 0;
  unsigned long vf = vma_readers_lock(p);
  uint64_t *pml4 = p->pml4_phys ? (uint64_t *)phys_to_virt(p->pml4_phys) : NULL;
  for (vma_t *v = p->vma_list; v; v = v->next) {
    uint64_t sz = v->end - v->start;
    vm_size += sz;
    if (pml4) {
      uint64_t present = paging_count_present_in(pml4, v->start, v->end);
      vm_rss += present * PAGE_SIZE;
    }
    switch (v->type) {
    case VMA_STACK:
      vm_stk += sz;
      break;
    case VMA_ELF:
      vm_exe += sz;
      break;
    case VMA_FILE:
      vm_lib += sz;
      break;
    default:
      vm_data += sz;
      break;
    }
  }
  vma_readers_unlock(p, vf);

  int fds_open = 0;
  for (int i = 0; i < MAX_PROCESS_FDS; i++)
    if (p->fds[i])
      fds_open++;

  uint64_t sig_pnd = __atomic_load_n(&p->pending_signals, __ATOMIC_ACQUIRE);
  // Mascara del hilo principal (la de cada hilo iria en /proc/<pid>/task).
  uint64_t sig_blk = p->task ? p->task->sig_blocked : 0;

  uint64_t cpu_mask = 0;
  for (int i = 0; i < MAX_CPUS; i++)
    cpu_mask |= (1ULL << i);

  // ===== Name / Umask =====
  o = kappend(buf, o, cap, "Name:\t");
  o = kappend(buf, o, cap, p->comm[0] ? p->comm : p->name);
  buf[o++] = '\n';

  o = kappend(buf, o, cap, "Umask:\t");
  {
    char tmp[8];
    tmp[0] = '0';
    tmp[1] = '0' + ((process_umask(p) >> 6) & 7);
    tmp[2] = '0' + ((process_umask(p) >> 3) & 7);
    tmp[3] = '0' + (process_umask(p) & 7);
    tmp[4] = '\0';
    o = kappend(buf, o, cap, tmp);
    buf[o++] = '\n';
  }

  // ===== State =====
  o = kappend(buf, o, cap, "State:\t");
  buf[o++] = st;
  o = kappend(buf, o, cap, " (");
  o = kappend(buf, o, cap, desc);
  o = kappend(buf, o, cap, ")\n");

  // Los numeros son los del espacio de PID de quien lee (en el inicial, los globales).
  process_t *viewer = process_current();
  o = kappend(buf, o, cap, "Tgid:\t");
  o += kfmt_u64(buf + o, cap - o, process_user_pid(p, viewer));
  buf[o++] = '\n';

  o = kappend(buf, o, cap, "Pid:\t");
  o += kfmt_u64(buf + o, cap - o, process_user_pid(p, viewer));
  buf[o++] = '\n';

  o = kappend(buf, o, cap, "PPid:\t");
  o += kfmt_u64(buf + o, cap - o, process_gpid_to_user_locked(viewer, p->ppid));
  buf[o++] = '\n';

  o = kappend(buf, o, cap, "TracerPid:\t0\n");

  // ===== Uid / Gid =====
  o = kappend(buf, o, cap, "Uid:\t");
  o += kfmt_u64(buf + o, cap - o, cur_uid_view(process_current(), p->uid));
  buf[o++] = '\t';
  o += kfmt_u64(buf + o, cap - o, cur_uid_view(process_current(), p->euid));
  buf[o++] = '\t';
  o += kfmt_u64(buf + o, cap - o, cur_uid_view(process_current(), p->suid));
  buf[o++] = '\t';
  o += kfmt_u64(buf + o, cap - o, cur_uid_view(process_current(), p->fsuid));
  buf[o++] = '\n';

  o = kappend(buf, o, cap, "Gid:\t");
  o += kfmt_u64(buf + o, cap - o, cur_gid_view(process_current(), p->gid));
  buf[o++] = '\t';
  o += kfmt_u64(buf + o, cap - o, cur_gid_view(process_current(), p->egid));
  buf[o++] = '\t';
  o += kfmt_u64(buf + o, cap - o, cur_gid_view(process_current(), p->sgid));
  buf[o++] = '\t';
  o += kfmt_u64(buf + o, cap - o, cur_gid_view(process_current(), p->fsgid));
  buf[o++] = '\n';

  // ===== FDSize =====
  o = kappend(buf, o, cap, "FDSize:\t");
  o += kfmt_u64(buf + o, cap - o, fds_open);
  buf[o++] = '\n';

  // ===== Groups =====
  o = kappend(buf, o, cap, "Groups:\t");
  for (int i = 0; i < p->ngroups && i < NGROUPS_MAX; i++) {
    o += kfmt_u64(buf + o, cap - o, p->groups[i]);
    if (i + 1 < p->ngroups)
      buf[o++] = ' ';
  }
  buf[o++] = '\n';

  o = kappend(buf, o, cap, "NoNewPrivs:\t");
  buf[o++] = (char)('0' + (p->no_new_privs ? 1 : 0));
  buf[o++] = '\n';
  o = kappend(buf, o, cap, "Seccomp:\t");
  buf[o++] = (char)('0' + p->seccomp_mode);
  buf[o++] = '\n';

  {
    static const char *const kn[5] = {"CapInh:\t", "CapPrm:\t", "CapEff:\t",
                                      "CapBnd:\t", "CapAmb:\t"};
    uint64_t kv[5] = {p->cap_inh, p->cap_prm, p->cap_eff, p->cap_bnd,
                      p->cap_amb};
    for (int ci = 0; ci < 5; ci++) {
      o = kappend(buf, o, cap, kn[ci]);
      for (int sh = 60; sh >= 0; sh -= 4)
        buf[o++] = "0123456789abcdef"[(kv[ci] >> sh) & 0xf];
      buf[o++] = '\n';
    }
  }

  // ===== Memoria =====
#define KB_LINE(key, bytes)                                                    \
  do {                                                                         \
    o = kappend(buf, o, cap, key);                                             \
    o += kfmt_u64(buf + o, cap - o, (uint64_t)((bytes) / 1024));               \
    o = kappend(buf, o, cap, " kB\n");                                         \
  } while (0)

  KB_LINE("VmPeak:\t", vm_size);
  KB_LINE("VmSize:\t", vm_size);
  o = kappend(buf, o, cap, "VmLck:\t0 kB\n");
  o = kappend(buf, o, cap, "VmPin:\t0 kB\n");
  KB_LINE("VmHWM:\t", vm_rss);
  KB_LINE("VmRSS:\t", vm_rss);
  KB_LINE("RssAnon:\t", vm_data);
  KB_LINE("RssFile:\t", vm_lib);
  o = kappend(buf, o, cap, "RssShmem:\t0 kB\n");
  KB_LINE("VmData:\t", vm_data);
  KB_LINE("VmStk:\t", vm_stk);
  KB_LINE("VmExe:\t", vm_exe);
  KB_LINE("VmLib:\t", vm_lib);
  o = kappend(buf, o, cap, "VmPTE:\t0 kB\n");
  o = kappend(buf, o, cap, "VmSwap:\t0 kB\n");
#undef KB_LINE

  // ===== Threads =====
  o = kappend(buf, o, cap, "Threads:\t");
  o += kfmt_u64(buf + o, cap - o, p->team_size > 0 ? (uint64_t)p->team_size : 1);
  o = kappend(buf, o, cap, "\n");

  // ===== Señales =====
  int n_pnd = 0;
  for (uint64_t m = sig_pnd; m; m >>= 1)
    n_pnd += (int)(m & 1);

  o = kappend(buf, o, cap, "SigQ:\t");
  o += kfmt_u64(buf + o, cap - o, (uint64_t)n_pnd);
  buf[o++] = '/';
  o += kfmt_u64(buf + o, cap - o, 1024);
  buf[o++] = '\n';

#define MASK_LINE(key, val)                                                    \
  do {                                                                         \
    o = kappend(buf, o, cap, key);                                             \
    o += kfmt_hex_min(buf + o, cap - o, (val), 16);                            \
    buf[o++] = '\n';                                                           \
  } while (0)

  // Formato sigset_t de Linux (bit sig-1); internamente es bit sig.
  MASK_LINE("SigPnd:\t", sig_pnd >> 1);
  MASK_LINE("ShdPnd:\t", 0);
  MASK_LINE("SigBlk:\t", sig_blk >> 1);
  MASK_LINE("SigIgn:\t", 0);
  MASK_LINE("SigCgt:\t", 0);
#undef MASK_LINE

  // ===== Cpus_allowed =====
  o = kappend(buf, o, cap, "Cpus_allowed:\t");
  o += kfmt_hex_min(buf + o, cap - o, cpu_mask, 1);
  buf[o++] = '\n';

  o = kappend(buf, o, cap, "Cpus_allowed_list:\t");
  {
    int hi = 0;
    for (int i = 0; i < MAX_CPUS; i++)
      if (cpu_mask & (1ULL << i))
        hi = i;
    o += kfmt_u64(buf + o, cap - o, 0);
    if (hi > 0) {
      buf[o++] = '-';
      o += kfmt_u64(buf + o, cap - o, (uint64_t)hi);
    }
    buf[o++] = '\n';
  }

  o = kappend(buf, o, cap, "Mems_allowed:\t00000001\n");
  o = kappend(buf, o, cap, "Mems_allowed_list:\t0\n");

  o = kappend(buf, o, cap, "voluntary_ctxt_switches:\t");
  o += kfmt_u64(buf + o, cap - o, p->ru_nvcsw);
  o = kappend(buf, o, cap, "\nnonvoluntary_ctxt_switches:\t");
  o += kfmt_u64(buf + o, cap - o, p->ru_nivcsw);
  o = kappend(buf, o, cap, "\n");

  c->len = o;
  c->found = 1;
  return 1;
}

// ---------------------------------------------------------------------------
// [2.3] /proc/<pid>/cgroup — contenido mínimo v2. pgrep, ps, systemd-tmpfiles
// y otros lo leen. En Linux v2 es "0::<path>\n". Aquí:
//   0::/\n
// ---------------------------------------------------------------------------
static int gen_pid_cgroup_cb(process_t *p, void *arg) {
  struct pid_ctx *c = (struct pid_ctx *)arg;
  if (p->pid != c->target_pid)
    return 0;
  size_t o = kappend(c->buf, 0, c->cap, "0::/\n");
  c->len = o;
  c->found = 1;
  return 1;
}

// [FIX] p->argv es un array, nunca es NULL. El check va sobre argv[0].
static int gen_pid_cmdline_cb(process_t *p, void *arg) {
  struct pid_ctx *c = (struct pid_ctx *)arg;
  if (p->pid != c->target_pid)
    return 0;

  char *buf = c->buf;
  size_t cap = c->cap;
  size_t o = 0;

  if (p->argc > 0 && p->argv[0]) {
    for (int i = 0; i < p->argc && i < PROCESS_ARGV_MAX; i++) {
      if (!p->argv[i])
        break;
      size_t n = strlen(p->argv[i]);
      if (o + n + 1 > cap)
        n = (o + 1 < cap) ? (cap - o - 1) : 0;
      memcpy(buf + o, p->argv[i], n);
      o += n;
      buf[o++] = '\0';
    }
  } else {
    size_t n = strlen(p->name);
    if (n + 1 > cap)
      n = cap - 1;
    memcpy(buf, p->name, n);
    buf[n] = '\0';
    o = n + 1;
  }

  c->len = o;
  c->found = 1;
  return 1;
}

static int gen_pid_comm_cb(process_t *p, void *arg) {
  struct pid_ctx *c = (struct pid_ctx *)arg;
  if (p->pid != c->target_pid)
    return 0;

  const char *nm = p->comm[0] ? p->comm : p->name; // prctl(PR_SET_NAME)
  size_t n = strlen(nm);
  if (n > 15)
    n = 15;
  if (n + 1 > c->cap)
    n = c->cap - 1;
  memcpy(c->buf, nm, n);
  c->buf[n] = '\n';
  c->len = n + 1;
  c->found = 1;
  return 1;
}

static int gen_pid_statm_cb(process_t *p, void *arg) {
  struct pid_ctx *c = (struct pid_ctx *)arg;
  if (p->pid != c->target_pid)
    return 0;

  // tamano residente compartido codigo lib datos sucio, en paginas.
  uint64_t size = 0, rss = 0, text = 0, data = 0, shared = 0;
  unsigned long vf = vma_readers_lock(p);
  uint64_t *pml4 = p->pml4_phys ? (uint64_t *)phys_to_virt(p->pml4_phys) : NULL;
  for (vma_t *v = p->vma_list; v; v = v->next) {
    uint64_t n = (v->end - v->start) / PAGE_SIZE;
    uint64_t in = pml4 ? paging_count_present_in(pml4, v->start, v->end) : 0;
    size += n;
    rss += in;
    if (v->type == VMA_ELF)
      text += n;
    else if (v->type == VMA_FILE)
      shared += in;
    else
      data += n;
  }
  vma_readers_unlock(p, vf);

  size_t o = 0;
  const uint64_t f[7] = {size, rss, shared, text, 0, data, 0};
  for (int i = 0; i < 7; i++) {
    o += kfmt_u64(c->buf + o, c->cap - o, f[i]);
    c->buf[o++] = i < 6 ? ' ' : '\n';
  }
  c->buf[o] = '\0';
  c->len = o;
  c->found = 1;
  return 1;
}

// /proc/<pid>/io con los nombres de Linux; solo se cuenta lo que llega al disco.
static int gen_pid_io_cb(process_t *p, void *arg) {
  struct pid_ctx *c = (struct pid_ctx *)arg;
  if (p->pid != c->target_pid)
    return 0;
  uint64_t r = __atomic_load_n(&p->io_rbytes, __ATOMIC_RELAXED);
  uint64_t w = __atomic_load_n(&p->io_wbytes, __ATOMIC_RELAXED);
  static const char *const k[7] = {"rchar: ", "wchar: ", "syscr: ", "syscw: ",
                                   "read_bytes: ", "write_bytes: ",
                                   "cancelled_write_bytes: "};
  const uint64_t v[7] = {r, w, 0, 0, r, w, 0};
  size_t o = 0;
  for (int i = 0; i < 7; i++) {
    o = kappend(c->buf, o, c->cap, k[i]);
    o += kfmt_u64(c->buf + o, c->cap - o, v[i]);
    c->buf[o++] = '\n';
  }
  c->buf[o] = '\0';
  c->len = o;
  c->found = 1;
  return 1;
}

static char *gen_pid_file_cap(uint32_t pid, size_t *out_len, process_iter_cb_t cb, size_t cap) {
  char *buf = (char *)kmalloc(cap);
  if (!buf)
    return NULL;
  struct pid_ctx c = {.target_pid = pid, .buf = buf, .cap = cap};
  process_for_each(cb, &c);
  if (!c.found) {
    kfree(buf);
    return NULL;
  }
  *out_len = c.len;
  // Un maps/smaps grande (Firefox: miles de VMAs) se ajusta a lo usado: el nodo
  // guarda el buffer hasta cerrarse.
  if (cap > 8192 && c.len + 1 < cap) {
    char *nb = (char *)krealloc(buf, c.len + 1);
    if (nb)
      buf = nb;
  }
  return buf;
}

static char *gen_task_stat(uint32_t pid, uint32_t tid, size_t *out_len) {
  char *buf = (char *)kmalloc(4096);
  if (!buf)
    return NULL;
  struct pid_ctx c = {.target_pid = pid, .buf = buf, .cap = 4096};
  task_t *t = NULL;
  if (tid == pid) { // el hilo principal
    process_t *p = process_find_by_pid(pid);
    t = p ? p->task : NULL;
    if (t)
      task_get(t);
  } else {
    t = sched_find_tid_get(tid);
  }
  if (t) {
    c.tid = tid;
    c.t_state = t->state == TASK_BLOCKED ? 'S' : 'R';
    c.t_run = __atomic_load_n(&t->run_ns, __ATOMIC_RELAXED);
    c.t_user = t->tick_user;
    c.t_sys = t->tick_sys;
    task_put(t);
  }
  process_for_each(gen_pid_stat_cb, &c);
  if (!c.found) {
    kfree(buf);
    return NULL;
  }
  *out_len = c.len;
  return buf;
}
static char *gen_pid_file(uint32_t pid, size_t *out_len, process_iter_cb_t cb) {
  return gen_pid_file_cap(pid, out_len, cb, 4096);
}

// ===========================================================================
// [FIX] /proc/bus/pci/devices — enumeración clásica de dispositivos PCI.
//
// Formato Linux:
//   <devfn:04x>\t<vendor:04x><device:04x>\t<irq:x>\t<BAR0>..<ROM>
// donde devfn = (bus << 8) | (slot << 3) | func.
// ===========================================================================
static char *gen_proc_bus_pci_devices(size_t *out_len) {
  const size_t CAP = 4096;
  char *buf = (char *)kmalloc(CAP);
  if (!buf)
    return NULL;
  static const char HEX[] = "0123456789abcdef";
  size_t o = 0;

  int n = sysfs_pci_count();
  for (int i = 0; i < n; i++) {
    const struct sysfs_pci_info *d = sysfs_pci_get(i);
    if (!d)
      continue;
    if (o + 64 > CAP)
      break;

    uint32_t devfn = ((uint32_t)d->bus << 8) | ((uint32_t)d->slot << 3) |
                     (uint32_t)(d->func & 0x7);

    // devfn: 4 hex
    buf[o++] = HEX[(devfn >> 12) & 0xF];
    buf[o++] = HEX[(devfn >> 8) & 0xF];
    buf[o++] = HEX[(devfn >> 4) & 0xF];
    buf[o++] = HEX[devfn & 0xF];
    buf[o++] = '\t';

    // vendor + device: 8 hex
    buf[o++] = HEX[(d->vendor >> 12) & 0xF];
    buf[o++] = HEX[(d->vendor >> 8) & 0xF];
    buf[o++] = HEX[(d->vendor >> 4) & 0xF];
    buf[o++] = HEX[d->vendor & 0xF];
    buf[o++] = HEX[(d->device >> 12) & 0xF];
    buf[o++] = HEX[(d->device >> 8) & 0xF];
    buf[o++] = HEX[(d->device >> 4) & 0xF];
    buf[o++] = HEX[d->device & 0xF];
    buf[o++] = '\t';

    // IRQ: no lo tenemos por dispositivo, ponemos 0
    buf[o++] = '0';

    // 7 BARs a 0
    for (int b = 0; b < 7; b++) {
      buf[o++] = '\t';
      buf[o++] = '0';
    }
    buf[o++] = '\n';
  }
  buf[o] = '\0';
  *out_len = o;
  return buf;
}

// ---------------------------------------------------------------------------
// /proc/swaps
// ---------------------------------------------------------------------------
struct swaps_ctx {
  char *buf;
  size_t len;
  size_t cap;
};

static void swaps_line_cb(const char *devname, uint64_t total_kb,
                          uint64_t used_kb, uint64_t free_kb, void *arg) {
  (void)free_kb;
  struct swaps_ctx *c = (struct swaps_ctx *)arg;
  char fname[64];
  int fn = 0;
  const char *pfx = "/dev/";
  while (*pfx && fn < 60)
    fname[fn++] = *pfx++;
  const char *d = devname;
  while (*d && fn < 60)
    fname[fn++] = *d++;
  fname[fn] = '\0';

  c->len = kappend(c->buf, c->len, c->cap, fname);
  while (c->len < 40)
    c->buf[c->len++] = ' ';
  c->len = kappend(c->buf, c->len, c->cap, "partition");
  while (c->len < 56)
    c->buf[c->len++] = ' ';
  c->len += kfmt_u64(c->buf + c->len, c->cap - c->len, total_kb);
  while (c->len < 64)
    c->buf[c->len++] = ' ';
  c->len += kfmt_u64(c->buf + c->len, c->cap - c->len, used_kb);
  while (c->len < 72)
    c->buf[c->len++] = ' ';
  c->len = kappend(c->buf, c->len, c->cap, "-2\n");
  c->buf[c->len] = '\0';
}

static char *gen_swaps(size_t *out_len) {
  const size_t CAP = 1024;
  char *buf = (char *)kmalloc(CAP);
  if (!buf)
    return NULL;
  buf[0] = '\0';
  struct swaps_ctx c = {.buf = buf, .len = 0, .cap = CAP};
  c.len = kappend(buf, c.len, CAP,
                  "Filename\t\t\t\tType\t\tSize\tUsed\tPriority\n");
  swap_for_each(swaps_line_cb, &c);
  *out_len = c.len;
  return buf;
}

// ---------------------------------------------------------------------------
// [FIX] /proc/partitions — lista de block devices.
// Formato Linux: "major minor  #blocks  name\n" con cabecera.
//
//   major minor  #blocks  name
//
//      8     0      65536 sda
//      8     1      16384 sda1
//      8     2      16384 sda2
//      8     3      31727 sda3
//
// Lo usan blkid (scan mode), mount, df, fdisk, parted, ...
// major=8 para todos los discos (SCSI/SATA en Linux). minor=índice.
// ---------------------------------------------------------------------------
static char *gen_partitions(size_t *out_len) {
  const size_t CAP = 4096;
  char *buf = (char *)kmalloc(CAP);
  if (!buf)
    return NULL;

  size_t o = 0;
  o = kappend(buf, o, CAP, "major minor  #blocks  name\n\n");

  int n = blk_count();
  for (int i = 0; i < n; i++) {
    block_device_t *b = blk_get_by_index(i);
    if (!b)
      continue;

    uint64_t size_kb = (b->num_sectors * (uint64_t)b->sector_size) / 1024;

    o = kappend(buf, o, CAP, "   8 ");
    // minor en formato de 5 chars (como Linux, no alineado estrictamente)
    if (i < 10) {
      buf[o++] = ' ';
      buf[o++] = (char)('0' + i);
    } else if (i < 100) {
      buf[o++] = (char)('0' + (i / 10));
      buf[o++] = (char)('0' + (i % 10));
    } else {
      buf[o++] = (char)('0' + (i / 100));
      buf[o++] = (char)('0' + ((i / 10) % 10));
      buf[o++] = (char)('0' + (i % 10));
    }
    o = kappend(buf, o, CAP, "   ");
    o += kfmt_u64(buf + o, CAP - o, size_kb);
    o = kappend(buf, o, CAP, " ");
    o = kappend(buf, o, CAP, b->name);
    o = kappend(buf, o, CAP, "\n");

    if (o + 64 > CAP)
      break;
  }
  buf[o] = '\0';
  *out_len = o;
  return buf;
}

// /proc/diskstats, formato de Linux (iostat, vmstat -d, Monitor de Aurora):
//   major minor nombre lecturas - sectores ms escrituras - sectores ms - ms ms
static char *gen_diskstats(size_t *out_len) {
  const size_t CAP = 8192;
  char *buf = (char *)kmalloc(CAP);
  if (!buf)
    return NULL;
  size_t o = 0;
  int n = blk_count();
  for (int i = 0; i < n && o + 256 < CAP; i++) {
    block_device_t *b = blk_get_by_index(i);
    if (!b)
      continue;
    uint64_t rms = b->st_ns[0] / 1000000, wms = b->st_ns[1] / 1000000;
    const uint64_t a[2] = {8, (uint64_t)i};
    const uint64_t v[11] = {b->st_ios[0], 0, b->st_bytes[0] / 512, rms,
                            b->st_ios[1], 0, b->st_bytes[1] / 512, wms,
                            0, rms + wms, rms + wms};
    for (int k = 0; k < 2; k++) {
      buf[o++] = ' ';
      o += kfmt_u64(buf + o, CAP - o, a[k]);
    }
    buf[o++] = ' ';
    o = kappend(buf, o, CAP, b->name);
    for (int k = 0; k < 11; k++) {
      buf[o++] = ' ';
      o += kfmt_u64(buf + o, CAP - o, v[k]);
    }
    buf[o++] = '\n';
  }
  buf[o] = '\0';
  *out_len = o;
  return buf;
}

// ---------------------------------------------------------------------------
// [FIX D] /proc/<pid>/maps — formato Linux:
//   00400000-00606000 r-xp 00000000 08:01 1234  /apps/init
//   00007ffff0000000-00007ffff0004000 rw-p 00000000 00:00 0  [stack]
//
// pmap, gdb y otros parsean esto. Los campos van separados por espacios
// (Linux usa uno o varios, da igual).
//
// Tipos de VMA (pf.h):
//   VMA_ANON=0, VMA_STACK=1, VMA_ELF=2, VMA_FILE=3
// ---------------------------------------------------------------------------
static int gen_pid_maps_cb(process_t *p, void *arg) {
  struct pid_ctx *c = (struct pid_ctx *)arg;
  if (p->pid != c->target_pid)
    return 0;

  char *buf = c->buf;
  size_t cap = c->cap;
  size_t o = 0;

  unsigned long vf = vma_readers_lock(p);
  for (vma_t *v = p->vma_list; v; v = v->next) {
    if (o + 320 >= cap)
      break;

    // start-end
    o += kfmt_hex_min(buf + o, cap - o, v->start, 8);
    buf[o++] = '-';
    o += kfmt_hex_min(buf + o, cap - o, v->end, 8);
    buf[o++] = ' ';

    // perms
    buf[o++] = (v->flags & PTE_USER) ? 'r' : '-';
    buf[o++] = (v->flags & PTE_WRITABLE) ? 'w' : '-';
    buf[o++] = (v->flags & PTE_NX) ? '-' : 'x';
    buf[o++] = ((v->type == VMA_SHARED && !(v->pad & VMA_F_PRIVRO)) || v->type == VMA_DEV) ? 's' : 'p';
    buf[o++] = ' ';

    // offset dentro del fichero
    uint64_t off = (v->type == VMA_FILE || v->type == VMA_DEV) ? v->file_offset : 0;
    o += kfmt_hex_min(buf + o, cap - o, off, 8);
    buf[o++] = ' ';

    // [2.4] dev + inode vienen del file_node del VMA.
    uint64_t dev = 0;
    uint64_t ino = 0;
    if (v->file_node) {
      dev = fs_dev_id(vfs_node_sb(v->file_node));
      ino = v->file_node->inode;
    }
    o = kappend(buf, o, cap, "0:");
    o += kfmt_u64(buf + o, cap - o, dev);
    buf[o++] = ' ';
    o += kfmt_u64(buf + o, cap - o, ino);

    // path
    const char *path = NULL;
    if (v->type == VMA_STACK) {
      path = "[stack]";
    } else if (v->type == VMA_ELF) {
      if (v->file_node && v->file_node->name[0])
        path = v->file_node->name;
      else if (p->exe_path[0])
        path = p->exe_path;
      else
        path = p->name;
    } else if (v->type == VMA_FILE) {
      path =
          (v->file_node && v->file_node->name[0]) ? v->file_node->name : NULL;
    } else if (v->type == VMA_ANON) {
      path = "[anon]";
    }

    if (path && path[0]) {
      buf[o++] = ' ';
      o = kappend(buf, o, cap, path);
    }

    buf[o++] = '\n';
  }
  vma_readers_unlock(p, vf);

  c->len = o;
  c->found = 1;
  return 1;
}

// ---------------------------------------------------------------------------
// [FIX D] /proc/<pid>/smaps.
//
// Igual que maps pero con campos extra por VMA. BusyBox pmap solo usa
// Size/Rss/Private_Dirty, el resto puede ir a 0.
//
// Formato Linux: header de VMA igual que maps, luego "Key: %lu kB\n".
// ---------------------------------------------------------------------------
static int gen_pid_smaps_cb(process_t *p, void *arg) {
  struct pid_ctx *c = (struct pid_ctx *)arg;
  if (p->pid != c->target_pid)
    return 0;

  char *buf = c->buf;
  size_t cap = c->cap;
  size_t o = 0;

  unsigned long vf = vma_readers_lock(p);
  uint64_t *pml4 = NULL;
  if (p->pml4_phys)
    pml4 = (uint64_t *)phys_to_virt(p->pml4_phys);
  for (vma_t *v = p->vma_list; v; v = v->next) {
    if (o + 900 >= cap)
      break;

    // --- Header ---
    o += kfmt_hex_min(buf + o, cap - o, v->start, 8);
    buf[o++] = '-';
    o += kfmt_hex_min(buf + o, cap - o, v->end, 8);
    buf[o++] = ' ';
    buf[o++] = (v->flags & PTE_USER) ? 'r' : '-';
    buf[o++] = (v->flags & PTE_WRITABLE) ? 'w' : '-';
    buf[o++] = (v->flags & PTE_NX) ? '-' : 'x';
    buf[o++] = ((v->type == VMA_SHARED && !(v->pad & VMA_F_PRIVRO)) || v->type == VMA_DEV) ? 's' : 'p';
    buf[o++] = ' ';

    uint64_t off = (v->type == VMA_FILE || v->type == VMA_DEV) ? v->file_offset : 0;
    o += kfmt_hex_min(buf + o, cap - o, off, 8);
    buf[o++] = ' ';

    // [2.4] dev + inode del file_node
    uint64_t dev = 0;
    uint64_t ino = 0;
    if (v->file_node) {
      dev = fs_dev_id(vfs_node_sb(v->file_node));
      ino = v->file_node->inode;
    }
    o = kappend(buf, o, cap, "0:");
    o += kfmt_u64(buf + o, cap - o, dev);
    buf[o++] = ' ';
    o += kfmt_u64(buf + o, cap - o, ino);

    const char *path = NULL;
    if (v->type == VMA_STACK)
      path = "[stack]";
    else if (v->type == VMA_ELF) {
      if (v->file_node && v->file_node->name[0])
        path = v->file_node->name;
      else if (p->exe_path[0])
        path = p->exe_path;
      else
        path = p->name;
    } else if (v->type == VMA_FILE) {
      path =
          (v->file_node && v->file_node->name[0]) ? v->file_node->name : NULL;
    } else if (v->type == VMA_ANON)
      path = "[anon]";

    if (path && path[0]) {
      buf[o++] = ' ';
      o = kappend(buf, o, cap, path);
    }
    buf[o++] = '\n';

    // --- Rss ---
    uint64_t pages_present = 0;
    if (pml4)
      pages_present = paging_count_present_in(pml4, v->start, v->end);
    uint64_t size_kb = (v->end - v->start) / 1024;
    uint64_t rss_kb = pages_present * 4;

    char tmp[64];
#define SMAPS_LINE(key, val)                                                   \
  do {                                                                         \
    int _n = 0;                                                                \
    const char *_k = (key);                                                    \
    while (*_k && _n < (int)sizeof(tmp) - 32)                                  \
      tmp[_n++] = *_k++;                                                       \
    for (int _s = _n; _s < 22 && _n < (int)sizeof(tmp) - 16; _s++)             \
      tmp[_n++] = ' ';                                                         \
    _n += kfmt_u64(tmp + _n, sizeof(tmp) - _n, (val));                         \
    tmp[_n++] = ' ';                                                           \
    tmp[_n++] = 'k';                                                           \
    tmp[_n++] = 'B';                                                           \
    tmp[_n++] = '\n';                                                          \
    tmp[_n] = '\0';                                                            \
    o = kappend(buf, o, cap, tmp);                                             \
  } while (0)

    SMAPS_LINE("Size:", size_kb);
    SMAPS_LINE("KernelPageSize:", 4);
    SMAPS_LINE("MMUPageSize:", 4);
    SMAPS_LINE("Rss:", rss_kb);
    SMAPS_LINE("Pss:", rss_kb);
    SMAPS_LINE("Shared_Clean:", 0);
    SMAPS_LINE("Shared_Dirty:", 0);
    SMAPS_LINE("Private_Clean:", 0);
    SMAPS_LINE("Private_Dirty:", rss_kb);
    SMAPS_LINE("Referenced:", rss_kb);
    SMAPS_LINE("Anonymous:", rss_kb);
    SMAPS_LINE("AnonHugePages:", 0);
    SMAPS_LINE("Swap:", 0);
    SMAPS_LINE("Locked:", 0);
#undef SMAPS_LINE

    o = kappend(buf, o, cap, "VmFlags: rd wr mr mw me\n");
  }
  vma_readers_unlock(p, vf);

  c->len = o;
  c->found = 1;
  return 1;
}

// ---------------------------------------------------------------------------
// [FIX] /proc/bus/pci/<bus>/<dev>.<func> — config space (256 bytes).
// libpci (usado por busybox lspci) abre estos ficheros para leer la
// clase, revisión, subsys, etc. Sin ellos, lspci imprime todo a cero.
// ---------------------------------------------------------------------------
static int parse_hex_byte(const char *s, uint8_t *out) {
  uint8_t v = 0;
  for (int i = 0; i < 2; i++) {
    char c = s[i];
    int d;
    if (c >= '0' && c <= '9')
      d = c - '0';
    else if (c >= 'a' && c <= 'f')
      d = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F')
      d = c - 'A' + 10;
    else
      return -1;
    v = (uint8_t)((v << 4) | d);
  }
  *out = v;
  return 0;
}

static char *gen_proc_bus_pci_device_config(uint8_t bus, uint8_t slot,
                                            uint8_t func, size_t *out_len) {
  uint8_t *buf = (uint8_t *)kmalloc(256);
  if (!buf)
    return NULL;
  if (sysfs_pci_read_config(bus, slot, func, buf) != 0) {
    kfree(buf);
    return NULL;
  }
  *out_len = 256;
  return (char *)buf;
}

// readdir de /proc/bus/pci: "devices" + un directorio por bus (solo "00"
// en la práctica).
static int procfs_readdir_bus_pci(uint64_t index, vfs_dirent_t *out) {
  if (index == 0) {
    const char *n = "devices";
    size_t l = strlen(n);
    memcpy(out->name, n, l);
    out->name[l] = '\0';
    out->type = VFS_FILE;
    out->size = 0;
    return 0;
  }
  index--;

  uint8_t seen[256];
  memset(seen, 0, sizeof(seen));
  int n = sysfs_pci_count();
  for (int i = 0; i < n; i++) {
    const struct sysfs_pci_info *d = sysfs_pci_get(i);
    if (d)
      seen[d->bus] = 1;
  }
  int count = 0;
  for (int b = 0; b < 256; b++) {
    if (!seen[b])
      continue;
    if (count == (int)index) {
      static const char hex[] = "0123456789abcdef";
      out->name[0] = hex[(b >> 4) & 0xF];
      out->name[1] = hex[b & 0xF];
      out->name[2] = '\0';
      out->type = VFS_DIRECTORY;
      out->size = 0;
      return 0;
    }
    count++;
  }
  out->name[0] = '\0';
  out->type = 0;
  out->size = 0;
  return 0;
}

// readdir de /proc/bus/pci/<bus>: lista de "XX.Y" (slot.func).
static int procfs_readdir_bus_pci_bus(uint8_t bus, uint64_t index,
                                      vfs_dirent_t *out) {
  uint64_t seen = 0;
  int n = sysfs_pci_count();
  for (int i = 0; i < n; i++) {
    const struct sysfs_pci_info *d = sysfs_pci_get(i);
    if (!d || d->bus != bus)
      continue;
    if (seen == index) {
      static const char hex[] = "0123456789abcdef";
      out->name[0] = hex[(d->slot >> 4) & 0xF];
      out->name[1] = hex[d->slot & 0xF];
      out->name[2] = '.';
      out->name[3] = (char)('0' + (d->func & 0x7));
      out->name[4] = '\0';
      out->type = VFS_FILE;
      out->size = 256;
      return 0;
    }
    seen++;
  }
  out->name[0] = '\0';
  out->type = 0;
  out->size = 0;
  return 0;
}

// ===========================================================================
// Parser de "<digits>"
// ===========================================================================
// En un espacio de PID propio, los numeros de /proc son los de ese espacio.
static uint32_t pfs_user_to_gpid(uint32_t upid) {
  process_t *c = process_current();
  if (!c || pidns_of(c)->level == 0)
    return upid;
  return process_gpid_from_user(c, upid, 0);
}

// [U7.1] PTRACE_MODE_READ de Linux: mismas credenciales o CAP_SYS_PTRACE.
static int pfs_may_read_task(process_t *caller, process_t *tp) {
  return !caller || !tp || cap_raised(caller, CAP_SYS_PTRACE) ||
         (caller->fsuid == tp->uid && caller->fsuid == tp->euid &&
          caller->fsuid == tp->suid && caller->fsgid == tp->gid &&
          caller->fsgid == tp->egid && caller->fsgid == tp->sgid);
}

struct task_root_ctx {
  process_t *caller;
  uint32_t pid;
  void **ns;
  char *root;
  size_t rn;
  int found;
};
// Con process_lock: el proceso no se libera mientras se toma la referencia.
static int task_root_cb(process_t *tp, void *arg) {
  struct task_root_ctx *c = (struct task_root_ctx *)arg;
  if (tp->pid != c->pid || tp->is_zombie)
    return 0;
  if (pfs_may_read_task(c->caller, tp)) {
    int jailed = process_fs_snapshot(tp, NULL, 0, c->root, c->rn);
    if (jailed || tp->mntns != c->caller->mntns) {
      *c->ns = vfs_mntns_get(tp->mntns);
      c->found = 1;
    }
  }
  return 1;
}

int procfs_task_root(const char *rel, void **ns, char *root, size_t rn,
                     size_t *plen) {
  const char *s = rel + (*rel == '/');
  uint32_t pid = 0;
  if (*s < '0' || *s > '9')
    return 0;
  for (; *s >= '0' && *s <= '9'; s++)
    pid = pid * 10 + (uint32_t)(*s - '0');
  if (strncmp(s, "/root", 5) != 0 || (s[5] != '\0' && s[5] != '/'))
    return 0;
  pid = pfs_user_to_gpid(pid);
  process_t *caller = process_current();
  if (!pid || !caller)
    return 0;
  root[0] = '\0';
  struct task_root_ctx c = {caller, pid, ns, root, rn, 0};
  process_for_each(task_root_cb, &c);
  if (!c.found)
    return 0;
  *plen = (size_t)(s + 5 - rel);
  return 1;
}

static int parse_pid(const char *s, uint32_t *out) {
  if (!s || !*s)
    return 0;
  uint32_t v = 0;
  while (*s) {
    if (*s < '0' || *s > '9')
      return 0;
    v = v * 10 + (uint32_t)(*s - '0');
    s++;
  }
  *out = v;
  return 1;
}

// ---------------------------------------------------------------------------
// /proc/mounts.
// ---------------------------------------------------------------------------
struct mounts_ctx {
  char *buf;
  size_t len;
  size_t cap;
};

// Tras pivot_root el arbol viejo queda bajo /oldroot: es ruido para el usuario.
static int mount_hidden(const char *path) {
  return strncmp(path, "/oldroot", 8) == 0 && (path[8] == '\0' || path[8] == '/');
}

static int append_mount_line(const char *path, const char *fs_name, int is_bind,
                             const char *bind_source, void *arg,
                             const struct vfs_mount_desc *d) {
  struct mounts_ctx *mc = (struct mounts_ctx *)arg;
  if (mount_hidden(path))
    return 0;
  const char *opts = (strcmp(fs_name, "tarfs") == 0) ? "ro" : "rw";

  mc->len = kappend(mc->buf, mc->len, mc->cap, d ? d->source : "none");
  mc->len = kappend(mc->buf, mc->len, mc->cap, " ");
  mc->len = kappend(mc->buf, mc->len, mc->cap, path);
  mc->len = kappend(mc->buf, mc->len, mc->cap, " ");
  mc->len = kappend(mc->buf, mc->len, mc->cap, fs_name);
  mc->len = kappend(mc->buf, mc->len, mc->cap, " ");
  mc->len = kappend(mc->buf, mc->len, mc->cap, opts);
  if (d) {
    mc->len = kappend(mc->buf, mc->len, mc->cap, ",");
    mc->len = kappend(mc->buf, mc->len, mc->cap, d->opts);
  }
  mc->len = kappend(mc->buf, mc->len, mc->cap, " 0 0\n");

  if (is_bind && bind_source && bind_source[0]) {
    mc->len = kappend(mc->buf, mc->len, mc->cap, "# bind: ");
    mc->len = kappend(mc->buf, mc->len, mc->cap, path);
    mc->len = kappend(mc->buf, mc->len, mc->cap, " <- ");
    mc->len = kappend(mc->buf, mc->len, mc->cap, bind_source);
    mc->len = kappend(mc->buf, mc->len, mc->cap, "\n");
  }
  return 0;
}

// ---------------------------------------------------------------------------
// /proc/self/mountinfo.
//
// Formato Linux:
//   <id> <parent> <maj:min> <root> <mountpoint> <opts> - <fs> <src> <superopts>
//
// [FIX] libmount construye un árbol con mount_id/parent_id. La raíz del
// árbol DEBE tener id=1 y parent=1. vfs_for_each_mount devuelve los
// mounts en orden arbitrario (por eso antes '/' salía el último y
// libmount descartaba todo). Aquí colectamos primero, emitimos la raíz
// con id=1, y el resto con ids correlativos desde 2 y parent_id=1.
// ---------------------------------------------------------------------------

struct mountinfo_entry {
  char path[VFS_PATH_MAX];
  char fs_name[32];
  uint64_t dev; // [df] maj:min para mountinfo
};

struct mountinfo_collect_ctx {
  struct mountinfo_entry *entries;
  size_t n;
  size_t cap;
};

static int mountinfo_collect_cb(const char *path, const char *fs_name,
                                int is_bind, const char *bind_source,
                                void *arg, const struct vfs_mount_desc *d) {
  (void)d;
  (void)is_bind;
  (void)bind_source;
  struct mountinfo_collect_ctx *c = (struct mountinfo_collect_ctx *)arg;
  if (mount_hidden(path))
    return 0;
  if (c->n >= c->cap)
    return 1;

  size_t pl = strlen(path);
  if (pl >= sizeof(c->entries[c->n].path))
    pl = sizeof(c->entries[c->n].path) - 1;
  memcpy(c->entries[c->n].path, path, pl);
  c->entries[c->n].path[pl] = '\0';

  size_t fl = strlen(fs_name);
  if (fl >= sizeof(c->entries[c->n].fs_name))
    fl = sizeof(c->entries[c->n].fs_name) - 1;
  memcpy(c->entries[c->n].fs_name, fs_name, fl);
  c->entries[c->n].fs_name[fl] = '\0';

  c->n++;
  return 0;
}

// [df] Escribe "0:<minor>" en buf. Usa el device id asignado por
// fs_dev_id: los majors son todos 0 (pseudo device), el minor es lo
// que distingue un FS de otro.
extern uint64_t fs_dev_id(const void *fs);

static size_t kappend_dev(char *buf, size_t len, size_t cap, uint64_t dev) {
  char tmp[24];
  int n = 0;
  if (dev == 0)
    tmp[n++] = '0';
  while (dev > 0) {
    tmp[n++] = (char)('0' + (dev % 10));
    dev /= 10;
  }
  len = kappend(buf, len, cap, "0:");
  while (n > 0 && len + 1 < cap)
    buf[len++] = tmp[--n];
  buf[len] = '\0';
  return len;
}

static char *gen_mountinfo(size_t *out_len) {
  const size_t CAP = 32768;
  char *buf = (char *)kmalloc(CAP);
  if (!buf)
    return NULL;
  buf[0] = '\0';
  size_t len = 0;

#define MAX_MOUNTS 128
  struct mountinfo_entry *entries =
      (struct mountinfo_entry *)kmalloc(MAX_MOUNTS * sizeof(*entries));
  if (!entries) {
    kfree(buf);
    return NULL;
  }
  struct mountinfo_collect_ctx cc = {
      .entries = entries, .n = 0, .cap = MAX_MOUNTS};
  vfs_for_each_mount(mountinfo_collect_cb, &cc);

  // [df] Calcular el device de cada mount FUERA del callback: for_each
  // mantiene g_mounts_lock tomado y vfs_lookup intentaría cogerlo otra
  // vez (deadlock).
  for (size_t i = 0; i < cc.n; i++) {
    vfs_node_t *n = vfs_lookup(entries[i].path);
    entries[i].dev = n ? fs_dev_id(vfs_node_sb(n)) : 31;
    if (n)
      vfs_node_free(n);
  }

  // 1) Buscar la raíz real ("/").
  int root_idx = -1;
  for (size_t i = 0; i < cc.n; i++) {
    if (strcmp(entries[i].path, "/") == 0) {
      root_idx = (int)i;
      break;
    }
  }

  // 2) Emitir la raíz primero con id=1, parent=1.
  if (root_idx >= 0) {
    len = kappend(buf, len, CAP, "1 1 ");
    len = kappend_dev(buf, len, CAP, entries[root_idx].dev);
    len = kappend(buf, len, CAP, " / / rw - ");
    len = kappend(buf, len, CAP, entries[root_idx].fs_name);
    buf[len++] = ' ';
    len = kappend(buf, len, CAP, entries[root_idx].fs_name);
    len = kappend(buf, len, CAP, " rw\n");
  }

  // 3) Emitir el resto con parent_id=1, ids correlativos desde 2.
  int next_id = 2;
  for (size_t i = 0; i < cc.n; i++) {
    if ((int)i == root_idx)
      continue;
    if (len + 200 >= CAP)
      break;

    char tmp[12];
    int tn = 0;
    int v = next_id;
    if (v == 0)
      tmp[tn++] = '0';
    while (v > 0) {
      tmp[tn++] = (char)('0' + (v % 10));
      v /= 10;
    }
    while (tn > 0)
      buf[len++] = tmp[--tn];
    buf[len++] = ' ';
    buf[len++] = '1';
    buf[len++] = ' ';

    // [df] Device real, no 0:32 fijo.
    len = kappend_dev(buf, len, CAP, entries[i].dev);
    len = kappend(buf, len, CAP, " / ");
    len = kappend(buf, len, CAP, entries[i].path);
    len = kappend(buf, len, CAP, " rw - ");
    len = kappend(buf, len, CAP, entries[i].fs_name);
    buf[len++] = ' ';
    len = kappend(buf, len, CAP, entries[i].fs_name);
    len = kappend(buf, len, CAP, " rw\n");

    next_id++;
  }

  kfree(entries);
  *out_len = len;
  return buf;
}

static char *gen_filesystems(size_t *out_len) {
  static const char v[] = "nodev\ttarfs\n"
                          "nodev\tdevfs\n"
                          "nodev\tprocfs\n"
                          "nodev\tsysfs\n"
                          "nodev\ttmpfs\n"
                          "nodev\tfuse\n"
                          "      \tfat32\n";
  size_t n = sizeof(v) - 1;
  char *buf = (char *)kmalloc(n + 1);
  if (!buf)
    return NULL;
  memcpy(buf, v, n);
  buf[n] = '\0';
  *out_len = n;
  return buf;
}

// ---------------------------------------------------------------------------
// /proc/net/dev
//
// Formato Linux:
//   Inter-|   Receive                                                | Transmit
//    face |bytes    packets errs drop fifo frame compressed multicast|bytes
//    packets errs drop fifo colls carrier compressed
//      lo:       0       0    0    0    0     0          0         0        0
//      0    0    0    0     0       0          0
//    eth0:       0       0    0    0    0     0          0         0        0
//    0    0    0    0     0       0          0
//
// ifconfig, ip, ss, sar, y cualquier contador de red lo leen.
// ---------------------------------------------------------------------------
static char *gen_net_dev(size_t *out_len) {
  const size_t CAP = 4096;
  char *buf = (char *)kmalloc(CAP);
  if (!buf)
    return NULL;

  size_t o = 0;
  o = kappend(
      buf, o, CAP,
      "Inter-|   Receive                                                "
      "|  Transmit\n"
      " face |bytes    packets errs drop fifo frame compressed "
      "multicast|bytes    packets errs drop fifo colls carrier "
      "compressed\n");

  int n = netif_count();
  for (int i = 0; i < n && o + 256 < CAP; i++) {
    netif_t *p = netif_get_by_index(i);
    if (!p)
      continue;

    // nombre: %6s alineado a la izquierda con espacios
    int nl = (int)strlen(p->name);
    if (nl > 6)
      nl = 6;
    for (int k = 0; k < 6 - nl; k++)
      buf[o++] = ' ';
    for (int k = 0; k < nl; k++)
      buf[o++] = p->name[k];
    buf[o++] = ':';

    // Fila de contadores: rx_bytes, rx_packets, rx_errors, rx_dropped,
    // 0 (fifo), 0 (frame), 0 (compressed), 0 (multicast), tx_bytes,
    // tx_packets, tx_errors, 0 (drop), 0 (fifo), 0 (colls), 0 (carrier),
    // 0 (compressed). Todos con ancho mínimo.
#define DEV_FIELD(w, v)                                                        \
  do {                                                                         \
    buf[o++] = ' ';                                                            \
    char _tmp[24];                                                             \
    size_t _n = kfmt_u64(_tmp, sizeof(_tmp), (uint64_t)(v));                   \
    int _pad = (int)(w) - (int)_n;                                             \
    for (int _i = 0; _i < _pad; _i++)                                          \
      buf[o++] = ' ';                                                          \
    for (size_t _i = 0; _i < _n; _i++)                                         \
      buf[o++] = _tmp[_i];                                                     \
  } while (0)

    DEV_FIELD(8, p->rx_bytes);
    DEV_FIELD(8, p->rx_packets);
    DEV_FIELD(4, p->rx_errors);
    DEV_FIELD(4, p->rx_dropped);
    DEV_FIELD(4, 0);  // rx fifo
    DEV_FIELD(5, 0);  // rx frame
    DEV_FIELD(10, 0); // rx compressed
    DEV_FIELD(9, 0);  // rx multicast
    DEV_FIELD(8, p->tx_bytes);
    DEV_FIELD(8, p->tx_packets);
    DEV_FIELD(4, p->tx_errors);
    DEV_FIELD(4, 0);  // tx drop
    DEV_FIELD(4, 0);  // tx fifo
    DEV_FIELD(5, 0);  // tx colls
    DEV_FIELD(7, 0);  // tx carrier
    DEV_FIELD(10, 0); // tx compressed
#undef DEV_FIELD

    buf[o++] = '\n';
  }

  buf[o] = '\0';
  *out_len = o;
  return buf;
}

// ---------------------------------------------------------------------------
// /proc/net/route
//
// Formato Linux (hex en little-endian del host, 8 chars):
//   Iface  Destination  Gateway  Flags  RefCnt  Use  Metric  Mask  MTU  Window
//   IRTT eth0   00000000     0202000A 0003   0       0    0       00000000 0 0
//   0
//
//   Flags: RTF_UP=0x0001, RTF_GATEWAY=0x0002
// ---------------------------------------------------------------------------
#define RTF_UP 0x0001
#define RTF_GATEWAY 0x0002

static char *gen_net_route(size_t *out_len) {
  const size_t CAP = 1024;
  char *buf = (char *)kmalloc(CAP);
  if (!buf)
    return NULL;

  size_t o = 0;
  o = kappend(buf, o, CAP,
              "Iface\tDestination\tGateway "
              "\tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n");

  int n = netif_count();
  for (int i = 0; i < n; i++) {
    netif_t *p = netif_get_by_index(i);
    if (!p || p->ip == 0)
      continue;

    // Fila 1: ruta de red (destino = ip & netmask, sin gateway).
    uint32_t net_addr = p->ip & p->netmask;
    uint32_t be_dest = __builtin_bswap32(net_addr);
    uint32_t be_mask = __builtin_bswap32(p->netmask);

    char line[128];
    int ln = 0;
    const char *nm = p->name;
    while (*nm && ln < 20)
      line[ln++] = *nm++;
    line[ln++] = '\t';
    static const char hex[] = "0123456789ABCDEF";
    for (int s = 28; s >= 0; s -= 4)
      line[ln++] = hex[(be_dest >> s) & 0xF];
    line[ln++] = '\t';
    // Gateway en 0 si no hay.
    for (int s = 0; s < 8; s++)
      line[ln++] = '0';
    line[ln++] = '\t';
    // Flags UP.
    line[ln++] = '0';
    line[ln++] = '0';
    line[ln++] = '0';
    line[ln++] = '1';
    line[ln++] = '\t';
    line[ln++] = '0';
    line[ln++] = '\t';
    line[ln++] = '0';
    line[ln++] = '\t';
    line[ln++] = '0';
    line[ln++] = '\t';
    for (int s = 28; s >= 0; s -= 4)
      line[ln++] = hex[(be_mask >> s) & 0xF];
    line[ln++] = '\t';
    line[ln++] = '0';
    line[ln++] = '\t';
    line[ln++] = '0';
    line[ln++] = '\t';
    line[ln++] = '0';
    line[ln++] = '\n';
    if (o + (size_t)ln + 1 < CAP) {
      memcpy(buf + o, line, ln);
      o += ln;
    }

    // Fila 2: default route si hay gateway.
    if (p->gateway != 0) {
      uint32_t be_gw = __builtin_bswap32(p->gateway);
      ln = 0;
      nm = p->name;
      while (*nm && ln < 20)
        line[ln++] = *nm++;
      line[ln++] = '\t';
      // Destination = 0.0.0.0
      for (int s = 0; s < 8; s++)
        line[ln++] = '0';
      line[ln++] = '\t';
      for (int s = 28; s >= 0; s -= 4)
        line[ln++] = hex[(be_gw >> s) & 0xF];
      line[ln++] = '\t';
      // Flags UP | GATEWAY = 0x0003.
      line[ln++] = '0';
      line[ln++] = '0';
      line[ln++] = '0';
      line[ln++] = '3';
      line[ln++] = '\t';
      line[ln++] = '0';
      line[ln++] = '\t';
      line[ln++] = '0';
      line[ln++] = '\t';
      line[ln++] = '0';
      line[ln++] = '\t';
      for (int s = 0; s < 8; s++)
        line[ln++] = '0';
      line[ln++] = '\t';
      line[ln++] = '0';
      line[ln++] = '\t';
      line[ln++] = '0';
      line[ln++] = '\t';
      line[ln++] = '0';
      line[ln++] = '\n';
      if (o + (size_t)ln + 1 < CAP) {
        memcpy(buf + o, line, ln);
        o += ln;
      }
    }
  }
  buf[o] = '\0';
  *out_len = o;
  return buf;
}

static char *gen_mounts(size_t *out_len) {
  const size_t CAP = 4096;
  char *buf = (char *)kmalloc(CAP);
  if (!buf)
    return NULL;
  buf[0] = '\0';
  struct mounts_ctx mc = {.buf = buf, .len = 0, .cap = CAP};
  vfs_for_each_mount(append_mount_line, &mc);
  *out_len = mc.len;
  return buf;
}

// ===========================================================================
// readdir: /proc raíz, /proc/bus/*, /proc/<pid>/ y /proc/<pid>/fd/.
// ===========================================================================
static const char *procfs_root_entries[] = {
    "uptime", "version", "cpuinfo", "meminfo",     "stat",       "self",
    "mounts", "loadavg", "bus",         "partitions", "swaps",
    "sys",    "vmstat",  "filesystems", "net", // ← AÑADIR
    "modules", "cmdline", "last_kmsg", "aurora-prof", "bootdev", "lkpi_boot",
    "diskstats",
};
#define PROCFS_N_ROOT_ENTRIES                                                  \
  (sizeof(procfs_root_entries) / sizeof(procfs_root_entries[0]))

struct procfs_root_iter {
  uint64_t target;
  uint64_t current;
  vfs_dirent_t *out;
  int found;
};

static int procfs_root_pid_cb(process_t *p, void *arg) {
  struct procfs_root_iter *it = (struct procfs_root_iter *)arg;
  if (p->is_zombie)
    return 0;
  uint32_t v = process_user_pid(p, process_current());
  if (v == 0)
    return 0; // fuera del espacio de PID de quien lista
  if (it->current == it->target) {
    int n = 0;
    char tmp[12];
    if (v == 0)
      tmp[n++] = '0';
    while (v > 0) {
      tmp[n++] = (char)('0' + (v % 10));
      v /= 10;
    }
    int i = 0;
    while (n > 0 && i < (int)sizeof(it->out->name) - 1)
      it->out->name[i++] = tmp[--n];
    it->out->name[i] = '\0';
    it->out->type = VFS_DIRECTORY;
    it->out->size = 0;
    it->found = 1;
    return 1;
  }
  it->current++;
  return 0;
}

// Lo que hay en /proc/<pid>/ns (lo usan el listado y la busqueda).
static const char *const procfs_ns_names[] = {
    "user", "pid", "pid_for_children", "net", "mnt",
    "uts",  "ipc", "cgroup",           "time", NULL};

static const char *procfs_pid_entries[] = {
    "stat", "status", "cmdline", "comm",      "statm",  "fd",   "cwd", "exe",
    "root", "maps",   "smaps",   "mountinfo", "cgroup", "ctty", "task",
    "fdinfo", "uid_map", "gid_map", "setgroups", "ns",     "io",  "mounts",
};
#define PROCFS_N_PID_ENTRIES                                                   \
  (sizeof(procfs_pid_entries) / sizeof(procfs_pid_entries[0]))

// [FIX] /proc/<pid>/fd: helper para listar los fds abiertos del proceso.
static int procfs_readdir_fd(uint32_t pid, uint64_t index, vfs_dirent_t *out) {
  process_t *proc = process_find_by_pid(pid);
  if (!proc) {
    out->name[0] = '\0';
    out->type = 0;
    out->size = 0;
    return 0;
  }
  uint64_t seen = 0;
  for (int i = 0; i < MAX_PROCESS_FDS; i++) {
    if (!proc->fds[i])
      continue;
    if (seen == index) {
      char tmp[12];
      int n = 0;
      int v = i;
      if (v == 0)
        tmp[n++] = '0';
      while (v > 0) {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
      }
      int k = 0;
      while (n > 0 && k < (int)sizeof(out->name) - 1)
        out->name[k++] = tmp[--n];
      out->name[k] = '\0';
      out->type = VFS_FILE;
      out->size = 0;
      return 0;
    }
    seen++;
  }
  out->name[0] = '\0';
  out->type = 0;
  out->size = 0;
  return 0;
}

static int procfs_readdir(vfs_node_t *dir, uint64_t index, vfs_dirent_t *out) {
  if (!dir || !out)
    return -EINVAL;
  if (!(dir->flags & VFS_DIRECTORY))
    return -ENOTDIR;

  // Tras pivot_root /proc es un bind en /oldroot/proc (o similar): el nombre
  // del nodo trae ese prefijo y sin quitarlo /proc/self/fd listaba la raiz.
  const char *dname = dir->name;
  if (strncmp(dname, "/oldroot/proc", 13) == 0 &&
      (dname[13] == '\0' || dname[13] == '/'))
    dname += 8;

  // [FIX] /proc/bus y /proc/bus/pci — antes del dispatcher de <pid>.
  if (strcmp(dname, "/proc/bus") == 0) {
    if (index >= 1) {
      out->name[0] = '\0';
      out->type = 0;
      out->size = 0;
      return 0;
    }
    out->name[0] = 'p';
    out->name[1] = 'c';
    out->name[2] = 'i';
    out->name[3] = '\0';
    out->type = VFS_DIRECTORY;
    out->size = 0;
    return 0;
  }
  if (strcmp(dname, "/proc/bus/pci") == 0)
    return procfs_readdir_bus_pci(index, out);

  // [FIX] /proc/bus/pci/<bus>/
  if (strncmp(dname, "/proc/bus/pci/", 14) == 0) {
    const char *rest = dname + 14;
    if (strlen(rest) == 2) {
      uint8_t bus;
      if (parse_hex_byte(rest, &bus) == 0)
        return procfs_readdir_bus_pci_bus(bus, index, out);
    }
    out->name[0] = '\0';
    out->type = 0;
    out->size = 0;
    return 0;
  }

  // /proc/net
  if (strcmp(dname, "/proc/net") == 0) {
    static const char *l[] = {"dev", "route", "tcp", "udp", "tcpstats",
                              "firewall"};
    if (index >= 6) {
      out->name[0] = '\0';
      out->type = 0;
      out->size = 0;
      return 0;
    }
    const char *n = l[index];
    size_t ln = strlen(n);
    memcpy(out->name, n, ln);
    out->name[ln] = '\0';
    out->type = VFS_FILE;
    out->size = 0;
    return 0;
  }

  // /proc/sys
  if (strcmp(dname, "/proc/sys") == 0) {
    static const char *l[] = {"kernel", "vm"};
    if (index >= 2) {
      out->name[0] = '\0';
      out->type = 0;
      out->size = 0;
      return 0;
    }
    const char *n = l[index];
    size_t ln = strlen(n);
    memcpy(out->name, n, ln);
    out->name[ln] = '\0';
    out->type = VFS_DIRECTORY;
    out->size = 0;
    return 0;
  }
  if (strcmp(dname, "/proc/sys/kernel") == 0) {
    static const char *l[] = {"hostname",    "printk",    "pid_max",
                              "threads-max", "osrelease", "random",
                              "overflowuid", "overflowgid"};
    const size_t N = sizeof(l) / sizeof(l[0]);
    if (index >= N) {
      out->name[0] = '\0';
      out->type = 0;
      out->size = 0;
      return 0;
    }
    const char *n = l[index];
    size_t ln = strlen(n);
    memcpy(out->name, n, ln);
    out->name[ln] = '\0';
    out->type = (strcmp(n, "random") == 0) ? VFS_DIRECTORY : VFS_FILE;
    out->size = 0;
    return 0;
  }
  if (strcmp(dname, "/proc/sys/kernel/random") == 0) {
    static const char *l[] = {"uuid", "boot_id"};
    if (index >= 2) {
      out->name[0] = '\0';
      out->type = 0;
      out->size = 0;
      return 0;
    }
    const char *n = l[index];
    size_t ln = strlen(n);
    memcpy(out->name, n, ln);
    out->name[ln] = '\0';
    out->type = VFS_FILE;
    out->size = 0;
    return 0;
  }
  if (strcmp(dname, "/proc/sys/vm") == 0) {
    static const char *l[] = {"overcommit_memory", "max_map_count",
                              "swap_low_pct", "swap_high_pct"};
    const size_t N = sizeof(l) / sizeof(l[0]);
    if (index >= N) {
      out->name[0] = '\0';
      out->type = 0;
      out->size = 0;
      return 0;
    }
    const char *n = l[index];
    size_t ln = strlen(n);
    memcpy(out->name, n, ln);
    out->name[ln] = '\0';
    out->type = VFS_FILE;
    out->size = 0;
    return 0;
  }

  // [FIX] /proc/<pid>/fd/ y /proc/<pid>/.
  if (strncmp(dname, "/proc/", 6) == 0) {
    const char *p = dname + 6;
    const char *slash = p;
    while (*slash && *slash != '/')
      slash++;

    int has_pid = (slash > p);
    uint32_t pid_v = 0;
    if (has_pid) {
      // [FIX] "self" se resuelve al pid del proceso actual. Lo
      // necesitamos aquí porque el VFS pasa a readdir el path
      // ORIGINAL (/proc/self/fd), no el resuelto.
      if ((slash - p) == 4 && memcmp(p, "self", 4) == 0) {
        process_t *cur = process_current();
        if (!cur)
          return -ESRCH;
        pid_v = cur->pid;
      } else {
        for (const char *q = p; q < slash; q++) {
          if (*q < '0' || *q > '9') {
            has_pid = 0;
            break;
          }
          pid_v = pid_v * 10 + (uint32_t)(*q - '0');
        }
        if (has_pid)
          pid_v = pfs_user_to_gpid(pid_v);
      }
    }

    if (has_pid) {
      // task/<tid>[/x]: lo mismo que <pid>[/x], sin "task" dentro.
      int in_task = 0;
      if (strncmp(slash, "/task/", 6) == 0 && slash[6]) {
        in_task = 1;
        slash += 6;
        while (*slash && *slash != '/')
          slash++;
      }
      if (strcmp(slash, "/fd") == 0)
        return procfs_readdir_fd(pid_v, index, out);

      if (*slash == '\0') {
        for (uint64_t k = 0; in_task && k <= index && k < PROCFS_N_PID_ENTRIES; k++)
          if (strcmp(procfs_pid_entries[k], "task") == 0)
            index++;
        if (index >= PROCFS_N_PID_ENTRIES) {
          out->name[0] = '\0';
          out->type = 0;
          out->size = 0;
          return 0;
        }
        const char *n = procfs_pid_entries[index];
        size_t l = strlen(n);
        memcpy(out->name, n, l);
        out->name[l] = '\0';
        out->type = (strcmp(n, "fd") == 0 || strcmp(n, "task") == 0 ||
                     strcmp(n, "fdinfo") == 0 || strcmp(n, "ns") == 0)
                        ? VFS_DIRECTORY
                        : VFS_FILE;
        out->size = 0;
        return 0;
      }
      // /proc/<pid>/task: solo el hilo principal (tid == pid).
      if (strcmp(slash, "/task") == 0) {
        out->size = 0;
        if (index == 0 && process_find_by_pid(pid_v)) {
          kfmt_u64(out->name, sizeof(out->name), pid_v);
          out->type = VFS_DIRECTORY;
        } else {
          out->name[0] = '\0';
          out->type = 0;
        }
        return 0;
      }
      if (strcmp(slash, "/ns") == 0) {
        size_t n = 0;
        while (procfs_ns_names[n])
          n++;
        out->size = 0;
        if (index < n && process_find_by_pid(pid_v)) {
          memcpy(out->name, procfs_ns_names[index],
                 strlen(procfs_ns_names[index]) + 1);
          out->type = VFS_FILE;
        } else {
          out->name[0] = '\0';
          out->type = 0;
        }
        return 0;
      }
      // fdinfo (vacio) y lo que no se sepa listar: nunca la raiz de /proc.
      out->name[0] = '\0';
      out->type = 0;
      out->size = 0;
      return 0;
    }
  }

  // Directorios creados por drivers (/proc/asound...).
  if (strncmp(dname, "/proc/", 6) == 0 && dname[6] &&
      procfs_dyn_readdir(dname + 6, index, out) == 0)
    return 0;

  // /proc/ raíz.
  if (index < PROCFS_N_ROOT_ENTRIES) {
    const char *n = procfs_root_entries[index];
    size_t l = strlen(n);
    if (l >= sizeof(out->name))
      l = sizeof(out->name) - 1;
    memcpy(out->name, n, l);
    out->name[l] = '\0';
    out->type = (strcmp(n, "bus") == 0 || strcmp(n, "net") == 0) ? VFS_DIRECTORY
                                                                 : VFS_FILE;
    out->size = 0;
    return 0;
  }

  uint64_t ndyn = 0;
  while (procfs_dyn_readdir("", ndyn, out) == 0 && out->name[0]) {
    if (ndyn++ == index - PROCFS_N_ROOT_ENTRIES)
      return 0;
  }

  struct procfs_root_iter it = {
      .target = index - PROCFS_N_ROOT_ENTRIES - ndyn,
      .current = 0,
      .out = out,
      .found = 0,
  };
  process_for_each(procfs_root_pid_cb, &it);
  if (!it.found) {
    out->name[0] = '\0';
    out->type = 0;
    out->size = 0;
  }
  return 0;
}

static vfs_ops_t procfs_dir_ops = {
    .readdir = procfs_readdir,
};

// ===========================================================================
// Construcción de nodos
// ===========================================================================
static vfs_node_t *make_root_node(void) {
  vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
  if (!n)
    return NULL;
  n->name[0] = '/';
  n->name[1] = '\0';
  n->flags = VFS_DIRECTORY;
  n->ops = &procfs_dir_ops;
  n->mode = S_IFDIR | 0555;
  n->uid = 0;
  n->gid = 0;
  return n;
}

// [FIX] Helper genérico para nodos de directorio en procfs.
// Antes solo existía `make_root_node` (hardcodeado a "/"), pero
// /proc/bus y /proc/bus/pci también son directorios.
static vfs_node_t *make_dir_node(const char *name) {
  vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
  if (!n)
    return NULL;
  size_t l = strlen(name);
  if (l >= sizeof(n->name))
    l = sizeof(n->name) - 1;
  memcpy(n->name, name, l);
  n->name[l] = '\0';
  n->flags = VFS_DIRECTORY;
  n->ops = &procfs_dir_ops;
  n->mode = S_IFDIR | 0555;
  n->uid = 0;
  n->gid = 0;
  return n;
}

static vfs_node_t *make_file_node(const char *name, char *buf, size_t len) {
  if (!buf)
    return NULL;
  vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
  if (!n) {
    kfree(buf);
    return NULL;
  }
  procfs_data_t *pd = (procfs_data_t *)kzalloc(sizeof(*pd));
  if (!pd) {
    kfree(buf);
    kfree(n);
    return NULL;
  }
  pd->buf = buf;
  pd->len = len;

  size_t nl = strlen(name);
  if (nl >= sizeof(n->name))
    nl = sizeof(n->name) - 1;
  memcpy(n->name, name, nl);
  n->name[nl] = '\0';
  n->flags = VFS_FILE;
  n->size = len;
  n->ops = &procfs_file_ops;
  n->priv = pd;
  n->mode = S_IFREG | 0444;
  n->uid = 0;
  n->gid = 0;
  return n;
}

// ===========================================================================
// lookup
// ===========================================================================
static const char *strrchr_slash(const char *s) {
  const char *leaf = s;
  for (; *s; s++)
    if (*s == '/')
      leaf = s + 1;
  return leaf;
}

static vfs_node_t *procfs_lookup_path(void *fs_priv, const char *path) {
  (void)fs_priv;
  if (!path || path[0] != '/')
    return NULL;

  if (path[1] == '\0')
    return make_root_node();

  const char *name = path + 1;

  // ---- entradas creadas por drivers (/proc/asound) ----
  if (name[0] < '0' || name[0] > '9') {
    char *data;
    size_t dlen;
    int kind = procfs_dyn_get(name, &data, &dlen);
    const char *leaf = strrchr_slash(name);
    if (kind == SYSFS_DYN_DIR)
      return make_dir_node(name);
    if (kind == SYSFS_DYN_ATTR || kind == SYSFS_DYN_FILE)
      return make_file_node(leaf, data, dlen);
    if (kind == SYSFS_DYN_LINK) {
      vfs_node_t *n = make_file_node(leaf, data, dlen);
      if (n) {
        n->is_symlink = 1;
        n->mode = S_IFLNK | 0777;
        size_t c = dlen < sizeof(n->link_target) ? dlen : sizeof(n->link_target) - 1;
        memcpy(n->link_target, data, c);
        n->link_target[c] = '\0';
      }
      return n;
    }
  }

  // ---- /proc/net y subnodos ----
  if (strcmp(name, "net") == 0)
    return make_dir_node("net");
  if (strcmp(name, "net/dev") == 0) {
    size_t len = 0;
    char *b = gen_net_dev(&len);
    return b ? make_file_node("dev", b, len) : NULL;
  }
  if (strcmp(name, "net/route") == 0) {
    size_t len = 0;
    char *b = gen_net_route(&len);
    return b ? make_file_node("route", b, len) : NULL;
  }
  if (strcmp(name, "net/firewall") == 0) {
    // [SEC S6] Lectura: reglas + conntrack. Escritura: ordenes (aurora-fw).
    size_t len = 0;
    char *b = fw_dump(&len);
    if (!b)
      return NULL;
    vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    procfs_sysctl_data_t *sd =
        (procfs_sysctl_data_t *)kzalloc(sizeof(procfs_sysctl_data_t));
    if (!n || !sd) {
      kfree(b);
      if (n)
        kfree(n);
      if (sd)
        kfree(sd);
      return NULL;
    }
    static const sysctl_entry_t fw_entry = {"net/firewall", 0644, NULL,
                                            fw_write_cb};
    strcpy(n->name, "firewall");
    n->flags = VFS_FILE;
    n->ops = &procfs_sysctl_rw_ops;
    n->mode = S_IFREG | 0644;
    sd->entry = &fw_entry;
    sd->buf = b;
    sd->len = len;
    n->size = len;
    n->priv = sd;
    return n;
  }
  if (strcmp(name, "net/tcpstats") == 0) {
    char *b = (char *)kmalloc(1024);
    if (!b)
      return NULL;
    extern tcp_stats_t g_tcp_stats;
    size_t o = 0;
    static const struct { const char *n; size_t off; } F[] = {
        {"rx_segs", offsetof(tcp_stats_t, rx_segs)},
        {"rx_inorder", offsetof(tcp_stats_t, rx_inorder)},
        {"rx_ooo", offsetof(tcp_stats_t, rx_ooo)},
        {"rx_dropped", offsetof(tcp_stats_t, rx_dropped)},
        {"rx_dup", offsetof(tcp_stats_t, rx_dup)},
        {"pool_low", offsetof(tcp_stats_t, pool_low)},
        {"ack_sent", offsetof(tcp_stats_t, ack_sent)},
        {"ack_delayed", offsetof(tcp_stats_t, ack_delayed)},
        {"ack_timer", offsetof(tcp_stats_t, ack_timer)},
        {"zero_window", offsetof(tcp_stats_t, zero_window)},
        {"rtx_timeouts", offsetof(tcp_stats_t, rtx_timeouts)},
    };
    o = 0;
    for (size_t i = 0; i < sizeof(F) / sizeof(F[0]); i++) {
      uint64_t v = *(uint64_t *)((char *)&g_tcp_stats + F[i].off);
      char num[24];
      int k = 0;
      char tmp[24];
      int t = 0;
      do {
        tmp[t++] = (char)('0' + v % 10);
        v /= 10;
      } while (v && t < 23);
      while (t)
        num[k++] = tmp[--t];
      num[k] = '\0';
      o = kappend(b, o, 1024, F[i].n);
      o = kappend(b, o, 1024, " ");
      o = kappend(b, o, 1024, num);
      o = kappend(b, o, 1024, "\n");
    }
    return make_file_node("tcpstats", b, o);
  }
  if (strcmp(name, "net/tcp") == 0) {
    char *b = (char *)kmalloc(32768);
    if (!b)
      return NULL;
    size_t n = tcp_proc_format(b, 32768);
    b[n] = '\0';
    return make_file_node("tcp", b, n);
  }
  // /proc/net/udp: contenido vacío por ahora (solo cabecera).
  if (strcmp(name, "net/tcp") == 0 || strcmp(name, "net/udp") == 0) {
    const char *hdr =
        "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when "
        "retrnsmt   uid  timeout inode\n";
    size_t hl = strlen(hdr);
    char *b = (char *)kmalloc(hl + 1);
    if (!b)
      return NULL;
    memcpy(b, hdr, hl);
    b[hl] = '\0';
    const char *fname = (name[4] == 't') ? "tcp" : "udp";
    return make_file_node(fname, b, hl);
  }

  // [FIX] /proc/bus/pci/devices — DESPUÉS de declarar `name`.
  if (strcmp(name, "bus") == 0)
    return make_dir_node("bus");
  if (strcmp(name, "bus/pci") == 0)
    return make_dir_node("pci");
  if (strcmp(name, "bus/pci/devices") == 0) {
    size_t len = 0;
    char *buf = gen_proc_bus_pci_devices(&len);
    return buf ? make_file_node("devices", buf, len) : NULL;
  }

  // ---- /proc/sys/... ----
  if (strncmp(name, "sys", 3) == 0 && (name[3] == '\0' || name[3] == '/')) {
    // Caso "/proc/sys": dir
    if (name[3] == '\0')
      return make_dir_node("sys");

    const char *rest = name + 4; // "kernel" o "kernel/hostname"

    // Subdirectorios hardcoded: kernel/, vm/
    if (strcmp(rest, "kernel") == 0)
      return make_dir_node("kernel");
    if (strcmp(rest, "vm") == 0)
      return make_dir_node("vm");
    if (strcmp(rest, "kernel/random") == 0)
      return make_dir_node("random");
    if (strcmp(rest, "fs") == 0)
      return make_dir_node("fs");
    if (strcmp(rest, "fs/inotify") == 0)
      return make_dir_node("inotify");

    // Fichero concreto: buscar en sysctl
    const sysctl_entry_t *e = sysctl_lookup(rest);
    if (!e)
      return NULL;

    // Generar contenido
    char buf[128];
    size_t len = 0;
    if (e->read)
      e->read(buf, sizeof(buf), &len);

    // Crear nodo. Si es rw, con ops->write; si es ro, con ops ro.
    vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!n)
      return NULL;
    // El nombre debe ser el basename: extraerlo de `rest`
    const char *base = rest;
    for (const char *p = rest; *p; p++)
      if (*p == '/')
        base = p + 1;
    size_t nl = strlen(base);
    if (nl >= sizeof(n->name))
      nl = sizeof(n->name) - 1;
    memcpy(n->name, base, nl);
    n->name[nl] = '\0';
    n->flags = VFS_FILE;
    n->ops = (e->mode & 0222) ? &procfs_sysctl_rw_ops : &procfs_file_ops;
    n->mode = S_IFREG | (e->mode & 0777);
    n->uid = 0;
    n->gid = 0;

    // Para el rw, guardamos el entry en priv para el write.
    if (e->mode & 0222) {
      procfs_sysctl_data_t *sd = (procfs_sysctl_data_t *)kzalloc(sizeof(*sd));
      if (!sd) {
        kfree(n);
        return NULL;
      }
      sd->entry = e;
      sd->buf = (char *)kmalloc(len + 1);
      if (!sd->buf) {
        kfree(sd);
        kfree(n);
        return NULL;
      }
      memcpy(sd->buf, buf, len);
      sd->buf[len] = '\0';
      sd->len = len;
      n->size = len;
      n->priv = sd;
    } else {
      procfs_data_t *pd = (procfs_data_t *)kzalloc(sizeof(*pd));
      if (!pd) {
        kfree(n);
        return NULL;
      }
      pd->buf = (char *)kmalloc(len + 1);
      if (!pd->buf) {
        kfree(pd);
        kfree(n);
        return NULL;
      }
      memcpy(pd->buf, buf, len);
      pd->buf[len] = '\0';
      pd->len = len;
      n->size = len;
      n->priv = pd;
    }
    return n;
  }

  // [FIX] /proc/bus/pci/<bus>  y  /proc/bus/pci/<bus>/<dev>.<func>
  // libpci abre estos ficheros para leer el config space (256 bytes).
  if (strncmp(name, "bus/pci/", 8) == 0) {
    const char *rest = name + 8;
    const char *slash2 = NULL;
    for (const char *p = rest; *p; p++) {
      if (*p == '/') {
        slash2 = p;
        break;
      }
    }
    if (!slash2) {
      // /proc/bus/pci/<bus> — directorio
      if (strlen(rest) != 2)
        return NULL;
      uint8_t bus;
      if (parse_hex_byte(rest, &bus) != 0)
        return NULL;
      int n = sysfs_pci_count();
      int found = 0;
      for (int i = 0; i < n; i++) {
        const struct sysfs_pci_info *d = sysfs_pci_get(i);
        if (d && d->bus == bus) {
          found = 1;
          break;
        }
      }
      if (!found)
        return NULL;
      return make_dir_node(rest);
    }
    // /proc/bus/pci/<bus>/<devfn> — fichero con config space
    char bus_str[8];
    size_t blen = (size_t)(slash2 - rest);
    if (blen != 2 || blen >= sizeof(bus_str))
      return NULL;
    memcpy(bus_str, rest, blen);
    bus_str[blen] = '\0';
    uint8_t bus;
    if (parse_hex_byte(bus_str, &bus) != 0)
      return NULL;

    const char *devfn_str = slash2 + 1;
    // Formato "XX.Y"
    if (strlen(devfn_str) != 4 || devfn_str[2] != '.')
      return NULL;
    uint8_t slot;
    if (parse_hex_byte(devfn_str, &slot) != 0)
      return NULL;
    char fc = devfn_str[3];
    if (fc < '0' || fc > '7')
      return NULL;
    uint8_t func = (uint8_t)(fc - '0');

    size_t len = 0;
    char *buf = gen_proc_bus_pci_device_config(bus, slot, func, &len);
    if (!buf)
      return NULL;
    return make_file_node(devfn_str, buf, len);
  }

  const char *slash = NULL;
  for (const char *p = name; *p; p++) {
    if (*p == '/') {
      slash = p;
      break;
    }
  }

  if (slash) {
    char pidbuf[16];
    size_t plen = (size_t)(slash - name);
    if (plen == 0 || plen >= sizeof(pidbuf))
      return NULL;
    memcpy(pidbuf, name, plen);
    pidbuf[plen] = '\0';

    uint32_t pid;
    if (strcmp(pidbuf, "self") == 0) {
      process_t *cur = process_current();
      if (!cur)
        return NULL;
      pid = cur->pid;
    } else if (!parse_pid(pidbuf, &pid)) {
      return NULL;
    } else {
      pid = pfs_user_to_gpid(pid);
      if (!pid)
        return NULL;
    }

    const char *rest = slash + 1;

    // [U7.1] Equivalente a PTRACE_MODE_READ de Linux: fd, cwd, exe, root,
    // maps y smaps de otro usuario solo con CAP_SYS_PTRACE. cmdline, stat,
    // status... siguen siendo publicos (como sin hidepid).
    if (!strncmp(rest, "fd", 2) || !strcmp(rest, "cwd") || !strcmp(rest, "exe") ||
        !strcmp(rest, "root") || !strcmp(rest, "maps") || !strcmp(rest, "smaps")) {
      process_t *caller = process_current();
      process_t *tp = process_find_by_pid(pid);
      if (!pfs_may_read_task(caller, tp)) {
        LOG_INFO("[AUDIT] proc/%u/%s denegado a uid=%u", (unsigned)pid, rest,
                 (unsigned)caller->fsuid);
        return NULL;
      }
    }

    // <pid>/fd/N — symlink al path del nodo subyacente.
    if (strncmp(rest, "fd/", 3) == 0) {
      int fd_num = 0;
      const char *q = rest + 3;
      while (*q >= '0' && *q <= '9') {
        fd_num = fd_num * 10 + (*q - '0');
        q++;
      }
      if (*q != '\0' || fd_num < 0 || fd_num >= MAX_PROCESS_FDS)
        return NULL;
      process_t *proc = process_find_by_pid(pid);
      if (!proc || !proc->fds[fd_num])
        return NULL;
      if (!proc->fds[fd_num]->node) {
        // Socket, epoll u otro fd sin nodo VFS: objeto anonimo stat-eable.
        vfs_node_t *an = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
        if (!an)
          return NULL;
        an->flags = VFS_FILE;
        an->mode = S_IFREG | 0600;
        an->nlink = 1;
        memcpy(an->name, "anon_inode", 11);
        return an;
      }

      const char *target = proc->fds[fd_num]->node->name;
      if (proc->fds[fd_num]->node->flags & VFS_DIRECTORY)
        LOG_INFO("[FD-DIR] pid=%u fd=%d target=%s", (unsigned)pid, fd_num,
                 target ? target : "?");
      if (!target || !target[0])
        target = "/";

      // Pipes, sockets, eventfd...: el nombre no es un path. En Linux el
      // enlace magico apunta al objeto y stat() funciona; aqui devolvemos un
      // nodo con el modo del original (Chromium hace fstatat a cada fd).
      if (target[0] != '/' || !vfs_lookup(target)) {
        vfs_node_t *src = proc->fds[fd_num]->node;
        // memfd (nombre "memfd:x", no es un path): abrir /proc/self/fd/N en Linux
        // reabre el MISMO fichero, p. ej. Firefox lo reabre de solo lectura y lo
        // mapea. Nodo nuevo que comparte el contenido (vfs_lookup le pone el
        // nombre y la ref); el stub de abajo solo sirve para stat.
        if (memfd_is_node(src)) {
          vfs_node_t *mn = memfd_reopen_node(src);
          if (mn)
            return mn;
        }
        vfs_node_t *an = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
        if (!an)
          return NULL;
        an->flags = (src->flags & VFS_DIRECTORY) ? VFS_DIRECTORY : VFS_FILE;
        an->mode = (src->mode & 0170000) ? src->mode : (S_IFREG | 0600);
        an->uid = src->uid;
        an->gid = src->gid;
        an->nlink = 1;
        size_t nl = strlen(target);
        if (nl >= sizeof(an->name))
          nl = sizeof(an->name) - 1;
        memcpy(an->name, target, nl);
        an->name[nl] = '\0';
        return an;
      }

      vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
      if (!n)
        return NULL;
      n->is_symlink = 1;
      size_t tl = strlen(target);
      if (tl >= sizeof(n->link_target))
        tl = sizeof(n->link_target) - 1;
      memcpy(n->link_target, target, tl);
      n->link_target[tl] = '\0';
      n->flags = VFS_FILE;
      n->mode = S_IFLNK | 0777;
      n->uid = 0;
      n->gid = 0;
      n->name[0] = '\0';
      return n;
    }

    if (strcmp(rest, "cwd") == 0 || strcmp(rest, "exe") == 0 ||
        strcmp(rest, "root") == 0) {
      process_t *p = process_find_by_pid(pid);
      if (!p)
        return NULL;
      const char *target = "/";
      char pcwd[VFS_PATH_MAX];
      if (strcmp(rest, "cwd") == 0) {
        process_fs_snapshot(p, pcwd, sizeof(pcwd), NULL, 0);
        target = pcwd;
      } else if (strcmp(rest, "exe") == 0) {
        if (p->exe_path[0])
          target = p->exe_path;
        else if (p->name[0])
          target = p->name;
      }
      vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
      if (!n)
        return NULL;
      n->is_symlink = 1;
      size_t tl = strlen(target);
      if (tl >= sizeof(n->link_target))
        tl = sizeof(n->link_target) - 1;
      memcpy(n->link_target, target, tl);
      n->link_target[tl] = '\0';
      n->flags = VFS_FILE;
      n->mode = S_IFLNK | 0777;
      n->uid = 0;
      n->gid = 0;
      return n;
    }

    // [2.3] /proc/<pid>/ctty — symlink al tty de control.
    //   - Si el proceso tiene ctty: symlink a "/dev/pts/N" o "/dev/console".
    //   - Si no: fichero regular vacío (comportamiento Linux).
    if (strcmp(rest, "ctty") == 0) {
      process_t *p = process_find_by_pid(pid);
      if (!p)
        return NULL;

      if (p->ctty) {
        char tpath[VFS_PATH_MAX];
        if (tty_get_path(p->ctty, tpath, sizeof(tpath)) == 0) {
          vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
          if (!n)
            return NULL;
          n->is_symlink = 1;
          n->flags = VFS_FILE;
          n->mode = S_IFLNK | 0777;
          n->uid = 0;
          n->gid = 0;
          size_t tl = strlen(tpath);
          if (tl >= sizeof(n->link_target))
            tl = sizeof(n->link_target) - 1;
          memcpy(n->link_target, tpath, tl);
          n->link_target[tl] = '\0';
          return n;
        }
      }
      // Sin ctty: fichero regular vacío.
      char *empty = (char *)kmalloc(1);
      if (!empty)
        return NULL;
      empty[0] = '\0';
      return make_file_node("ctty", empty, 0);
    }

    // <pid>/task y <pid>/task/<tid>: directorios. Chromium (sandbox/linux
    // ThreadHelpers::IsSingleThreaded) hace fstatat("self/task") y exige
    // st_nlink == 3 (. + .. + un hilo); sin esto Electron aborta con un CHECK.
    // task/<tid>/<fichero>: mismo contenido que <pid>/<fichero> (comm, stat,
    // status...); Chromium lee /proc/<pid>/task/<tid>/status.
    uint32_t stat_tid = 0;
    if (strncmp(rest, "task/", 5) == 0) {
      const char *q = rest + 5;
      uint32_t tid = 0;
      while (*q >= '0' && *q <= '9') {
        tid = tid * 10 + (uint32_t)(*q - '0');
        q++;
      }
      if (q > rest + 5 && *q == '/' && q[1] && !strchr(q + 1, '/')) {
        process_t *tp = process_find_by_pid(pid);
        int ok = tp && tid == (uint32_t)pid;
        if (tp && !ok) {
          task_t *tt = sched_find_tid_get(tid);
          ok = tt && tt->proc == tp;
          if (tt)
            task_put(tt);
        }
        if (!ok)
          return NULL;
        rest = q + 1;
        stat_tid = tid;
      }
    }

    if (strcmp(rest, "task") == 0 || strncmp(rest, "task/", 5) == 0) {
      process_t *proc = process_find_by_pid(pid);
      if (!proc)
        return NULL;
      if (rest[4] && strchr(rest + 5, '/'))
        return NULL;
      if (rest[4]) {
        // task/<tid>: solo si el hilo existe y sigue vivo. Chromium (sandbox
        // ThreadHelpers::StopThread) espera a que /proc/self/task/<tid>
        // desaparezca tras parar un hilo y aborta con un FATAL si no.
        uint32_t tid = 0;
        const char *q = rest + 5;
        if (!*q)
          return NULL;
        for (; *q >= '0' && *q <= '9'; q++)
          tid = tid * 10 + (uint32_t)(*q - '0');
        if (*q)
          return NULL;
        if (tid != (uint32_t)pid) {
          task_t *tt = sched_find_tid_get(tid);
          int ok = tt && tt->proc == proc;
          if (tt)
            task_put(tt);
          if (!ok)
            return NULL;
        }
      }
      vfs_node_t *tn = make_dir_node(rest[4] ? rest + 5 : "task");
      if (tn) {
        int nt = proc->team_size > 0 ? proc->team_size : 1;
        tn->nlink = rest[4] ? 2 : (uint32_t)(2 + nt);
      }
      return tn;
    }

    if (strcmp(rest, "fdinfo") == 0) { // [S7] vacio: lo usan los sandbox (chroot)
      if (!process_find_by_pid(pid))
        return NULL;
      return make_dir_node("fdinfo");
    }
    // fdinfo/N: polkit saca de aqui el proceso de un pidfd ("Pid:").
    if (strncmp(rest, "fdinfo/", 7) == 0) {
      process_t *proc = process_find_by_pid(pid);
      const char *d = rest + 7;
      int fd = 0;
      if (!proc || !*d)
        return NULL;
      for (; *d >= '0' && *d <= '9' && fd < MAX_PROCESS_FDS; d++)
        fd = fd * 10 + (*d - '0');
      if (*d || fd >= MAX_PROCESS_FDS || !proc->fds[fd])
        return NULL;
      char *b = (char *)kmalloc(128);
      if (!b)
        return NULL;
      int l = snprintf(b, 128, "pos:\t0\nflags:\t02\n");
      uint32_t target = pidfd_target(proc->fds[fd]->node);
      if (target)
        target = process_gpid_to_user(process_current(), target);
      if (target)
        l += snprintf(b + l, 128 - l, "Pid:\t%u\nNSpid:\t%u\n", target, target);
      return make_file_node("fdinfo", b, (size_t)l);
    }
    // /proc/<pid>/ns: Chromium comprueba que existe /proc/self/ns/user para saber si
    // hay espacios de usuario (sin el, su sandbox aborta con int3) y bubblewrap
    // (Flatpak) abre <pid>/ns del hijo. Solo se anuncian los ficheros, con el
    // identificador del espacio como contenido; mnt si distingue cada espacio.
    if (strcmp(rest, "ns") == 0)
      return process_find_by_pid(pid) ? make_dir_node("ns") : NULL;
    if (strncmp(rest, "ns/", 3) == 0) {
      for (int i = 0; procfs_ns_names[i]; i++) {
        const char *name = procfs_ns_names[i];
        if (strcmp(rest + 3, name))
          continue;
        process_t *proc = process_find_by_pid(pid);
        char *nb = proc ? (char *)kmalloc(48) : NULL;
        if (!nb)
          return NULL;
        // Cada espacio propio tiene su id; el inicial conserva los de Linux.
        unsigned id = 4026531837u;
        if (strcmp(name, "mnt") == 0)
          id = proc->mntns ? (unsigned)((uintptr_t)proc->mntns >> 6) : 4026531840u;
        else if (strcmp(name, "pid") == 0 || strcmp(name, "pid_for_children") == 0) {
          pidns_t *pn = (name[3] ? proc->pidns_kids : NULL);
          pn = pn ? pn : pidns_of(proc);
          if (pn->level > 0)
            id = pn->id;
        } else if (strcmp(name, "user") == 0) {
          if (proc->userns)
            id = 4026532200u + (unsigned)(((uintptr_t)proc->userns >> 6) & 0xFFFFF);
        } else if (strcmp(name, "uts") == 0) {
          // uts y net aislados vienen siempre con su espacio de usuario: mismo id
          // para todos los procesos de ese espacio.
          if (proc->uts_host && proc->userns)
            id = 4026532200u + (unsigned)(((uintptr_t)proc->userns >> 6) & 0xFFFFF) + 1;
        } else if (strcmp(name, "ipc") == 0) {
          if (proc->ipcns)
            id = 4026532000u + proc->ipcns;
        } else if (strcmp(name, "net") == 0) {
          if (proc->netns && proc->userns)
            id = 4026532200u + (unsigned)(((uintptr_t)proc->userns >> 6) & 0xFFFFF) + 2;
        }
        int n = snprintf(nb, 48, "%s:[%u]\n", name, id);
        return make_file_node(name, nb, (size_t)n);
      }
      return NULL;
    }
    if (strcmp(rest, "uid_map") == 0)
      return make_idmap_node("uid_map", pid, 0);
    if (strcmp(rest, "gid_map") == 0)
      return make_idmap_node("gid_map", pid, 1);
    if (strcmp(rest, "setgroups") == 0)
      return make_idmap_node("setgroups", pid, 2);

    // <pid>/fd — directorio.
    if (strcmp(rest, "fd") == 0) {
      process_t *proc = process_find_by_pid(pid);
      if (!proc)
        return NULL;
      return make_dir_node("fd");
    }

    const char *file = rest;
    for (const char *p = file; *p; p++)
      if (*p == '/')
        return NULL;

    size_t len = 0;
    char *buf = NULL;
    if (strcmp(file, "stat") == 0) {
      buf = stat_tid ? gen_task_stat(pid, stat_tid, &len)
                     : gen_pid_file(pid, &len, gen_pid_stat_cb);
      return buf ? make_file_node("stat", buf, len) : NULL;
    }
    if (strcmp(file, "status") == 0) {
      buf = gen_pid_file(pid, &len, gen_pid_status_cb);
      return buf ? make_file_node("status", buf, len) : NULL;
    }
    if (strcmp(file, "cmdline") == 0) {
      buf = gen_pid_file(pid, &len, gen_pid_cmdline_cb);
      return buf ? make_file_node("cmdline", buf, len) : NULL;
    }
    if (strcmp(file, "comm") == 0) {
      buf = gen_pid_file(pid, &len, gen_pid_comm_cb);
      return buf ? make_file_node("comm", buf, len) : NULL;
    }
    if (strcmp(file, "statm") == 0) {
      buf = gen_pid_file(pid, &len, gen_pid_statm_cb);
      return buf ? make_file_node("statm", buf, len) : NULL;
    }
    if (strcmp(file, "io") == 0) {
      buf = gen_pid_file(pid, &len, gen_pid_io_cb);
      return buf ? make_file_node("io", buf, len) : NULL;
    }
    // [2.3] /proc/<pid>/cgroup — lo lee pgrep, ps, systemd.
    if (strcmp(file, "cgroup") == 0) {
      buf = gen_pid_file(pid, &len, gen_pid_cgroup_cb);
      return buf ? make_file_node("cgroup", buf, len) : NULL;
    }
    if (strcmp(file, "maps") == 0) {
      // glibc (pthread_getattr_np) busca [stack], que es la ultima linea: con 4 KiB
      // Firefox (miles de VMAs) la perdia y abortaba al arrancar.
      buf = gen_pid_file_cap(pid, &len, gen_pid_maps_cb, 2u << 20);
      return buf ? make_file_node("maps", buf, len) : NULL;
    }
    if (strcmp(file, "smaps") == 0) {
      buf = gen_pid_file_cap(pid, &len, gen_pid_smaps_cb, 8u << 20);
      return buf ? make_file_node("smaps", buf, len) : NULL;
    }
    // /etc/mtab apunta a /proc/self/mounts (fusermount, mount).
    if (strcmp(file, "mounts") == 0) {
      char *b = gen_mounts(&len);
      return b ? make_file_node("mounts", b, len) : NULL;
    }
    // [FIX] /proc/<pid>/mountinfo — lo pide coreutils df, findmnt, mount.
    if (strcmp(file, "mountinfo") == 0) {
      char *b = gen_mountinfo(&len);
      return b ? make_file_node("mountinfo", b, len) : NULL;
    }
    return NULL;
  }

  // Un solo componente.
  if (strcmp(name, "uptime") == 0) {
    size_t len = 0;
    char *b = gen_uptime(&len);
    return make_file_node("uptime", b, len);
  }
  if (strcmp(name, "cpuinfo") == 0) {
    size_t len = 0;
    char *b = gen_cpuinfo(&len);
    return make_file_node("cpuinfo", b, len);
  }
  if (strcmp(name, "version") == 0) {
    size_t len = 0;
    char *b = gen_version(&len);
    return make_file_node("version", b, len);
  }
  if (strcmp(name, "cmdline") == 0) {
    size_t len = 0;
    char *b = gen_cmdline(&len);
    return b ? make_file_node("cmdline", b, len) : NULL;
  }
  if (strcmp(name, "last_kmsg") == 0) {
    size_t len = 0;
    char *b = gen_last_kmsg(&len);
    return b ? make_file_node("last_kmsg", b, len) : NULL;
  }
  if (strcmp(name, "meminfo") == 0) {
    size_t len = 0;
    char *b = gen_meminfo(&len);
    return make_file_node("meminfo", b, len);
  }
  if (strcmp(name, "modules") == 0) {
    size_t len = 0;
    char *b = kmod_gen_proc_modules(&len);
    return make_file_node("modules", b, len);
  }
  if (strcmp(name, "stat") == 0) {
    size_t len = 0;
    char *b = gen_stat(&len);
    return make_file_node("stat", b, len);
  }
  if (strcmp(name, "mounts") == 0) {
    size_t len = 0;
    char *b = gen_mounts(&len);
    return make_file_node("mounts", b, len);
  }
  if (strcmp(name, "aurora-prof") == 0) {
    size_t len = 0;
    char *b = gen_aurora_prof(&len);
    return make_file_node("aurora-prof", b, len);
  }
  if (strcmp(name, "loadavg") == 0) {
    size_t len = 0;
    char *b = gen_loadavg(&len);
    return make_file_node("loadavg", b, len);
  }
  if (strcmp(name, "partitions") == 0) {
    size_t len = 0;
    char *b = gen_partitions(&len);
    return make_file_node("partitions", b, len);
  }
  if (strcmp(name, "diskstats") == 0) {
    size_t len = 0;
    char *b = gen_diskstats(&len);
    return make_file_node("diskstats", b, len);
  }
  if (strcmp(name, "lkpi_boot") == 0) {
    size_t len = 0;
    char *b = lkpi_boot_proc_text(&len);
    vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    procfs_sysctl_data_t *sd = (procfs_sysctl_data_t *)kzalloc(sizeof(*sd));
    if (!b || !n || !sd) {
      kfree(b);
      kfree(n);
      kfree(sd);
      return NULL;
    }
    static const sysctl_entry_t lkpi_entry = {"lkpi_boot", 0644, NULL, lkpi_boot_write_cb};
    strcpy(n->name, "lkpi_boot");
    n->flags = VFS_FILE;
    n->ops = &procfs_sysctl_rw_ops;
    n->mode = S_IFREG | 0644;
    sd->entry = &lkpi_entry;
    sd->buf = b;
    sd->len = len;
    n->size = len;
    n->priv = sd;
    return n;
  }
  if (strcmp(name, "bootdev") == 0) {
    size_t len = 0;
    bootdev_resolve();
    char *b = bootdev_proc_text(&len);
    return make_file_node("bootdev", b, len);
  }
  if (strcmp(name, "vmstat") == 0) {
    size_t len = 0;
    char *b = gen_vmstat(&len);
    return make_file_node("vmstat", b, len);
  }
  if (strcmp(name, "swaps") == 0) {
    size_t len = 0;
    char *b = gen_swaps(&len);
    return make_file_node("swaps", b, len);
  }
  // [FIX] /proc/filesystems — lo consulta ls, mount, blkid.
  if (strcmp(name, "filesystems") == 0) {
    size_t len = 0;
    char *b = gen_filesystems(&len);
    return make_file_node("filesystems", b, len);
  }
  if (strcmp(name, "self") == 0) {
    process_t *p = process_current();
    if (!p)
      return NULL;
    vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!n)
      return NULL;
    memcpy(n->name, "self", 5);
    n->flags = VFS_FILE;
    n->is_symlink = 1;
    // Relativo, como en Linux: con el destino absoluto /proc/self/... fallaba
    // en un procfs montado en otro sitio (bubblewrap lo usa en /oldroot/proc).
    size_t o = kfmt_u64(n->link_target, sizeof(n->link_target), process_user_pid(p, p));
    n->link_target[o] = '\0';
    n->mode = S_IFLNK | 0777;
    n->uid = 0;
    n->gid = 0;
    return n;
  }

  uint32_t pid;
  if (parse_pid(name, &pid)) {
    process_t *p = process_find_by_pid(pfs_user_to_gpid(pid));
    if (!p)
      return NULL;
    vfs_node_t *n = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!n)
      return NULL;
    size_t l = strlen(name);
    if (l >= sizeof(n->name))
      l = sizeof(n->name) - 1;
    memcpy(n->name, name, l);
    n->name[l] = '\0';
    n->flags = VFS_DIRECTORY;
    n->ops = &procfs_dir_ops;
    n->mode = S_IFDIR | 0555;
    n->uid = 0;
    n->gid = 0;
    return n;
  }

  return NULL;
}

static int procfs_statfs(void *fs_priv, struct vfs_statfs *out) {
  (void)fs_priv;
  memset(out, 0, sizeof(*out));
  out->f_type = 0x9fa0;
  out->f_bsize = 4096;
  out->f_frsize = 4096;
  out->f_namelen = 255;
  return 0;
}

static bool procfs_is_fd_path(const char *path) {
  for (; *path; path++)
    if (strncmp(path, "/fd/", 4) == 0)
      return true;
  return false;
}

// Los nodos de /proc se crean en cada lookup sin numero de inodo; con st_ino 0
// en todos, "ls -R" y find creen que cada subdirectorio es un bucle. Se deriva
// de la ruta. /proc/<pid>/fd/N devuelve nodos ajenos: no se tocan.
static vfs_node_t *procfs_lookup(void *fs_priv, const char *path) {
  vfs_node_t *n = procfs_lookup_path(fs_priv, path);
  if (n && n->inode == 0 && !procfs_is_fd_path(path)) {
    uint32_t h = 2166136261u; // FNV-1a
    for (const char *p = path; *p; p++)
      h = (h ^ (uint8_t)*p) * 16777619u;
    n->inode = h ? h : 1;
  }
  return n;
}

static vfs_fs_ops_t procfs_fs_ops = {
    .lookup = procfs_lookup,
    .statfs = procfs_statfs,
    .name = "procfs",
};

struct vfs_fs_ops *procfs_get_vfs_ops(void) {
  return (struct vfs_fs_ops *)&procfs_fs_ops;
}