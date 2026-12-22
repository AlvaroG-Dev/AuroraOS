// kernel/plog.c
#include "plog.h"
#include "../bootloader/include/persist_log.h"
#include "klog.h"
#include "paging.h"
#include "string.h"
#include "heap.h"

static struct plog_header *g_cur;
static struct plog_header *g_prev;
char g_loader_initrd[1024]; // lineas "[BOOT] initrd:" del cargador en este arranque

void plog_attach(uint64_t base, uint64_t size) {
  if (!base || size < 2 * PLOG_SLOT_SIZE)
    return;
  struct plog_header *cur = (struct plog_header *)phys_to_virt(base);
  struct plog_header *prev =
      (struct plog_header *)phys_to_virt(base + PLOG_SLOT_SIZE);
  if (!plog_valid(cur))
    return; // el bootloader no la dejo inicializada

  if (plog_valid(prev) && plog_len(prev) > 0)
    g_prev = prev;
  LOG_INFO("[PLOG] region %p (boot #%lu), log anterior: %lu bytes",
           (void *)base, (unsigned long)cur->boot_seq,
           (unsigned long)(g_prev ? plog_len(g_prev) : 0));

  // Lineas del cargador UEFI sobre el initrd de ESTE arranque (relecturas,
  // danos): /proc/lkpi_boot las muestra.
  {
    static uint8_t lin[PLOG_SLOT_SIZE];
    uint32_t n = plog_linear(cur, lin, sizeof(lin));
    size_t o = 0;
    for (uint32_t i = 0; i < n;) {
      uint32_t e = i;
      while (e < n && lin[e] != '\n')
        e++;
      int hit = 0;
      for (uint32_t k = i; k + 14 <= e && !hit; k++)
        hit = !memcmp(lin + k, "[BOOT] initrd:", 14);
      if (hit && o + (e - i) + 2 < sizeof(g_loader_initrd)) {
        memcpy(g_loader_initrd + o, lin + i, e - i);
        o += e - i;
        g_loader_initrd[o++] = '\n';
      }
      i = e + 1;
    }
    g_loader_initrd[o] = 0;
  }

  // Volcar lo que klog ya tiene (todo lo anterior a este punto).
  static char tmp[16384]; // >= KLOG_RING_SIZE
  size_t n = klog_peek(tmp, sizeof(tmp));
  if (n > klog_size())
    n = klog_size();
  g_cur = cur;
  for (size_t i = 0; i < n; i++)
    plog_putc(tmp[i]);
}

void plog_putc(char c) {
  struct plog_header *h = g_cur;
  if (!h || c == '\r')
    return;
  plog_data(h)[h->head] = (uint8_t)c;
  uint32_t nh = h->head + 1;
  h->head = nh >= h->capacity ? 0 : nh;
  h->total++;
}

int plog_ensure_buffer(void) {
  if (g_cur)
    return 0;
  size_t sz = PLOG_SLOT_SIZE;
  struct plog_header *h = (struct plog_header *)kmalloc(sz);
  if (!h)
    return -1;
  plog_init(h, 0);
  g_cur = h;
  static char tmp[16384];
  size_t n = klog_peek(tmp, sizeof(tmp));
  for (size_t i = 0; i < n; i++)
    plog_putc(tmp[i]);
  return 0;
}

size_t plog_cur_read(uint64_t *pos, char *out, size_t max) {
  struct plog_header *h = g_cur;
  if (!h)
    return 0;
  uint64_t total = h->total;
  if (total > h->capacity && *pos < total - h->capacity)
    *pos = total - h->capacity;
  if (*pos >= total)
    return 0;
  uint64_t avail = total - *pos;
  size_t n = avail < max ? (size_t)avail : max;
  uint32_t cap = h->capacity;
  uint32_t p = (uint32_t)(*pos % cap);
  for (size_t i = 0; i < n; i++) {
    out[i] = (char)plog_data(h)[p];
    if (++p >= cap)
      p = 0;
  }
  *pos += n;
  return n;
}

size_t plog_prev_len(void) { return g_prev ? plog_len(g_prev) : 0; }

size_t plog_prev_read(char *out, size_t max) {
  if (!g_prev)
    return 0;
  return plog_linear(g_prev, (uint8_t *)out, max > 0xFFFFFFFFu ? 0xFFFFFFFFu
                                                               : (uint32_t)max);
}
