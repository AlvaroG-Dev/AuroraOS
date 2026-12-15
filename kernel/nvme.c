// kernel/nvme.c — driver NVMe (PCIe) del kernel.
//
// Un controlador NVMe = un par de colas de administración (polling, solo en el
// arranque) y una cola de E/S de 64 entradas con interrupción MSI/MSI-X
// (vector único). Cada namespace activo es un disco `nvmeXnY` en el block
// layer; las particiones salen como `nvmeXnYpZ` (ver part.c).
//
// Diseño:
//  - Sin bounce buffer: los PRP apuntan directamente a las páginas del buffer
//    del bio (PRP1 + PRP2 o lista PRP de una página por slot).
//  - Hasta 63 comandos en vuelo; cada bio se parte en comandos de como mucho
//    min(MDTS, 512 KiB) y avanza de uno en uno (los bios de distintos hilos
//    se solapan entre sí).
//  - La E/S es asíncrona (-EINPROGRESS): bio_endio se llama desde la IRQ.
//  - Un hilo de vigilancia revisa la cola cuando hay comandos en vuelo, por si
//    se pierde una interrupción (y como único mecanismo si no hay MSI).
//  - FLUSH solo cuando el block layer lo pide (BIO_FLUSH): las escrituras
//    normales no vacían la caché del disco.
//
// Límites conocidos: una sola cola de E/S (no hace falta más con un bus de
// escritura único), sin PSU/APST/hotplug, sin reset del controlador si se cuelga
// (los bios fallan por tiempo agotado a los 30 s).

#include "apic.h"
#include "block.h"
#include "heap.h"
#include "idt.h"
#include "klog.h"
#include "kthread.h"
#include "paging.h"
#include "pci.h"
#include "pmm.h"
#include "sched.h"
#include "spinlock.h"
#include "string.h"
#include "wait.h"

// ---------------------------------------------------------------------------
// Registros y formatos (NVM Express Base Specification 1.4)
// ---------------------------------------------------------------------------
#define NVME_REG_CAP 0x00
#define NVME_REG_VS 0x08
#define NVME_REG_INTMS 0x0C
#define NVME_REG_INTMC 0x10
#define NVME_REG_CC 0x14
#define NVME_REG_CSTS 0x1C
#define NVME_REG_AQA 0x24
#define NVME_REG_ASQ 0x28
#define NVME_REG_ACQ 0x30
#define NVME_DB_BASE 0x1000

#define NVME_CC_EN (1u << 0)
#define NVME_CSTS_RDY (1u << 0)
#define NVME_CSTS_CFS (1u << 1)

#define NVME_ADMIN_DELETE_SQ 0x00
#define NVME_ADMIN_CREATE_SQ 0x01
#define NVME_ADMIN_DELETE_CQ 0x04
#define NVME_ADMIN_CREATE_CQ 0x05
#define NVME_ADMIN_IDENTIFY 0x06
#define NVME_ADMIN_SET_FEATURES 0x09

#define NVME_CMD_FLUSH 0x00
#define NVME_CMD_WRITE 0x01
#define NVME_CMD_READ 0x02

#define NVME_QD 64u            // entradas por cola
#define NVME_SLOTS (NVME_QD - 1) // comandos de E/S en vuelo como máximo
#define NVME_POOL 1024u        // contextos de bio
#define NVME_MAX_XFER (512u * 1024u)
#define NVME_MAX_CTRL 4
#define NVME_MAX_NS 8
#define NVME_IO_TIMEOUT_MS 30000u

typedef struct {
  uint32_t cdw0; // opcode | cid << 16
  uint32_t nsid;
  uint32_t cdw2, cdw3;
  uint64_t mptr;
  uint64_t prp1, prp2;
  uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
} __attribute__((packed)) nvme_sqe_t;

typedef struct {
  uint32_t dw0, dw1;
  uint16_t sqhd, sqid;
  uint16_t cid;
  uint16_t status; // bit 0 = phase, 15:1 = estado
} __attribute__((packed)) nvme_cqe_t;

_Static_assert(sizeof(nvme_sqe_t) == 64, "SQE de 64 bytes");
_Static_assert(sizeof(nvme_cqe_t) == 16, "CQE de 16 bytes");

struct nvme_ctrl;

typedef struct nvme_ns {
  block_device_t bdev;
  struct nvme_ctrl *c;
  uint32_t nsid;
} nvme_ns_t;

// Un bio en curso.
typedef struct nvme_ctx {
  struct nvme_ctx *next; // lista libre / pendientes
  bio_t *bio;
  nvme_ns_t *ns;
  uint32_t done;  // sectores ya completados
  uint32_t chunk; // sectores del comando en vuelo
  int slot;
  uint64_t t0; // TSC al lanzar
} nvme_ctx_t;

typedef struct nvme_ctrl {
  int index;
  int ready;
  int dead;
  pci_device_t pci;
  volatile uint8_t *regs;
  uint64_t regs_phys;
  uint32_t db_stride; // bytes entre doorbells
  uint32_t max_xfer;  // bytes por comando

  // Administración (solo se usa con polling durante el arranque).
  nvme_sqe_t *asq;
  nvme_cqe_t *acq;
  uint64_t asq_phys, acq_phys;
  uint16_t a_tail, a_head;
  uint8_t a_phase;

  // E/S.
  nvme_sqe_t *sq;
  nvme_cqe_t *cq;
  uint64_t sq_phys, cq_phys;
  uint16_t sq_tail, cq_head;
  uint8_t cq_phase;
  spinlock_t lock;
  uint64_t slot_free; // bit i = slot i libre
  nvme_ctx_t *slot_ctx[NVME_QD];
  uint64_t *prp[NVME_QD];
  uint64_t prp_phys[NVME_QD];
  nvme_ctx_t *pend_head, *pend_tail;
  nvme_ctx_t *free_ctx;
  nvme_ctx_t *pool;
  int inflight;
  uint64_t last_progress; // tick del último comando completado/lanzado
  int msi;
  uint8_t vector;

  uint64_t n_cmds, n_bytes, n_errors, n_irq, n_poll, lat_cyc, lat_n;
  nvme_ns_t *ns[NVME_MAX_NS];
  int nns;
} nvme_ctrl_t;

static nvme_ctrl_t *g_ctrl[NVME_MAX_CTRL];
static int g_nctrl;
static int g_watch_started;
static wait_queue_t g_watch_wq;

static inline uint32_t rd32(const nvme_ctrl_t *c, uint32_t off) {
  return *(volatile uint32_t *)(c->regs + off);
}
static inline void wr32(const nvme_ctrl_t *c, uint32_t off, uint32_t v) {
  *(volatile uint32_t *)(c->regs + off) = v;
}
static inline uint64_t rd64(const nvme_ctrl_t *c, uint32_t off) {
  uint64_t lo = rd32(c, off);
  uint64_t hi = rd32(c, off + 4);
  return lo | (hi << 32);
}
static inline void wr64(const nvme_ctrl_t *c, uint32_t off, uint64_t v) {
  wr32(c, off, (uint32_t)v);
  wr32(c, off + 4, (uint32_t)(v >> 32));
}
static inline void db_write(const nvme_ctrl_t *c, uint32_t qid, int is_cq,
                            uint32_t val) {
  wr32(c, NVME_DB_BASE + (2u * qid + (is_cq ? 1u : 0u)) * c->db_stride, val);
}

static bool nvme_never(void *arg) {
  (void)arg;
  return false;
}

static void nvme_sleep_ms(uint32_t ms) {
  wait_queue_t wq;
  wait_queue_init(&wq);
  wait_event_timeout(&wq, nvme_never, NULL, ms);
}

// ---------------------------------------------------------------------------
// Memoria DMA
// ---------------------------------------------------------------------------
static void *nvme_dma_page(uint64_t *phys) {
  uint64_t p = pmm_alloc_page();
  if (!p)
    return NULL;
  void *v = phys_to_virt(p);
  memset(v, 0, PAGE_SIZE);
  *phys = p;
  return v;
}

// ---------------------------------------------------------------------------
// Comandos de administración (polling)
// ---------------------------------------------------------------------------
static int nvme_admin(nvme_ctrl_t *c, uint8_t opc, uint32_t nsid,
                      uint64_t prp1, uint32_t cdw10, uint32_t cdw11,
                      uint32_t *res) {
  nvme_sqe_t *e = &c->asq[c->a_tail];
  memset(e, 0, sizeof(*e));
  uint16_t cid = c->a_tail;
  e->cdw0 = opc | ((uint32_t)cid << 16);
  e->nsid = nsid;
  e->prp1 = prp1;
  e->cdw10 = cdw10;
  e->cdw11 = cdw11;
  c->a_tail = (uint16_t)((c->a_tail + 1) % NVME_QD);
  __sync_synchronize();
  db_write(c, 0, 0, c->a_tail);

  uint64_t t0 = sched_get_ticks();
  for (;;) {
    volatile nvme_cqe_t *q = &c->acq[c->a_head];
    if ((q->status & 1) == c->a_phase) {
      uint16_t st = (uint16_t)(q->status >> 1);
      if (res)
        *res = q->dw0;
      c->a_head = (uint16_t)((c->a_head + 1) % NVME_QD);
      if (c->a_head == 0)
        c->a_phase ^= 1;
      db_write(c, 0, 1, c->a_head);
      return st ? -EIO : 0;
    }
    if (sched_get_ticks() - t0 > 5000) {
      LOG_ERR("[NVMe%d] admin cmd 0x%02x: tiempo agotado", c->index, opc);
      return -ETIMEDOUT;
    }
    sched_yield();
  }
}

static int nvme_wait_rdy(nvme_ctrl_t *c, uint32_t want, uint32_t timeout_ms) {
  uint64_t t0 = sched_get_ticks();
  while (((rd32(c, NVME_REG_CSTS) & NVME_CSTS_RDY) != 0) != (want != 0)) {
    if (sched_get_ticks() - t0 > timeout_ms)
      return -ETIMEDOUT;
    sched_yield();
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Cola de E/S
// ---------------------------------------------------------------------------
static nvme_ctx_t *ctx_get_locked(nvme_ctrl_t *c) {
  nvme_ctx_t *x = c->free_ctx;
  if (x)
    c->free_ctx = x->next;
  return x;
}
static void ctx_put_locked(nvme_ctrl_t *c, nvme_ctx_t *x) {
  x->bio = NULL;
  x->next = c->free_ctx;
  c->free_ctx = x;
}

// Con c->lock tomado. 1 = comando lanzado, 0 = sin slot libre.
static int nvme_issue_locked(nvme_ctrl_t *c, nvme_ctx_t *x) {
  if (!c->slot_free)
    return 0;
  int s = __builtin_ctzll(c->slot_free);
  c->slot_free &= ~(1ull << s);

  bio_t *bio = x->bio;
  uint32_t ss = x->ns->bdev.sector_size;
  nvme_sqe_t *e = &c->sq[c->sq_tail];
  memset(e, 0, sizeof(*e));
  e->cdw0 = ((uint32_t)s << 16);
  e->nsid = x->ns->nsid;

  if (bio->op == BIO_FLUSH) {
    e->cdw0 |= NVME_CMD_FLUSH;
    x->chunk = 0;
  } else {
    uint32_t left = bio->count - x->done;
    uint32_t maxs = c->max_xfer / ss;
    uint32_t n = left < maxs ? left : maxs;
    x->chunk = n;
    uint64_t lba = bio->lba + x->done;
    e->cdw0 |= (bio->op == BIO_READ) ? NVME_CMD_READ : NVME_CMD_WRITE;
    e->cdw10 = (uint32_t)lba;
    e->cdw11 = (uint32_t)(lba >> 32);
    e->cdw12 = n - 1; // NLB (0-based)

    uint64_t virt = (uint64_t)(uintptr_t)bio->buf + (uint64_t)x->done * ss;
    uint32_t bytes = n * ss;
    uint32_t first = PAGE_SIZE - (uint32_t)(virt & (PAGE_SIZE - 1));
    if (first > bytes)
      first = bytes;
    e->prp1 = paging_get_phys(virt);
    if (bytes > first) {
      uint32_t rest = bytes - first;
      uint32_t npg = (rest + PAGE_SIZE - 1) / PAGE_SIZE;
      uint64_t v = virt + first; // alineada a página
      if (npg == 1) {
        e->prp2 = paging_get_phys(v);
      } else {
        uint64_t *list = c->prp[s];
        for (uint32_t i = 0; i < npg; i++)
          list[i] = paging_get_phys(v + (uint64_t)i * PAGE_SIZE);
        e->prp2 = c->prp_phys[s];
      }
    }
  }

  x->slot = s;
  x->t0 = __builtin_ia32_rdtsc();
  c->slot_ctx[s] = x;
  c->sq_tail = (uint16_t)((c->sq_tail + 1) % NVME_QD);
  c->inflight++;
  c->last_progress = sched_get_ticks();
  __sync_synchronize();
  db_write(c, 1, 0, c->sq_tail);
  return 1;
}

static void nvme_pend_push_locked(nvme_ctrl_t *c, nvme_ctx_t *x) {
  x->next = NULL;
  if (c->pend_tail)
    c->pend_tail->next = x;
  else
    c->pend_head = x;
  c->pend_tail = x;
}

// Lanza los contextos pendientes mientras queden slots (c->lock tomado).
static void nvme_kick_pending_locked(nvme_ctrl_t *c) {
  while (c->pend_head && c->slot_free) {
    nvme_ctx_t *x = c->pend_head;
    c->pend_head = x->next;
    if (!c->pend_head)
      c->pend_tail = NULL;
    x->next = NULL;
    nvme_issue_locked(c, x);
  }
}

// Procesa la cola de finalización. Se llama desde la IRQ y desde el vigilante.
static void nvme_process_cq(nvme_ctrl_t *c) {
  nvme_ctx_t *fin[NVME_QD];
  int errs[NVME_QD];
  int nfin = 0;

  unsigned long fl = spin_lock_irqsave(&c->lock);
  int moved = 0;
  for (;;) {
    volatile nvme_cqe_t *q = &c->cq[c->cq_head];
    if ((q->status & 1) != c->cq_phase)
      break;
    uint16_t cid = q->cid;
    uint16_t st = (uint16_t)(q->status >> 1);
    c->cq_head = (uint16_t)((c->cq_head + 1) % NVME_QD);
    if (c->cq_head == 0)
      c->cq_phase ^= 1;
    moved = 1;
    if (cid >= NVME_SLOTS || !c->slot_ctx[cid])
      continue; // finalización de algo que ya no esperamos
    nvme_ctx_t *x = c->slot_ctx[cid];
    c->slot_ctx[cid] = NULL;
    c->slot_free |= 1ull << cid;
    c->inflight--;
    c->n_cmds++;
    c->lat_cyc += __builtin_ia32_rdtsc() - x->t0;
    c->lat_n++;
    c->n_bytes += (uint64_t)x->chunk * x->ns->bdev.sector_size;
    if (st)
      c->n_errors++;
    fin[nfin] = x;
    errs[nfin] = st;
    nfin++;
  }
  if (moved) {
    db_write(c, 1, 1, c->cq_head);
    c->last_progress = sched_get_ticks();
  }

  // Los bios que no han terminado siguen con su siguiente trozo; los demás se
  // completan fuera del cerrojo.
  nvme_ctx_t *done_list[NVME_QD];
  int ndone = 0;
  for (int i = 0; i < nfin; i++) {
    nvme_ctx_t *x = fin[i];
    bio_t *bio = x->bio;
    if (errs[i]) {
      bio->error = -EIO;
      done_list[ndone++] = x;
      continue;
    }
    x->done += x->chunk;
    if (bio->op == BIO_FLUSH || x->done >= bio->count) {
      done_list[ndone++] = x;
      continue;
    }
    if (!nvme_issue_locked(c, x))
      nvme_pend_push_locked(c, x);
  }
  nvme_kick_pending_locked(c);
  spin_unlock_irqrestore(&c->lock, fl);

  for (int i = 0; i < ndone; i++) {
    nvme_ctx_t *x = done_list[i];
    bio_t *bio = x->bio;
    int err = bio->error;
    fl = spin_lock_irqsave(&c->lock);
    ctx_put_locked(c, x);
    spin_unlock_irqrestore(&c->lock, fl);
    bio_endio(bio, err);
  }
}

static void nvme_irq(nvme_ctrl_t *c) {
  if (c && c->ready) {
    c->n_irq++;
    nvme_process_cq(c);
  }
}

#define NVME_MSI_TRAMP(n)                                                      \
  static void nvme_msi##n(void) { nvme_irq(g_ctrl[n]); }
NVME_MSI_TRAMP(0)
NVME_MSI_TRAMP(1)
NVME_MSI_TRAMP(2)
NVME_MSI_TRAMP(3)
static void (*const g_msi_tramp[NVME_MAX_CTRL])(void) = {nvme_msi0, nvme_msi1,
                                                          nvme_msi2, nvme_msi3};

// ---------------------------------------------------------------------------
// block_ops_t
// ---------------------------------------------------------------------------
static int nvme_submit(block_device_t *bdev, bio_t *bio) {
  nvme_ns_t *ns = (nvme_ns_t *)bdev->private_data;
  nvme_ctrl_t *c = ns ? ns->c : NULL;
  if (!c || c->dead || !c->ready)
    return -ENODEV;

  unsigned long fl = spin_lock_irqsave(&c->lock);
  nvme_ctx_t *x = ctx_get_locked(c);
  if (!x) {
    spin_unlock_irqrestore(&c->lock, fl);
    return -ENOMEM;
  }
  x->bio = bio;
  x->ns = ns;
  x->done = 0;
  x->chunk = 0;
  bio->error = 0;
  if (!nvme_issue_locked(c, x))
    nvme_pend_push_locked(c, x);
  spin_unlock_irqrestore(&c->lock, fl);
  wake_up_all(&g_watch_wq);
  return -EINPROGRESS;
}

static void nvme_flush_stub(block_device_t *bdev) { (void)bdev; }

static void nvme_dump(block_device_t *bdev) {
  nvme_ns_t *ns = (nvme_ns_t *)bdev->private_data;
  if (!ns)
    return;
  nvme_ctrl_t *c = ns->c;
  LOG_INFO("    NVMe%d nsid=%u: %lu comandos, %lu KiB, %lu errores, en vuelo %d%s, "
           "irq %lu, sondeos %lu",
           c->index, ns->nsid, (unsigned long)c->n_cmds,
           (unsigned long)(c->n_bytes / 1024), (unsigned long)c->n_errors,
           c->inflight, c->msi ? " (MSI)" : " (polling)", (unsigned long)c->n_irq,
           (unsigned long)c->n_poll);
}

static block_ops_t nvme_ops = {
    .submit = nvme_submit,
    .flush = nvme_flush_stub,
    .dump = nvme_dump,
};

// ---------------------------------------------------------------------------
// Vigilante: revisa la cola con comandos en vuelo (IRQ perdida / sin MSI) y
// falla los que llevan demasiado sin respuesta.
// ---------------------------------------------------------------------------
static int nvme_watch_task(void *arg) {
  (void)arg;
  for (;;) {
    int busy = 0, need_fast = 0;
    for (int i = 0; i < g_nctrl; i++) {
      nvme_ctrl_t *c = g_ctrl[i];
      if (!c || !c->ready || c->dead)
        continue;
      if (c->inflight > 0 || c->pend_head) {
        busy = 1;
        if (!c->msi)
          need_fast = 1;
        c->n_poll++;
        nvme_process_cq(c);
        if (sched_get_ticks() - c->last_progress > NVME_IO_TIMEOUT_MS &&
            c->inflight > 0) {
          LOG_ERR("[NVMe%d] %d comandos sin respuesta en %u ms: controlador "
                  "dado por perdido",
                  c->index, c->inflight, NVME_IO_TIMEOUT_MS);
          // Fallar lo que esté en vuelo para no colgar a los llamantes.
          nvme_ctx_t *drop[NVME_QD];
          int nd = 0;
          unsigned long fl = spin_lock_irqsave(&c->lock);
          c->dead = 1;
          for (uint32_t s = 0; s < NVME_SLOTS; s++)
            if (c->slot_ctx[s]) {
              drop[nd++] = c->slot_ctx[s];
              c->slot_ctx[s] = NULL;
            }
          while (c->pend_head) {
            nvme_ctx_t *x = c->pend_head;
            c->pend_head = x->next;
            drop[nd++] = x;
          }
          c->pend_tail = NULL;
          c->inflight = 0;
          spin_unlock_irqrestore(&c->lock, fl);
          for (int k = 0; k < nd; k++)
            bio_endio(drop[k]->bio, -EIO);
        }
      }
    }
    static uint64_t last_stat;
    if (busy && sched_get_ticks() - last_stat > 3000) {
      last_stat = sched_get_ticks();
      for (int i = 0; i < g_nctrl; i++) {
        nvme_ctrl_t *c = g_ctrl[i];
        uint64_t f = klog_get_tsc_freq();
        if (c && c->lat_n && f)
          LOG_INFO("[NVMe%d] %lu cmds, %lu KiB, latencia media %lu us, irq %lu, "
                   "sondeos %lu, errores %lu",
                   c->index, (unsigned long)c->n_cmds,
                   (unsigned long)(c->n_bytes / 1024),
                   (unsigned long)(c->lat_cyc / c->lat_n * 1000000 / f),
                   (unsigned long)c->n_irq, (unsigned long)c->n_poll,
                   (unsigned long)c->n_errors);
        c->lat_cyc = c->lat_n = 0;
      }
    }
    if (busy)
      nvme_sleep_ms(need_fast ? 1 : 20);
    else
      wait_event_timeout(&g_watch_wq, nvme_never, NULL, 200);
  }
  return 0;
}

// ---------------------------------------------------------------------------
// Inicialización del controlador
// ---------------------------------------------------------------------------
static void nvme_fixstr(char *s, int n) {
  while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\0'))
    n--;
  s[n] = '\0';
}

static int nvme_register_ns(nvme_ctrl_t *c, uint32_t nsid, uint8_t *idbuf,
                            uint64_t idphys) {
  if (c->nns >= NVME_MAX_NS)
    return -ENOSPC;
  memset(idbuf, 0, PAGE_SIZE);
  if (nvme_admin(c, NVME_ADMIN_IDENTIFY, nsid, idphys, 0 /* CNS 0 */, 0, NULL))
    return -EIO;
  uint64_t nsze;
  memcpy(&nsze, idbuf, 8);
  uint8_t flbas = idbuf[26] & 0x0F;
  uint32_t lbaf;
  memcpy(&lbaf, idbuf + 128 + 4u * flbas, 4);
  uint32_t lbads = (lbaf >> 16) & 0xFF;
  if (nsze == 0 || lbads < 9 || lbads > 12) {
    LOG_WARN("[NVMe%d] ns %u ignorado (nsze=%lu lbads=%u)", c->index, nsid,
             (unsigned long)nsze, lbads);
    return -ENOTSUP;
  }

  nvme_ns_t *ns = kzalloc(sizeof(*ns));
  if (!ns)
    return -ENOMEM;
  ns->c = c;
  ns->nsid = nsid;
  snprintf(ns->bdev.name, sizeof(ns->bdev.name), "nvme%dn%u", c->index, nsid);
  ns->bdev.num_sectors = nsze;
  ns->bdev.sector_size = 1u << lbads;
  ns->bdev.ops = &nvme_ops;
  ns->bdev.private_data = ns;
  int rc = blk_register(&ns->bdev);
  if (rc < 0) {
    kfree(ns);
    return rc;
  }
  c->ns[c->nns++] = ns;
  return 0;
}

static int nvme_probe(pci_device_t *pci, const pci_device_id_t *id) {
  (void)id;
  if (!pci)
    return -EINVAL;
  if (pci->prog_if != 0x02) // NVM Express
    return -ENODEV;
  if (g_nctrl >= NVME_MAX_CTRL)
    return -ENOSPC;

  nvme_ctrl_t *c = kzalloc(sizeof(*c));
  if (!c)
    return -ENOMEM;
  c->index = g_nctrl;
  c->pci = *pci;
  spin_init(&c->lock);

  pci_enable_io_mem(pci);
  pci_enable_bus_mastering(pci);

  // BAR0: 64 bits (BAR0 + BAR1).
  uint32_t b0 = pci_read_config_dword(pci->bus, pci->slot, pci->func, 0x10);
  uint32_t b1 = pci_read_config_dword(pci->bus, pci->slot, pci->func, 0x14);
  uint64_t base = (uint64_t)(b0 & ~0xFu);
  if ((b0 & 0x6) == 0x4)
    base |= (uint64_t)b1 << 32;
  if (!base) {
    LOG_ERR("[NVMe] %02x:%02x.%x: BAR0 sin asignar", pci->bus, pci->slot,
            pci->func);
    kfree(c);
    return -ENODEV;
  }
  c->regs_phys = base;
  c->regs = mmio_map(base, 0x2000, PTE_WRITABLE | PTE_NOCACHE | PTE_NX);
  if (!c->regs) {
    kfree(c);
    return -ENOMEM;
  }

  uint64_t cap = rd64(c, NVME_REG_CAP);
  uint32_t vs = rd32(c, NVME_REG_VS);
  uint32_t mqes = (uint32_t)(cap & 0xFFFF) + 1;
  uint32_t to_ms = (uint32_t)((cap >> 24) & 0xFF) * 500;
  uint32_t dstrd = (uint32_t)((cap >> 32) & 0xF);
  uint32_t css = (uint32_t)((cap >> 37) & 0xFF);
  uint32_t mpsmin = (uint32_t)((cap >> 48) & 0xF);
  c->db_stride = 4u << dstrd;
  if (to_ms < 1000)
    to_ms = 1000;
  LOG_INFO("[NVMe%d] %02x:%02x.%x %04x:%04x v%u.%u CAP=0x%lx (MQES=%u TO=%u ms "
           "DSTRD=%u)",
           c->index, pci->bus, pci->slot, pci->func, pci->vendor_id,
           pci->device_id, vs >> 16, (vs >> 8) & 0xFF, (unsigned long)cap, mqes,
           to_ms, dstrd);
  if (!(css & 1) || mpsmin != 0 || mqes < 2) {
    LOG_ERR("[NVMe%d] controlador no soportado (css=0x%x mpsmin=%u mqes=%u)",
            c->index, css, mpsmin, mqes);
    goto fail_map;
  }

  // Reset: EN=0 y esperar RDY=0.
  uint32_t cc = rd32(c, NVME_REG_CC);
  if (cc & NVME_CC_EN) {
    wr32(c, NVME_REG_CC, cc & ~NVME_CC_EN);
  }
  if (nvme_wait_rdy(c, 0, to_ms)) {
    LOG_ERR("[NVMe%d] el controlador no se detiene", c->index);
    goto fail_map;
  }
  wr32(c, NVME_REG_INTMS, 0xFFFFFFFFu); // sin interrupciones hasta armar MSI

  // Colas de administración (64 entradas) y de E/S (64 entradas).
  c->asq = nvme_dma_page(&c->asq_phys);
  c->acq = nvme_dma_page(&c->acq_phys);
  c->sq = nvme_dma_page(&c->sq_phys);
  c->cq = nvme_dma_page(&c->cq_phys);
  uint64_t idphys = 0;
  uint8_t *idbuf = nvme_dma_page(&idphys);
  if (!c->asq || !c->acq || !c->sq || !c->cq || !idbuf)
    goto fail_map;
  c->a_phase = 1;
  c->cq_phase = 1;
  c->slot_free = (1ull << NVME_SLOTS) - 1;

  c->pool = kzalloc(sizeof(nvme_ctx_t) * NVME_POOL);
  if (!c->pool)
    goto fail_map;
  for (uint32_t i = 0; i < NVME_POOL; i++) {
    c->pool[i].next = c->free_ctx;
    c->free_ctx = &c->pool[i];
  }
  for (uint32_t i = 0; i < NVME_SLOTS; i++) {
    c->prp[i] = nvme_dma_page(&c->prp_phys[i]);
    if (!c->prp[i])
      goto fail_map;
  }

  wr32(c, NVME_REG_AQA, ((NVME_QD - 1) << 16) | (NVME_QD - 1));
  wr64(c, NVME_REG_ASQ, c->asq_phys);
  wr64(c, NVME_REG_ACQ, c->acq_phys);
  // CC: IOCQES=4 (16 B), IOSQES=6 (64 B), MPS=0 (4 KiB), CSS=0, EN=1.
  wr32(c, NVME_REG_CC, NVME_CC_EN | (6u << 16) | (4u << 20));
  if (nvme_wait_rdy(c, 1, to_ms)) {
    LOG_ERR("[NVMe%d] el controlador no arranca (CSTS=0x%x)", c->index,
            rd32(c, NVME_REG_CSTS));
    goto fail_map;
  }

  // Identify Controller: MDTS y modelo.
  if (nvme_admin(c, NVME_ADMIN_IDENTIFY, 0, idphys, 1 /* CNS 1 */, 0, NULL)) {
    LOG_ERR("[NVMe%d] Identify Controller falló", c->index);
    goto fail_en;
  }
  char model[41], fw[9];
  memcpy(model, idbuf + 24, 40);
  nvme_fixstr(model, 40);
  memcpy(fw, idbuf + 64, 8);
  nvme_fixstr(fw, 8);
  uint8_t mdts = idbuf[77];
  c->max_xfer = NVME_MAX_XFER;
  if (mdts && (4096u << mdts) < c->max_xfer)
    c->max_xfer = 4096u << mdts;
  LOG_INFO("[NVMe%d] '%s' fw %s, MDTS=%u -> comandos de hasta %u KiB", c->index,
           model, fw, mdts, c->max_xfer / 1024);

  // Interrupción: MSI/MSI-X de un vector; sin él, polling con el vigilante.
  // Va ANTES de crear la cola de E/S: QEMU (y algún controlador real) solo
  // asigna el vector a una CQ si MSI-X ya está activo al crearla (Linux hace
  // lo mismo).
  g_ctrl[c->index] = c;
  if (pci_has_msi_any(pci->bus, pci->slot, pci->func)) {
    int v = msi_vector_alloc();
    if (v >= 0) {
      msi_install_handler((uint8_t)v, g_msi_tramp[c->index]);
      if (pci_enable_msi_any(pci->bus, pci->slot, pci->func, (uint8_t)v,
                             lapic_get_bsp_id()) == 0) {
        c->msi = 1;
        c->vector = (uint8_t)v;
        wr32(c, NVME_REG_INTMC, 0xFFFFFFFFu);
      } else {
        msi_vector_free((uint8_t)v);
      }
    }
  }
  if (!c->msi) {
    // INTx apagado: se usa polling.
    uint16_t cmd = pci_read_config_word(pci->bus, pci->slot, pci->func, 0x04);
    pci_write_config_word(pci->bus, pci->slot, pci->func, 0x04, cmd | (1u << 10));
    LOG_WARN("[NVMe%d] sin MSI: E/S por polling (1 ms)", c->index);
  }
  // Número de colas: una de E/S.
  nvme_admin(c, NVME_ADMIN_SET_FEATURES, 0, 0, 0x07, 0, NULL);

  // Cola de E/S 1: primero la CQ (IEN, vector 0), luego la SQ.
  if (nvme_admin(c, NVME_ADMIN_CREATE_CQ, 0, c->cq_phys,
                 1u | ((NVME_QD - 1) << 16), 0x1 /* PC */ | 0x2 /* IEN */,
                 NULL) ||
      nvme_admin(c, NVME_ADMIN_CREATE_SQ, 0, c->sq_phys,
                 1u | ((NVME_QD - 1) << 16), 0x1 /* PC */ | (1u << 16),
                 NULL)) {
    LOG_ERR("[NVMe%d] no se pudo crear la cola de E/S", c->index);
    goto fail_en;
  }

  c->last_progress = sched_get_ticks();
  if (!g_watch_started) {
    g_watch_started = 1;
    wait_queue_init(&g_watch_wq);
    kthread_run(nvme_watch_task, NULL, "nvme-watch");
  }
  c->ready = 1;
  g_nctrl++;

  // Namespaces activos (hasta 1024 en la lista; se registran los primeros).
  uint32_t *nsl = (uint32_t *)idbuf;
  memset(idbuf, 0, PAGE_SIZE);
  uint32_t ids[NVME_MAX_NS];
  int nids = 0;
  if (nvme_admin(c, NVME_ADMIN_IDENTIFY, 0, idphys, 2 /* CNS 2 */, 0, NULL) ==
      0) {
    for (int i = 0; i < 1024 && nsl[i] && nids < NVME_MAX_NS; i++)
      ids[nids++] = nsl[i];
  } else {
    ids[nids++] = 1; // controladores sin lista de NS activos
  }
  int found = 0;
  for (int i = 0; i < nids; i++)
    if (nvme_register_ns(c, ids[i], idbuf, idphys) == 0)
      found++;
  LOG_INFO("[NVMe%d] %d namespace(s) registrados", c->index, found);

  return found ? 0 : -ENODEV;

fail_en:
  wr32(c, NVME_REG_CC, 0);
  if (c->msi) {
    pci_disable_msi(pci->bus, pci->slot, pci->func);
    msi_vector_free(c->vector);
  }
  g_ctrl[c->index] = NULL;
fail_map:
  mmio_unmap(c->regs_phys, 0x2000);
  c->regs = NULL;
  kfree(c->pool);
  kfree(c);
  return -EIO;
}

static const pci_device_id_t nvme_id_table[] = {
    {
        .vendor_id = PCI_ANY_ID,
        .device_id = PCI_ANY_ID,
        .subvendor = PCI_ANY_ID,
        .subdevice = PCI_ANY_ID,
        .class_id = PCI_CLASS_STORAGE,
        .subclass_id = PCI_SUBCLASS_STORAGE_NVME,
        .class_mask = 0xFF,
    },
    {0}};

static int nvme_probe_generic(struct device *dev) {
  return nvme_probe((pci_device_t *)dev->priv,
                    (const pci_device_id_t *)dev->matched_id);
}

struct driver nvme_driver = {
    .name = "nvme",
    .bus = &pci_bus,
    .id_table = nvme_id_table,
    .probe = nvme_probe_generic,
    .remove = NULL,
};
