// kernel/net/loopback.c
//
// Loopback con framing Ethernet.
//
//   - netif_tx() prepende la cabecera Ethernet y llama a lo_transmit().
//   - lo_transmit() reinyecta el skb intacto en netif_rx().
//   - netif_rx() lee el ethertype en bytes 12-13 y despacha.
//
// No hay skb_pull(14) en ningún sitio: el paquete sale y vuelve con la
// misma forma. Los handlers de ethertype ven exactamente el mismo
// layout que verán cuando haya un driver real (e1000e).

#include "loopback.h"
#include "../klog.h"
#include "../string.h"
#include "../uaccess.h" // errno
#include "netif.h"
#include "skb.h"
#include "../sched.h"
#include "../cpu.h"
#include "../kthread.h"
#include "../spinlock.h"
#include "../wait.h"

netif_t g_lo_netif;

// Entrega diferida. Normalmente lo que sale por 'lo' entra en el acto
// (netif_rx en la misma pila). Pero si quien envia tiene cogido un cerrojo que
// la entrada tambien necesita (tcp_timer_tick manda el ACK retrasado con el
// cerrojo global de TCP), entrar en el acto lo bloquea consigo mismo: el
// sistema se quedaba colgado al servir `python3 -m http.server` a 127.0.0.1.
// En ese caso el paquete se encola y lo entrega un hilo propio.
static volatile int g_lo_defer_cpu; // CPU+1 que pide diferir, 0 = nadie
static spinlock_t g_lo_q_lock;
static skb_t *g_lo_q_head, *g_lo_q_tail;
static wait_queue_t g_lo_wq;
static int g_lo_worker;

void loopback_defer_begin(void) { g_lo_defer_cpu = smp_processor_id() + 1; }
void loopback_defer_end(void) { g_lo_defer_cpu = 0; }

static bool lo_q_ready(void *a) {
  (void)a;
  return g_lo_q_head != NULL;
}

static int lo_worker(void *arg) {
  (void)arg;
  for (;;) {
    wait_event(&g_lo_wq, lo_q_ready, NULL);
    for (;;) {
      unsigned long f = spin_lock_irqsave(&g_lo_q_lock);
      skb_t *skb = g_lo_q_head;
      if (skb) {
        g_lo_q_head = skb->next;
        if (!g_lo_q_head)
          g_lo_q_tail = NULL;
        skb->next = NULL;
      }
      spin_unlock_irqrestore(&g_lo_q_lock, f);
      if (!skb)
        break;
      netif_rx(skb);
    }
  }
  return 0;
}

static inline unsigned long irq_save(void) {
  unsigned long f;
  __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) : : "memory");
  return f;
}
static inline void irq_restore(unsigned long f) {
  __asm__ volatile("push %0; popfq" : : "r"(f) : "memory", "cc");
}

static int lo_transmit(netif_t *netif, skb_t *skb) {
  if (!netif || !skb)
    return -EINVAL;

  // El skb ya lleva la cabecera Ethernet puesta por netif_tx.
  // Reinyectamos tal cual. Antes fijamos skb->netif = netif para que
  // netif_rx() cuente las stats en 'lo' y no en otra interfaz.
  skb->netif = netif;
  if (g_lo_worker && g_lo_defer_cpu == smp_processor_id() + 1) {
    unsigned long f = spin_lock_irqsave(&g_lo_q_lock);
    skb->next = NULL;
    if (g_lo_q_tail)
      g_lo_q_tail->next = skb;
    else
      g_lo_q_head = skb;
    g_lo_q_tail = skb;
    spin_unlock_irqrestore(&g_lo_q_lock, f);
    wake_up_all(&g_lo_wq);
    return 0;
  }
  // Entregar un paquete suele provocar otro (dato -> ACK -> dato...). Entrando uno
  // dentro de otro, una transferencia con la ventana abierta gastaba los 32 KiB de
  // pila y pisaba la de otra tarea. El primero los va sacando de uno en uno.
  task_t *t = sched_current();
  if (!t) {
    netif_rx(skb);
    return 0;
  }
  unsigned long f = irq_save();
  if (t->lo_busy) {
    skb->next = NULL;
    if (t->lo_tail)
      t->lo_tail->next = skb;
    else
      t->lo_head = skb;
    t->lo_tail = skb;
    irq_restore(f);
    return 0;
  }
  t->lo_busy = 1;
  while (skb) {
    irq_restore(f);
    netif_rx(skb);
    f = irq_save();
    skb = t->lo_head;
    if (skb) {
      t->lo_head = skb->next;
      if (!t->lo_head)
        t->lo_tail = NULL;
      skb->next = NULL;
    }
  }
  t->lo_busy = 0;
  irq_restore(f);
  return 0;
}

static int lo_open(netif_t *netif) {
  (void)netif;
  return 0;
}

static int lo_close(netif_t *netif) {
  (void)netif;
  return 0;
}

static netif_ops_t g_lo_ops = {
    .transmit = lo_transmit,
    .open = lo_open,
    .close = lo_close,
};

void loopback_init(void) {
  memset(&g_lo_netif, 0, sizeof(g_lo_netif));

  // name[8]: "lo" + NUL + padding.
  g_lo_netif.name[0] = 'l';
  g_lo_netif.name[1] = 'o';
  g_lo_netif.name[2] = '\0';

  // MAC todo ceros (no hay dirección hardware real).
  // IP 127.0.0.1, netmask 255.0.0.0, host order.
  g_lo_netif.ip = 0x7F000001u;
  g_lo_netif.netmask = 0xFF000000u;
  g_lo_netif.gateway = 0;
  g_lo_netif.ops = &g_lo_ops;

  netif_register(&g_lo_netif);
  spin_init(&g_lo_q_lock);
  wait_queue_init(&g_lo_wq);
  if (kthread_run(lo_worker, NULL, "lo-rx"))
    g_lo_worker = 1;
  LOG_INFO("[LO] loopback registrado: lo (127.0.0.1/8)");
}

netif_t *loopback_netif(void) { return &g_lo_netif; }