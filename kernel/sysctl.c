// kernel/sysctl.c
#include "random.h"
#include "sysctl.h"
#include "userns.h"
#include "klog.h"
#include "cmdline.h"
#include "process.h"
#include "blkcow.h"
#include "net/inet_socket.h"
#include "net/socket.h"
#include "string.h"
#include "swap.h"
#include "uaccess.h"
#include <stddef.h>


// ---------------------------------------------------------------------------
// Handlers concretos
// ---------------------------------------------------------------------------

// kernel/hostname — usa g_hostname de syscall.c (extern).
extern char g_hostname[64];
static int sysctl_hostname_read(char *buf, size_t cap, size_t *out_len) {
  size_t n = strlen(g_hostname);
  if (n + 1 > cap)
    n = cap - 1;
  memcpy(buf, g_hostname, n);
  buf[n] = '\n';
  *out_len = n + 1;
  return 0;
}
static int sysctl_hostname_write(const char *buf, size_t len) {
  if (len == 0 || len >= sizeof(((char[64]){0})))
    return -EINVAL;
  if (len >= 64)
    return -EINVAL;
  memcpy(g_hostname, buf, len);
  g_hostname[len] = '\0';
  return 0;
}

// kernel/printk — formato Linux-like: "N\n". Acepta varios números; usamos
// el primero como nivel mínimo de log (0=panic .. 5=trace).
static int sysctl_printk_read(char *buf, size_t cap, size_t *out_len) {
  int lvl = (int)klog_get_level();
  int n = 0;
  if (cap < 4)
    return -EINVAL;
  if (lvl >= 10)
    buf[n++] = '0' + (lvl / 10);
  buf[n++] = '0' + (lvl % 10);
  buf[n++] = '\n';
  *out_len = n;
  return 0;
}
static int sysctl_printk_write(const char *buf, size_t len) {
  int v = 0, seen = 0;
  for (size_t i = 0; i < len; i++) {
    char c = buf[i];
    if (c >= '0' && c <= '9') {
      v = v * 10 + (c - '0');
      seen = 1;
      if (v > 5)
        v = 5;
    } else if (seen) {
      break;
    }
  }
  if (!seen)
    return -EINVAL;
  klog_set_level((klog_level_t)v);
  LOG_INFO("[SYSCTL] printk = %d", v);
  return 0;
}

// ---------------------------------------------------------------------------
// Parser/emisor compartidos para enteros. El VFS nos pasa el buffer de
// write SIN '\n' final y sin padding, y el buffer de read lo formateamos
// nosotros con '\n' al final (convención Linux sysctl).
// ---------------------------------------------------------------------------
static int parse_u64_simple(const char *buf, size_t len, uint64_t *out) {
  uint64_t v = 0;
  int seen = 0;
  for (size_t i = 0; i < len; i++) {
    char c = buf[i];
    if (c >= '0' && c <= '9') {
      uint64_t nv = v * 10 + (uint64_t)(c - '0');
      if (nv < v)
        return -EINVAL;
      v = nv;
      seen = 1;
    } else if (seen) {
      break;
    }
  }
  if (!seen)
    return -EINVAL;
  *out = v;
  return 0;
}

static int emit_u64(char *buf, size_t cap, size_t *out_len, uint64_t v) {
  if (cap < 24)
    return -EINVAL;
  char tmp[24];
  int n = 0;
  if (v == 0) {
    tmp[n++] = '0';
  } else {
    while (v) {
      tmp[n++] = (char)('0' + (v % 10));
      v /= 10;
    }
  }
  size_t o = 0;
  while (n > 0)
    buf[o++] = tmp[--n];
  buf[o++] = '\n';
  *out_len = o;
  return 0;
}

// ---------------------------------------------------------------------------
// kernel/pid_max
// ---------------------------------------------------------------------------
static uint32_t g_pid_max = 4194304; // Linux default
static int sysctl_pid_max_read(char *buf, size_t cap, size_t *out_len) {
  return emit_u64(buf, cap, out_len, g_pid_max);
}
static int sysctl_pid_max_write(const char *buf, size_t len) {
  uint64_t v;
  if (parse_u64_simple(buf, len, &v) != 0)
    return -EINVAL;
  if (v == 0 || v > 0x7FFFFFFFULL)
    return -EINVAL;
  g_pid_max = (uint32_t)v;
  return 0;
}

// ---------------------------------------------------------------------------
// kernel/overflowuid y overflowgid: id que se ve para los no mapeados en un
// userns. bubblewrap (Flatpak) se niega a arrancar si faltan.
static int sysctl_overflowid_read(char *buf, size_t cap, size_t *out_len) {
  return emit_u64(buf, cap, out_len, 65534);
}

// ---------------------------------------------------------------------------
// kernel/threads-max
// ---------------------------------------------------------------------------
static uint32_t g_threads_max = 65536;
static int sysctl_threads_max_read(char *buf, size_t cap, size_t *out_len) {
  return emit_u64(buf, cap, out_len, g_threads_max);
}
static int sysctl_threads_max_write(const char *buf, size_t len) {
  uint64_t v;
  if (parse_u64_simple(buf, len, &v) != 0)
    return -EINVAL;
  if (v == 0 || v > 0x7FFFFFFFULL)
    return -EINVAL;
  g_threads_max = (uint32_t)v;
  return 0;
}

// ---------------------------------------------------------------------------
// kernel/osrelease — read-only. Debe coincidir con uname().
// ---------------------------------------------------------------------------
static int sysctl_osrelease_read(char *buf, size_t cap, size_t *out_len) {
  static const char v[] = "0.1.0\n";
  size_t n = sizeof(v) - 1;
  if (cap < n)
    return -EINVAL;
  memcpy(buf, v, n);
  *out_len = n;
  return 0;
}

// kernel/ostype y kernel/version — read-only. Igual que uname -s / uname -v:
// AuroraOS no es Linux; la compatibilidad con Linux es una capa del kernel.
static int sysctl_const_read(const char *v, char *buf, size_t cap,
                             size_t *out_len) {
  size_t n = strlen(v);
  if (cap < n)
    return -EINVAL;
  memcpy(buf, v, n);
  *out_len = n;
  return 0;
}
static int sysctl_ostype_read(char *buf, size_t cap, size_t *out_len) {
  return sysctl_const_read("Aurora\n", buf, cap, out_len);
}
static int sysctl_kversion_read(char *buf, size_t cap, size_t *out_len) {
  return sysctl_const_read("AuroraOS 0.1.0\n", buf, cap, out_len);
}

// ---------------------------------------------------------------------------
// kernel/random/boot_id — se genera una vez en el primer read.
// ---------------------------------------------------------------------------
static char g_boot_id[37] = {0};
static void gen_uuid_like(char out[37], uint64_t salt) {
  static const char hex[] = "0123456789abcdef";
  for (int i = 0; i < 36; i++) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      out[i] = '-';
      continue;
    }
    uint64_t r = random_u64() ^ salt;
    out[i] = hex[r & 0xF];
  }
  out[36] = '\0';
}
static int sysctl_boot_id_read(char *buf, size_t cap, size_t *out_len) {
  if (cap < 37)
    return -EINVAL;
  if (g_boot_id[0] == 0)
    gen_uuid_like(g_boot_id, 0xB007B007CAFEBABEULL);
  memcpy(buf, g_boot_id, 36);
  buf[36] = '\n';
  *out_len = 37;
  return 0;
}

// ---------------------------------------------------------------------------
// kernel/random/uuid — se genera en cada read.
// ---------------------------------------------------------------------------
static int sysctl_uuid_read(char *buf, size_t cap, size_t *out_len) {
  if (cap < 37)
    return -EINVAL;
  char u[37];
  gen_uuid_like(u, 0x5EED5EED5EED5EEDULL);
  memcpy(buf, u, 36);
  buf[36] = '\n';
  *out_len = 37;
  return 0;
}

// ---------------------------------------------------------------------------
// vm/overcommit_memory
// ---------------------------------------------------------------------------
static int32_t g_overcommit_memory = 0;
static int sysctl_overcommit_read(char *buf, size_t cap, size_t *out_len) {
  return emit_u64(buf, cap, out_len, (uint64_t)g_overcommit_memory);
}
static int sysctl_overcommit_write(const char *buf, size_t len) {
  uint64_t v;
  if (parse_u64_simple(buf, len, &v) != 0)
    return -EINVAL;
  if (v > 2)
    return -EINVAL;
  g_overcommit_memory = (int32_t)v;
  return 0;
}

// ---------------------------------------------------------------------------
// vm/max_map_count
// ---------------------------------------------------------------------------
static uint32_t g_max_map_count = 65530; // Linux default
static int sysctl_max_map_count_read(char *buf, size_t cap, size_t *out_len) {
  return emit_u64(buf, cap, out_len, g_max_map_count);
}
static int sysctl_max_map_count_write(const char *buf, size_t len) {
  uint64_t v;
  if (parse_u64_simple(buf, len, &v) != 0)
    return -EINVAL;
  if (v == 0 || v > 0x7FFFFFFFULL)
    return -EINVAL;
  g_max_map_count = (uint32_t)v;
  return 0;
}

// user/max_user_namespaces [S7]
static int sysctl_max_userns_read(char *buf, size_t cap, size_t *out_len) {
  return emit_u64(buf, cap, out_len, (uint64_t)(g_max_userns < 0 ? 0 : g_max_userns));
}
static int sysctl_max_userns_write(const char *buf, size_t len) {
  uint64_t v;
  if (parse_u64_simple(buf, len, &v) != 0 || v > 1000000)
    return -EINVAL;
  g_max_userns = (int)v;
  return 0;
}

// vm/swap_low_pct — porcentaje del total (0..90).
static int sysctl_swap_low_read(char *buf, size_t cap, size_t *out_len) {
  uint32_t v = swap_get_low_pct();
  int n = 0;
  if (cap < 4)
    return -EINVAL;
  if (v >= 10)
    buf[n++] = '0' + (v / 10);
  buf[n++] = '0' + (v % 10);
  buf[n++] = '\n';
  *out_len = n;
  return 0;
}
static int sysctl_swap_low_write(const char *buf, size_t len) {
  int v = 0, seen = 0;
  for (size_t i = 0; i < len; i++) {
    char c = buf[i];
    if (c >= '0' && c <= '9') {
      v = v * 10 + (c - '0');
      seen = 1;
      if (v > 90)
        v = 90;
    } else if (seen)
      break;
  }
  if (!seen)
    return -EINVAL;
  swap_set_low_pct((uint32_t)v);
  LOG_INFO("[SYSCTL] vm.swap_low_pct = %d", v);
  return 0;
}

static int sysctl_swap_high_read(char *buf, size_t cap, size_t *out_len) {
  uint32_t v = swap_get_high_pct();
  int n = 0;
  if (cap < 4)
    return -EINVAL;
  if (v >= 10)
    buf[n++] = '0' + (v / 10);
  buf[n++] = '0' + (v % 10);
  buf[n++] = '\n';
  *out_len = n;
  return 0;
}
static int sysctl_swap_high_write(const char *buf, size_t len) {
  int v = 0, seen = 0;
  for (size_t i = 0; i < len; i++) {
    char c = buf[i];
    if (c >= '0' && c <= '9') {
      v = v * 10 + (c - '0');
      seen = 1;
      if (v > 95)
        v = 95;
    } else if (seen)
      break;
  }
  if (!seen)
    return -EINVAL;
  swap_set_high_pct((uint32_t)v);
  LOG_INFO("[SYSCTL] vm.swap_high_pct = %d", v);
  return 0;
}

// ---------------------------------------------------------------------------
// Endurecimiento: kernel/kptr_restrict, kernel/dmesg_restrict, vm/mmap_min_addr
// ---------------------------------------------------------------------------
int g_kptr_restrict = 1;
int g_dmesg_restrict = 0;
int g_aslr_mode = 2;
uint64_t g_mmap_min_addr = 0x10000; // 64 KiB, como Linux

int kptr_visible(void) {
  if (g_kptr_restrict == 0)
    return 1;
  if (g_kptr_restrict >= 2)
    return 0;
  return capable(CAP_SYSLOG);
}

static int sysctl_kptr_read(char *buf, size_t cap, size_t *out_len) {
  return emit_u64(buf, cap, out_len, (uint64_t)g_kptr_restrict);
}
static int sysctl_kptr_write(const char *buf, size_t len) {
  uint64_t v;
  if (parse_u64_simple(buf, len, &v) != 0 || v > 2)
    return -EINVAL;
  // Como en Linux, quien ya oculta punteros no puede volver a mostrarlos sin
  // CAP_SYS_ADMIN (el acceso al fichero ya lo limita a root, esto es defensa extra).
  if ((int)v < g_kptr_restrict && !capable(CAP_SYS_ADMIN))
    return -EPERM;
  g_kptr_restrict = (int)v;
  return 0;
}
static int sysctl_aslr_read(char *buf, size_t cap, size_t *out_len) {
  return emit_u64(buf, cap, out_len, (uint64_t)g_aslr_mode);
}
static int sysctl_aslr_write(const char *buf, size_t len) {
  uint64_t v;
  if (parse_u64_simple(buf, len, &v) != 0 || v > 2)
    return -EINVAL;
  g_aslr_mode = (int)v; // afecta a los procesos que se creen o hagan exec despues
  return 0;
}
static int sysctl_dmesg_read(char *buf, size_t cap, size_t *out_len) {
  return emit_u64(buf, cap, out_len, (uint64_t)g_dmesg_restrict);
}
static int sysctl_dmesg_write(const char *buf, size_t len) {
  uint64_t v;
  if (parse_u64_simple(buf, len, &v) != 0 || v > 1)
    return -EINVAL;
  g_dmesg_restrict = (int)v;
  return 0;
}
static int sysctl_mmap_min_read(char *buf, size_t cap, size_t *out_len) {
  return emit_u64(buf, cap, out_len, g_mmap_min_addr);
}
static int sysctl_mmap_min_write(const char *buf, size_t len) {
  uint64_t v;
  if (parse_u64_simple(buf, len, &v) != 0 || v > 0x100000000ULL)
    return -EINVAL;
  g_mmap_min_addr = v;
  return 0;
}

// vm/cow_spill — paso a disco de la raiz viva (escribir la ruta del fichero).
static int sysctl_cow_spill_read(char *buf, size_t cap, size_t *out_len) {
  uint64_t r = 0, d = 0;
  int st = blkcow_spill_state(&r, &d);
  const char *m = st > 0 ? "on" : (st == 0 ? "off" : "none");
  size_t n = 0;
  while (m[n] && n + 1 < cap) {
    buf[n] = m[n];
    n++;
  }
  if (n + 1 < cap)
    buf[n++] = '\n';
  *out_len = n;
  return 0;
}
static int sysctl_cow_spill_write(const char *buf, size_t len) {
  char path[256];
  if (len == 0 || len >= sizeof(path) || buf[0] != '/')
    return -EINVAL;
  memcpy(path, buf, len);
  path[len] = '\0';
  return blkcow_set_spill(path);
}

// ---------------------------------------------------------------------------
// Tabla
// ---------------------------------------------------------------------------
static int sysctl_inotify_watches_read(char *buf, size_t cap, size_t *out_len) {
  return emit_u64(buf, cap, out_len, 65536);
}
static int sysctl_inotify_instances_read(char *buf, size_t cap,
                                         size_t *out_len) {
  return emit_u64(buf, cap, out_len, 128);
}
static int sysctl_inotify_events_read(char *buf, size_t cap, size_t *out_len) {
  return emit_u64(buf, cap, out_len, 16384);
}

// 2 = desactivado para todos (ver k_io_uring_off en syscall.c).
static int sysctl_io_uring_read(char *buf, size_t cap, size_t *out_len) {
  return emit_u64(buf, cap, out_len, 2);
}

static const sysctl_entry_t g_entries[] = {
    {"kernel/io_uring_disabled", 0444, sysctl_io_uring_read, NULL},
    {"fs/inotify/max_user_watches", 0444, sysctl_inotify_watches_read, NULL},
    {"fs/inotify/max_user_instances", 0444, sysctl_inotify_instances_read,
     NULL},
    {"fs/inotify/max_queued_events", 0444, sysctl_inotify_events_read, NULL},
    {"kernel/hostname", 0644, sysctl_hostname_read, sysctl_hostname_write},
    {"kernel/printk", 0644, sysctl_printk_read, sysctl_printk_write},
    {"kernel/printk", 0644, sysctl_printk_read, sysctl_printk_write},
    {"kernel/kptr_restrict", 0644, sysctl_kptr_read, sysctl_kptr_write},
    {"kernel/randomize_va_space", 0644, sysctl_aslr_read, sysctl_aslr_write},
    {"kernel/dmesg_restrict", 0644, sysctl_dmesg_read, sysctl_dmesg_write},
    {"vm/mmap_min_addr", 0644, sysctl_mmap_min_read, sysctl_mmap_min_write},
    {"kernel/pid_max", 0644, sysctl_pid_max_read, sysctl_pid_max_write},
    {"kernel/threads-max", 0644, sysctl_threads_max_read,
     sysctl_threads_max_write},
    {"kernel/overflowuid", 0444, sysctl_overflowid_read, NULL},
    {"kernel/overflowgid", 0444, sysctl_overflowid_read, NULL},
    {"kernel/osrelease", 0444, sysctl_osrelease_read, NULL},
    {"kernel/ostype", 0444, sysctl_ostype_read, NULL},
    {"kernel/version", 0444, sysctl_kversion_read, NULL},
    {"kernel/random/uuid", 0444, sysctl_uuid_read, NULL},
    {"kernel/random/boot_id", 0444, sysctl_boot_id_read, NULL},
    {"vm/overcommit_memory", 0644, sysctl_overcommit_read,
     sysctl_overcommit_write},
    {"vm/max_map_count", 0644, sysctl_max_map_count_read,
     sysctl_max_map_count_write},
    {"user/max_user_namespaces", 0644, sysctl_max_userns_read,
     sysctl_max_userns_write},
    {"vm/swap_low_pct", 0644, sysctl_swap_low_read, sysctl_swap_low_write},
    {"vm/swap_high_pct", 0644, sysctl_swap_high_read, sysctl_swap_high_write},
    {"vm/cow_spill", 0644, sysctl_cow_spill_read, sysctl_cow_spill_write},
};
#define SYSCTL_N (sizeof(g_entries) / sizeof(g_entries[0]))

void sysctl_init(void) {
  // Interruptores de arranque (aurora.conf: cmdline=...): sec.kptr_restrict=N,
  // sec.dmesg_restrict=N, sec.mmap_min_addr=bytes. Vuelta atras sin recompilar.
  char v[24] = {0};
  uint64_t n;
  if (cmdline_get("sec.kptr_restrict", v, sizeof(v)) == 1 &&
      parse_u64_simple(v, strlen(v), &n) == 0 && n <= 2)
    g_kptr_restrict = (int)n;
  if (cmdline_get("sec.aslr", v, sizeof(v)) == 1 &&
      parse_u64_simple(v, strlen(v), &n) == 0 && n <= 2)
    g_aslr_mode = (int)n;
  if (cmdline_get("sec.dmesg_restrict", v, sizeof(v)) == 1 &&
      parse_u64_simple(v, strlen(v), &n) == 0 && n <= 1)
    g_dmesg_restrict = (int)n;
  if (cmdline_get("sec.mmap_min_addr", v, sizeof(v)) == 1 &&
      parse_u64_simple(v, strlen(v), &n) == 0 && n <= 0x100000000ULL)
    g_mmap_min_addr = n;
  LOG_INFO("[SEC] aslr=%d kptr_restrict=%d dmesg_restrict=%d mmap_min_addr=0x%lx",
           g_aslr_mode, g_kptr_restrict, g_dmesg_restrict, (unsigned long)g_mmap_min_addr);
  LOG_INFO("[SYSCTL] %u entradas registradas", (unsigned)SYSCTL_N);
}

const sysctl_entry_t *sysctl_lookup(const char *path_after_sys) {
  if (!path_after_sys)
    return NULL;
  for (size_t i = 0; i < SYSCTL_N; i++) {
    if (strcmp(g_entries[i].path, path_after_sys) == 0)
      return &g_entries[i];
  }
  return NULL;
}

int sysctl_count(void) { return (int)SYSCTL_N; }
const sysctl_entry_t *sysctl_get(int index) {
  if (index < 0 || index >= (int)SYSCTL_N)
    return NULL;
  return &g_entries[index];
}