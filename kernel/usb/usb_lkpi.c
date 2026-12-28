// kernel/usb/usb_lkpi.c — puente entre el bus USB de Aurora y los drivers USB
// de Linux (LinuxKPI, modulo lkpi_usbcore.kur; Plan_Red.md N8).
//
// El bus USB del kernel enlaza un driver con un dispositivo entero y habla con
// el xHCI de usuario por transferencias sincronas. Aqui se exponen a los .kur
// (con tipos planos, sin cabeceras de Linux) tres servicios:
//   - registrar un driver "de Linux": las tablas de IDs de Linux se traducen a
//     las del bus de Aurora (el filtro fino, bcdDevice/INT_NUMBER, lo hace el
//     modulo en su probe);
//   - control / bulk / interrupt sincronos sobre un dispositivo;
//   - datos del dispositivo (velocidad, cadenas, direccion).
#include "usb_core.h"
#include "../driver.h"
#include "../heap.h"
#include "../klog.h"
#include "../string.h"
#include "../spinlock.h"
#include "../uaccess.h"

#define LKPI_USB_MAX_EPS 32

struct lkpi_usb_id {
  uint16_t match_flags;
  uint16_t id_vendor, id_product;
  uint8_t dev_class, dev_subclass, dev_protocol;
  uint8_t int_class, int_subclass, int_protocol;
};

struct lkpi_usb_info {
  uint8_t addr;
  uint8_t speed;
  uint16_t vendor, product, bcd_device;
  uint32_t route;
  char manufacturer[64], product_name[64], serial[64];
};

typedef struct lkpi_usbh {
  struct lkpi_usbh *next;
  usb_device_t *dev;
  struct device *node;
  usb_endpoint_t eps[LKPI_USB_MAX_EPS];
  uint8_t cfgd[LKPI_USB_MAX_EPS];
} lkpi_usbh_t;

typedef struct lkpi_usb_kdrv {
  struct driver drv;
  usb_device_id_t *ids;
  int (*probe)(void *h, int id_index);
  void (*remove)(void *h);
  lkpi_usbh_t *handles;
  spinlock_t lock;
} lkpi_usb_kdrv_t;

static int kdrv_probe(struct device *dev) {
  lkpi_usb_kdrv_t *k = (lkpi_usb_kdrv_t *)dev->driver;
  lkpi_usbh_t *h = kzalloc(sizeof(*h));
  if (!h)
    return -ENOMEM;
  h->dev = (usb_device_t *)dev->priv;
  h->node = dev;
  int idx = 0;
  if (dev->matched_id)
    idx = (int)((const usb_device_id_t *)dev->matched_id - k->ids);
  unsigned long fl = spin_lock_irqsave(&k->lock);
  h->next = k->handles;
  k->handles = h;
  spin_unlock_irqrestore(&k->lock, fl);
  int rc = k->probe(h, idx);
  if (rc) {
    fl = spin_lock_irqsave(&k->lock);
    for (lkpi_usbh_t **pp = &k->handles; *pp; pp = &(*pp)->next)
      if (*pp == h) {
        *pp = h->next;
        break;
      }
    spin_unlock_irqrestore(&k->lock, fl);
    kfree(h);
  }
  return rc;
}

static void kdrv_remove(struct device *dev) {
  lkpi_usb_kdrv_t *k = (lkpi_usb_kdrv_t *)dev->driver;
  lkpi_usbh_t *h = NULL;
  unsigned long fl = spin_lock_irqsave(&k->lock);
  for (lkpi_usbh_t **pp = &k->handles; *pp; pp = &(*pp)->next)
    if ((*pp)->node == dev) {
      h = *pp;
      *pp = h->next;
      break;
    }
  spin_unlock_irqrestore(&k->lock, fl);
  if (!h)
    return;
  k->remove(h);
  kfree(h);
}

void *lkpi_usb_drv_register(const char *name, const struct lkpi_usb_id *ids,
                            int nids, int (*probe)(void *, int),
                            void (*remove)(void *)) {
  lkpi_usb_kdrv_t *k = kzalloc(sizeof(*k));
  if (!k)
    return NULL;
  k->ids = kzalloc(sizeof(usb_device_id_t) * (size_t)(nids + 1));
  char *nm = kzalloc(strlen(name) + 8);
  if (!k->ids || !nm) {
    kfree(k->ids);
    kfree(nm);
    kfree(k);
    return NULL;
  }
  for (int i = 0; i < nids; i++) {
    k->ids[i].match_flags = ids[i].match_flags;
    k->ids[i].id_vendor = ids[i].id_vendor;
    k->ids[i].id_product = ids[i].id_product;
    k->ids[i].b_device_class = ids[i].dev_class;
    k->ids[i].b_device_subclass = ids[i].dev_subclass;
    k->ids[i].b_device_protocol = ids[i].dev_protocol;
    k->ids[i].b_interface_class = ids[i].int_class;
    k->ids[i].b_interface_subclass = ids[i].int_subclass;
    k->ids[i].b_interface_protocol = ids[i].int_protocol;
  }
  strcpy(nm, "lkpi:");
  strcpy(nm + 5, name);
  k->probe = probe;
  k->remove = remove;
  spin_init(&k->lock);
  k->drv.name = nm;
  k->drv.bus = &usb_bus;
  k->drv.id_table = k->ids;
  k->drv.probe = kdrv_probe;
  k->drv.remove = kdrv_remove;
  bus_add_driver(&k->drv);
  return k;
}

void lkpi_usb_drv_unregister(void *drv) {
  lkpi_usb_kdrv_t *k = drv;
  if (!k)
    return;
  bus_del_driver(&k->drv);
  kfree((void *)k->drv.name);
  kfree(k->ids);
  kfree(k);
}

void lkpi_usb_info_get(void *hh, struct lkpi_usb_info *o) {
  lkpi_usbh_t *h = hh;
  usb_device_t *d = h->dev;
  memset(o, 0, sizeof(*o));
  o->addr = d->addr;
  o->speed = (uint8_t)d->speed;
  o->vendor = d->vendor_id;
  o->product = d->product_id;
  o->bcd_device = d->bcd_device;
  o->route = usb_device_route(d);
  strncpy(o->manufacturer, d->manufacturer, sizeof(o->manufacturer) - 1);
  strncpy(o->product_name, d->product, sizeof(o->product_name) - 1);
  strncpy(o->serial, d->serial, sizeof(o->serial) - 1);
}

int lkpi_usb_ctrl(void *hh, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx,
                  void *data, uint16_t len, int timeout_ms) {
  lkpi_usbh_t *h = hh;
  return usb_control_transfer(h->dev, rt, req, val, idx, data, len,
                              timeout_ms > 0 ? timeout_ms : 5000);
}

// El endpoint descrito por el llamante (direccion, tipo, tamano de paquete,
// intervalo). Se configura en el xHCI la primera vez y cada vez que cambia.
static usb_endpoint_t *h_ep(lkpi_usbh_t *h, uint8_t addr, uint8_t type,
                            uint16_t maxpkt, uint8_t interval) {
  int slot = (addr & 0x0f) | ((addr & 0x80) ? 0x10 : 0);
  if (slot >= LKPI_USB_MAX_EPS)
    return NULL;
  usb_endpoint_t *ep = &h->eps[slot];
  if (h->cfgd[slot] && ep->type == type && ep->max_packet == maxpkt &&
      ep->addr == addr)
    return ep;
  memset(ep, 0, sizeof(*ep));
  ep->addr = addr;
  ep->type = type;
  ep->max_packet = maxpkt;
  ep->interval = interval;
  if (h->dev->hcd && h->dev->hcd->configure_ep &&
      h->dev->hcd->configure_ep(h->dev, ep) != 0)
    return NULL;
  h->cfgd[slot] = 1;
  return ep;
}

// SET_INTERFACE / SET_CONFIGURATION cambian los endpoints: a reconfigurar.
void lkpi_usb_ep_forget(void *hh) {
  lkpi_usbh_t *h = hh;
  memset(h->cfgd, 0, sizeof(h->cfgd));
}

// Devuelve 0 y los bytes en *actual, o -errno (-ETIMEDOUT si no llego nada).
int lkpi_usb_xfer(void *hh, uint8_t addr, uint8_t type, uint16_t maxpkt,
                  uint8_t interval, void *buf, int len, int timeout_ms,
                  int *actual) {
  lkpi_usbh_t *h = hh;
  usb_hcd_t *hcd = h->dev->hcd;
  if (actual)
    *actual = 0;
  if (!hcd || !hcd->bulk_xfer)
    return -ENODEV;
  usb_endpoint_t *ep = h_ep(h, addr, type, maxpkt, interval);
  if (!ep)
    return -EIO;
  int rc;
  if (type == USB_EP_INTERRUPT && hcd->interrupt_xfer) {
    int a = 0;
    rc = hcd->interrupt_xfer(h->dev, ep, buf, len, timeout_ms, &a);
    if (rc == 0 && actual)
      *actual = a;
    return rc;
  }
  rc = hcd->bulk_xfer(h->dev, ep, buf, len, (addr & 0x80) ? 1 : 0, timeout_ms);
  if (rc < 0)
    return rc;
  if (actual)
    *actual = rc;
  return 0;
}

// Isócrona asíncrona (formato de `buf`: AUR_USB_OP_ISOC en aur.h). 0 = en curso
// (done() se llamará una vez, en contexto de proceso) o -errno (no se llamará).
int lkpi_usb_iso_submit(void *hh, uint8_t addr, uint16_t maxpkt,
                        uint8_t interval, void *buf, int len, int npkts,
                        void (*done)(void *ctx, int status), void *ctx) {
  lkpi_usbh_t *h = hh;
  usb_hcd_t *hcd = h->dev->hcd;
  if (!hcd)
    return -ENODEV;
  if (!hcd->iso_submit)
    return -EOPNOTSUPP;
  usb_endpoint_t *ep = h_ep(h, addr, USB_EP_ISOCHRONOUS, maxpkt, interval);
  if (!ep)
    return -EIO;
  return hcd->iso_submit(h->dev, ep, buf, len, npkts, done, ctx);
}
