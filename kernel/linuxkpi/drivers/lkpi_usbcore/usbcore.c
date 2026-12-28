// SPDX-License-Identifier: GPL-2.0
/*
 * usbcore.kur: la API de USB de Linux (linux/usb.h) sobre el bus USB de Aurora
 * (kernel/usb/usb_lkpi.c). Plan_Red.md N8.
 *
 * El kernel enlaza un driver con un dispositivo entero y habla con el xHCI de
 * usuario por transferencias sincronas; Linux enlaza por interfaz y es asincrono
 * (URBs). Aqui:
 *  - el probe lee el descriptor de configuracion en bruto y monta las
 *    estructuras de Linux (usb_host_config/interface/endpoint) con los
 *    descriptores "extra" (CDC) incluidos;
 *  - cada endpoint con URBs tiene un hilo que las ejecuta de una en una con
 *    las transferencias sincronas del kernel (los IN esperan en bloques cortos
 *    para poder cancelar) y llama a complete().
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/usb.h>
#include <linux/kthread.h>
#include <linux/wait.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/netdevice.h>
#include <linux/crc16.h>
#include <crypto/sha2.h>

/* ---- servicios del kernel (kernel/usb/usb_lkpi.c) ---- */
struct lkpi_usb_id {
	u16 match_flags;
	u16 id_vendor, id_product;
	u8 dev_class, dev_subclass, dev_protocol;
	u8 int_class, int_subclass, int_protocol;
};
struct lkpi_usb_info {
	u8 addr, speed;
	u16 vendor, product, bcd_device;
	u32 route;
	char manufacturer[64], product_name[64], serial[64];
};
void *lkpi_usb_drv_register(const char *name, const struct lkpi_usb_id *ids, int nids,
			    int (*probe)(void *h, int idx), void (*remove)(void *h))
	__asm__("lkpi_usb_drv_register");
void lkpi_usb_drv_unregister(void *drv) __asm__("lkpi_usb_drv_unregister");
void lkpi_usb_info_get(void *h, struct lkpi_usb_info *o) __asm__("lkpi_usb_info_get");
int lkpi_usb_ctrl(void *h, u8 rt, u8 req, u16 val, u16 idx, void *data, u16 len, int timeout_ms)
	__asm__("lkpi_usb_ctrl");
void lkpi_usb_ep_forget(void *h) __asm__("lkpi_usb_ep_forget");
int lkpi_usb_xfer(void *h, u8 addr, u8 type, u16 maxpkt, u8 interval, void *buf, int len,
		  int timeout_ms, int *actual) __asm__("lkpi_usb_xfer");
/* de linuxkpi.kur (net/netdev.c): el interfaz se abre al acabar el probe */
int lkpi_usb_iso_submit(void *h, u8 addr, u16 maxpkt, u8 interval, void *buf, int len, int npkts,
			void (*done)(void *ctx, int status), void *ctx) __asm__("lkpi_usb_iso_submit");
void lkpi_netdev_probe_begin(struct device *parent);
void lkpi_netdev_probe_end(struct device *parent);

#define LKPI_IN_SLICE_MS 300	/* espera maxima de un IN antes de mirar si lo cancelaron */

struct lkpi_ep {
	struct lkpi_usbdev *ud;
	u8 addr;		/* 0x80|n o n; el control es 0 */
	u8 type;
	struct list_head q;
	spinlock_t lock;
	wait_queue_head_t wq;
	struct task_struct *th;
	bool stop;
	struct list_head iso;	/* isocrono: struct lkpi_iso en vuelo, en orden (solo su hilo) */
	int iso_n;
};

struct lkpi_usbdev {
	void *h;
	struct usb_device udev;
	struct usb_bus bus;
	struct usb_host_config cfg;
	struct usb_interface *intfs[USB_MAXINTERFACES];
	struct lkpi_ep *eps[34];		/* 0: control; 1+n OUT; 17+n IN */
	wait_queue_head_t idle_wq;
	struct lkpi_drv *drv;
	struct usb_interface *bound;
	bool gone;
	unsigned char *rawcfg;
	struct usb_host_interface *alts_blk;
	struct usb_host_endpoint *ep_blk;
};

struct lkpi_drv {
	struct usb_driver *drv;
	void *kdrv;
	struct lkpi_usb_id *kids;
	int nids;
	struct list_head node;
};

static LIST_HEAD(lkpi_drvs);
static DEFINE_MUTEX(lkpi_drvs_lock);

/* ---------------------------------------------------------------------- */
/* URBs                                                                    */
/* ---------------------------------------------------------------------- */

void usb_init_urb(struct urb *urb)
{
	if (urb) {
		memset(urb, 0, sizeof(*urb));
		kref_init(&urb->kref);
		INIT_LIST_HEAD(&urb->urb_list);
		INIT_LIST_HEAD(&urb->anchor_list);
	}
}
EXPORT_SYMBOL(usb_init_urb);

struct urb *usb_alloc_urb(int iso_packets, gfp_t mem_flags)
{
	struct urb *urb = kzalloc(struct_size(urb, iso_frame_desc, iso_packets), mem_flags);

	if (!urb)
		return NULL;
	usb_init_urb(urb);
	return urb;
}
EXPORT_SYMBOL(usb_alloc_urb);

static void urb_release(struct kref *kref)
{
	kfree(container_of(kref, struct urb, kref));
}

void usb_free_urb(struct urb *urb)
{
	if (urb)
		kref_put(&urb->kref, urb_release);
}
EXPORT_SYMBOL(usb_free_urb);

struct urb *usb_get_urb(struct urb *urb)
{
	if (urb)
		kref_get(&urb->kref);
	return urb;
}
EXPORT_SYMBOL(usb_get_urb);

/* anclas ---------------------------------------------------------------- */

void usb_anchor_urb(struct urb *urb, struct usb_anchor *anchor)
{
	unsigned long flags;

	spin_lock_irqsave(&anchor->lock, flags);
	usb_get_urb(urb);
	list_add_tail(&urb->anchor_list, &anchor->urb_list);
	urb->anchor = anchor;
	if (unlikely(anchor->poisoned))
		atomic_inc(&urb->reject);
	spin_unlock_irqrestore(&anchor->lock, flags);
}
EXPORT_SYMBOL(usb_anchor_urb);

static void __unanchor(struct usb_anchor *anchor, struct urb *urb)
{
	urb->anchor = NULL;
	list_del_init(&urb->anchor_list);
	usb_free_urb(urb);
	if (list_empty(&anchor->urb_list))
		wake_up(&anchor->wait);
}

void usb_unanchor_urb(struct urb *urb)
{
	unsigned long flags;
	struct usb_anchor *anchor = urb ? urb->anchor : NULL;

	if (!anchor)
		return;
	spin_lock_irqsave(&anchor->lock, flags);
	if (urb->anchor == anchor)
		__unanchor(anchor, urb);
	spin_unlock_irqrestore(&anchor->lock, flags);
}
EXPORT_SYMBOL(usb_unanchor_urb);

struct urb *usb_get_from_anchor(struct usb_anchor *anchor)
{
	struct urb *victim = NULL;
	unsigned long flags;

	spin_lock_irqsave(&anchor->lock, flags);
	if (!list_empty(&anchor->urb_list)) {
		victim = list_entry(anchor->urb_list.next, struct urb, anchor_list);
		usb_get_urb(victim);
		__unanchor(anchor, victim);
	}
	spin_unlock_irqrestore(&anchor->lock, flags);
	return victim;
}
EXPORT_SYMBOL(usb_get_from_anchor);

int usb_anchor_empty(struct usb_anchor *anchor)
{
	return list_empty(&anchor->urb_list);
}
EXPORT_SYMBOL(usb_anchor_empty);

int usb_wait_anchor_empty_timeout(struct usb_anchor *anchor, unsigned int timeout)
{
	return wait_event_timeout(anchor->wait, list_empty(&anchor->urb_list),
				  msecs_to_jiffies(timeout));
}
EXPORT_SYMBOL(usb_wait_anchor_empty_timeout);

void usb_kill_anchored_urbs(struct usb_anchor *anchor)
{
	struct urb *victim;
	unsigned long flags;

	spin_lock_irqsave(&anchor->lock, flags);
	while (!list_empty(&anchor->urb_list)) {
		victim = list_entry(anchor->urb_list.prev, struct urb, anchor_list);
		usb_get_urb(victim);
		spin_unlock_irqrestore(&anchor->lock, flags);
		usb_kill_urb(victim);
		usb_put_urb(victim);
		spin_lock_irqsave(&anchor->lock, flags);
	}
	spin_unlock_irqrestore(&anchor->lock, flags);
}
EXPORT_SYMBOL(usb_kill_anchored_urbs);

void usb_poison_anchored_urbs(struct usb_anchor *anchor)
{
	anchor->poisoned = 1;
	usb_kill_anchored_urbs(anchor);
}
EXPORT_SYMBOL(usb_poison_anchored_urbs);

void usb_unpoison_anchored_urbs(struct usb_anchor *anchor)
{
	struct urb *lazarus;
	unsigned long flags;

	spin_lock_irqsave(&anchor->lock, flags);
	list_for_each_entry(lazarus, &anchor->urb_list, anchor_list)
		usb_unpoison_urb(lazarus);
	anchor->poisoned = 0;
	spin_unlock_irqrestore(&anchor->lock, flags);
}
EXPORT_SYMBOL(usb_unpoison_anchored_urbs);

void usb_unlink_anchored_urbs(struct usb_anchor *anchor)
{
	struct urb *victim;
	unsigned long flags;

	spin_lock_irqsave(&anchor->lock, flags);
	list_for_each_entry(victim, &anchor->urb_list, anchor_list)
		usb_unlink_urb(victim);
	spin_unlock_irqrestore(&anchor->lock, flags);
}
EXPORT_SYMBOL(usb_unlink_anchored_urbs);

void usb_scuttle_anchored_urbs(struct usb_anchor *anchor)
{
	struct urb *victim;

	while ((victim = usb_get_from_anchor(anchor))) {
		usb_kill_urb(victim);
		usb_free_urb(victim);
	}
}
EXPORT_SYMBOL(usb_scuttle_anchored_urbs);

void usb_anchor_suspend_wakeups(struct usb_anchor *anchor) { }
EXPORT_SYMBOL(usb_anchor_suspend_wakeups);
void usb_anchor_resume_wakeups(struct usb_anchor *anchor) { }
EXPORT_SYMBOL(usb_anchor_resume_wakeups);

/* hilos de endpoint ------------------------------------------------------ */

static int ep_slot(u8 addr)
{
	return (addr & USB_DIR_IN) ? 17 + (addr & 0x0f) : 1 + (addr & 0x0f);
}

static void urb_giveback(struct lkpi_usbdev *ud, struct urb *urb, int status, u32 actual)
{
	urb->status = status;
	urb->actual_length = actual;
	usb_unanchor_urb(urb);
	atomic_dec(&urb->use_count);
	wake_up_all(&ud->idle_wq);
	if (urb->complete)
		(urb->complete)(urb);
	usb_put_urb(urb);	/* la de usb_submit_urb */
	wake_up_all(&ud->idle_wq);
}

static void ep_run_urb(struct lkpi_ep *ep, struct urb *urb)
{
	struct lkpi_usbdev *ud = ep->ud;
	struct usb_host_endpoint *he = urb->ep;
	int act = 0, rc;
	u16 maxp = he ? usb_endpoint_maxp(&he->desc) : 64;
	u8 interval = he ? he->desc.bInterval : 0;

	if (usb_pipecontrol(urb->pipe)) {
		struct usb_ctrlrequest *cr = (void *)urb->setup_packet;

		rc = lkpi_usb_ctrl(ud->h, cr->bRequestType, cr->bRequest, le16_to_cpu(cr->wValue),
				   le16_to_cpu(cr->wIndex), urb->transfer_buffer,
				   le16_to_cpu(cr->wLength), 5000);
		urb_giveback(ud, urb, rc < 0 ? rc : 0, rc < 0 ? 0 : rc);
		return;
	}
	if (usb_pipein(urb->pipe)) {
		for (;;) {
			rc = lkpi_usb_xfer(ud->h, ep->addr, ep->type, maxp, interval,
					   urb->transfer_buffer, urb->transfer_buffer_length,
					   LKPI_IN_SLICE_MS, &act);
			if (rc == -ETIMEDOUT) {
				if (urb->unlinked || ud->gone || ep->stop)
					break;
				continue;
			}
			break;
		}
		if (urb->unlinked && (rc == -ETIMEDOUT || rc))
			rc = urb->unlinked;
		else if (ud->gone && rc)
			rc = -ESHUTDOWN;
		urb_giveback(ud, urb, rc, rc ? 0 : act);
		return;
	}
	rc = lkpi_usb_xfer(ud->h, ep->addr, ep->type, maxp, interval, urb->transfer_buffer,
			   urb->transfer_buffer_length, 5000, &act);
	if (!rc && (urb->transfer_flags & URB_ZERO_PACKET) && maxp &&
	    urb->transfer_buffer_length && !(urb->transfer_buffer_length % maxp)) {
		int dummy;

		lkpi_usb_xfer(ud->h, ep->addr, ep->type, maxp, interval, urb->transfer_buffer, 0, 1000,
			      &dummy);
	}
	urb_giveback(ud, urb, rc, rc ? 0 : act);
}

/*
 * Isocronas (audio USB). El sonido necesita varios URB en el anillo a la vez: con uno cada vez
 * habria un hueco entre URB y URB. Este hilo los envia segun llegan y los devuelve en orden.
 * Formato del buffer: AUR_USB_OP_ISOC en kernel/aur.h (tabla de paquetes + datos contiguos).
 */
#define LKPI_ISO_INFLIGHT 8

struct lkpi_iso_pkt {	/* struct aur_usb_iso_pkt */
	u32 len;
	s32 status;
};

struct lkpi_iso {
	struct list_head node;
	struct lkpi_ep *ep;
	struct urb *urb;
	struct lkpi_iso_pkt *tab;
	int status;
	int done;
};

static void iso_done(void *ctx, int status)
{
	struct lkpi_iso *io = ctx;
	struct lkpi_ep *ep = io->ep;

	io->status = status;
	/* tras esto el hilo puede liberar io; ep vive hasta que el hilo acaba */
	smp_store_release(&io->done, 1);
	wake_up(&ep->wq);
}

static void iso_giveback(struct lkpi_usbdev *ud, struct urb *urb, struct lkpi_iso_pkt *tab, int status)
{
	bool in = usb_pipein(urb->pipe);
	u8 *data = (u8 *)(tab + urb->number_of_packets);
	u32 total = 0;
	int i;

	urb->error_count = 0;
	for (i = 0; i < urb->number_of_packets; i++) {
		struct usb_iso_packet_descriptor *d = &urb->iso_frame_desc[i];
		u32 want = d->length;

		if (status) {
			d->status = status;
			d->actual_length = 0;
		} else {
			d->status = tab[i].status;
			d->actual_length = min(tab[i].len, want);
			if (in && d->actual_length)
				memcpy((u8 *)urb->transfer_buffer + d->offset, data, d->actual_length);
		}
		if (d->status)
			urb->error_count++;
		total += d->actual_length;
		data += want;
	}
	if (urb->unlinked)
		status = urb->unlinked;
	else if (ud->gone)
		status = -ESHUTDOWN;
	urb_giveback(ud, urb, status, total);
}

static void iso_send(struct lkpi_ep *ep, struct urb *urb)
{
	struct lkpi_iso *io;
	size_t len = (size_t)urb->number_of_packets * sizeof(struct lkpi_iso_pkt);
	u8 *data;
	int i, rc = -ENOMEM;

	for (i = 0; i < urb->number_of_packets; i++)
		len += urb->iso_frame_desc[i].length;
	io = kzalloc(sizeof(*io), GFP_KERNEL);
	if (io)
		io->tab = kzalloc(len, GFP_KERNEL);
	if (!io || !io->tab)
		goto fail;
	data = (u8 *)(io->tab + urb->number_of_packets);
	for (i = 0; i < urb->number_of_packets; i++) {
		struct usb_iso_packet_descriptor *d = &urb->iso_frame_desc[i];

		io->tab[i].len = d->length;
		if (usb_pipeout(urb->pipe) && d->length)
			memcpy(data, (u8 *)urb->transfer_buffer + d->offset, d->length);
		data += d->length;
	}
	io->ep = ep;
	io->urb = urb;
	list_add_tail(&io->node, &ep->iso);
	ep->iso_n++;
	rc = lkpi_usb_iso_submit(ep->ud->h, ep->addr, le16_to_cpu(urb->ep->desc.wMaxPacketSize),
				 urb->ep->desc.bInterval, io->tab, len, urb->number_of_packets,
				 iso_done, io);
	if (!rc)
		return;
	list_del(&io->node);
	ep->iso_n--;
fail:
	dev_warn_ratelimited(&ep->ud->udev.dev, "isocrono ep %02x: %d\n", ep->addr, rc);
	for (i = 0; i < urb->number_of_packets; i++) {
		urb->iso_frame_desc[i].status = rc;
		urb->iso_frame_desc[i].actual_length = 0;
	}
	urb->error_count = urb->number_of_packets;
	if (io)
		kfree(io->tab);
	kfree(io);
	/* sin este limite un driver que reenvia desde complete() giraria sin descanso */
	msleep(1);
	urb_giveback(ep->ud, urb, rc, 0);
}

static struct lkpi_iso *iso_head_done(struct lkpi_ep *ep)
{
	struct lkpi_iso *io = list_first_entry_or_null(&ep->iso, struct lkpi_iso, node);

	return io && smp_load_acquire(&io->done) ? io : NULL;
}

static int iso_thread(void *data)
{
	struct lkpi_ep *ep = data;

	for (;;) {
		struct lkpi_iso *io;
		struct urb *urb = NULL;
		unsigned long flags;

		wait_event(ep->wq, iso_head_done(ep) || (ep->stop && !ep->iso_n) ||
				   (ep->iso_n < LKPI_ISO_INFLIGHT && !list_empty(&ep->q)));
		io = iso_head_done(ep);
		if (io) {
			list_del(&io->node);
			ep->iso_n--;
			iso_giveback(ep->ud, io->urb, io->tab, io->status);
			kfree(io->tab);
			kfree(io);
			continue;
		}
		if (ep->iso_n < LKPI_ISO_INFLIGHT) {
			spin_lock_irqsave(&ep->lock, flags);
			urb = list_first_entry_or_null(&ep->q, struct urb, urb_list);
			if (urb)
				list_del_init(&urb->urb_list);
			spin_unlock_irqrestore(&ep->lock, flags);
		}
		if (!urb) {
			if (ep->stop && !ep->iso_n)
				break;
			continue;
		}
		if (urb->unlinked || ep->ud->gone)
			urb_giveback(ep->ud, urb, urb->unlinked ? urb->unlinked : -ESHUTDOWN, 0);
		else
			iso_send(ep, urb);
	}
	return 0;
}

static int ep_thread(void *data)
{
	struct lkpi_ep *ep = data;

	for (;;) {
		struct urb *urb = NULL, *t;
		unsigned long flags;

		wait_event(ep->wq, ep->stop || !list_empty(&ep->q));
		spin_lock_irqsave(&ep->lock, flags);
		/* las canceladas salen primero, sin tocar el bus */
		list_for_each_entry(t, &ep->q, urb_list)
			if (t->unlinked) {
				urb = t;
				break;
			}
		if (!urb && !list_empty(&ep->q))
			urb = list_first_entry(&ep->q, struct urb, urb_list);
		if (urb)
			list_del_init(&urb->urb_list);
		spin_unlock_irqrestore(&ep->lock, flags);
		if (!urb) {
			if (ep->stop)
				break;
			continue;
		}
		if (urb->unlinked || ep->ud->gone)
			urb_giveback(ep->ud, urb, urb->unlinked ? urb->unlinked : -ESHUTDOWN, 0);
		else
			ep_run_urb(ep, urb);
	}
	return 0;
}

static struct lkpi_ep *ep_get(struct lkpi_usbdev *ud, u8 addr, u8 type)
{
	int slot = type == USB_ENDPOINT_XFER_CONTROL ? 0 : ep_slot(addr);
	struct lkpi_ep *ep = ud->eps[slot];

	if (ep)
		return ep;
	ep = kzalloc(sizeof(*ep), GFP_KERNEL);
	if (!ep)
		return NULL;
	ep->ud = ud;
	ep->addr = addr;
	ep->type = type;
	INIT_LIST_HEAD(&ep->q);
	spin_lock_init(&ep->lock);
	init_waitqueue_head(&ep->wq);
	INIT_LIST_HEAD(&ep->iso);
	ep->th = kthread_run(type == USB_ENDPOINT_XFER_ISOC ? iso_thread : ep_thread, ep,
			     "lkpi-usb-ep%02x", addr);
	if (type == USB_ENDPOINT_XFER_ISOC && !IS_ERR(ep->th))
		sched_set_fifo(ep->th);
	if (IS_ERR(ep->th)) {
		kfree(ep);
		return NULL;
	}
	ud->eps[slot] = ep;
	return ep;
}

static struct lkpi_usbdev *to_ud(struct usb_device *udev)
{
	return container_of(udev, struct lkpi_usbdev, udev);
}

int usb_submit_urb(struct urb *urb, gfp_t mem_flags)
{
	struct lkpi_usbdev *ud;
	struct usb_host_endpoint *he;
	struct lkpi_ep *ep;
	unsigned long flags;
	int epn;
	u8 type, addr;

	if (!urb || !urb->complete)
		return -EINVAL;
	if (!urb->dev || urb->dev->state == USB_STATE_NOTATTACHED)
		return -ENODEV;
	if (atomic_read(&urb->reject))
		return -EPERM;
	ud = to_ud(urb->dev);
	if (ud->gone)
		return -ENODEV;
	if (!list_empty(&urb->urb_list) || atomic_read(&urb->use_count))
		return -EBUSY;
	epn = usb_pipeendpoint(urb->pipe);
	if (usb_pipecontrol(urb->pipe)) {
		he = &urb->dev->ep0;
		type = USB_ENDPOINT_XFER_CONTROL;
		addr = 0;
	} else {
		he = usb_pipein(urb->pipe) ? urb->dev->ep_in[epn] : urb->dev->ep_out[epn];
		if (!he)
			return -ENOENT;
		type = usb_endpoint_type(&he->desc);
		addr = he->desc.bEndpointAddress;
	}
	if (type == USB_ENDPOINT_XFER_ISOC && urb->number_of_packets <= 0)
		return -EINVAL;
	urb->ep = he;
	urb->status = -EINPROGRESS;
	urb->actual_length = 0;
	urb->unlinked = 0;
	ep = ep_get(ud, addr, type);
	if (!ep)
		return -ENOMEM;
	usb_get_urb(urb);
	atomic_inc(&urb->use_count);
	spin_lock_irqsave(&ep->lock, flags);
	list_add_tail(&urb->urb_list, &ep->q);
	spin_unlock_irqrestore(&ep->lock, flags);
	wake_up(&ep->wq);
	return 0;
}
EXPORT_SYMBOL(usb_submit_urb);

int usb_unlink_urb(struct urb *urb)
{
	struct lkpi_usbdev *ud;
	struct lkpi_ep *ep;

	if (!urb)
		return -EINVAL;
	if (!urb->dev)
		return -ENODEV;
	if (!atomic_read(&urb->use_count))
		return -EBUSY;
	ud = to_ud(urb->dev);
	urb->unlinked = -ECONNRESET;
	if (usb_pipecontrol(urb->pipe))
		ep = ud->eps[0];
	else
		ep = ud->eps[ep_slot(urb->ep ? urb->ep->desc.bEndpointAddress : 0)];
	if (ep)
		wake_up(&ep->wq);
	return -EINPROGRESS;
}
EXPORT_SYMBOL(usb_unlink_urb);

void usb_kill_urb(struct urb *urb)
{
	struct lkpi_usbdev *ud;

	if (!urb || !urb->dev)
		return;
	ud = to_ud(urb->dev);
	atomic_inc(&urb->reject);
	usb_unlink_urb(urb);
	wait_event(ud->idle_wq, !atomic_read(&urb->use_count));
	atomic_dec(&urb->reject);
}
EXPORT_SYMBOL(usb_kill_urb);

void usb_poison_urb(struct urb *urb)
{
	if (!urb)
		return;
	atomic_inc(&urb->reject);
	if (urb->dev) {
		usb_unlink_urb(urb);
		wait_event(to_ud(urb->dev)->idle_wq, !atomic_read(&urb->use_count));
	}
}
EXPORT_SYMBOL(usb_poison_urb);

void usb_unpoison_urb(struct urb *urb)
{
	if (urb)
		atomic_dec(&urb->reject);
}
EXPORT_SYMBOL(usb_unpoison_urb);

void usb_block_urb(struct urb *urb)
{
	if (urb)
		atomic_inc(&urb->reject);
}
EXPORT_SYMBOL(usb_block_urb);

int usb_pipe_type_check(struct usb_device *dev, unsigned int pipe)
{
	return 0;
}
EXPORT_SYMBOL(usb_pipe_type_check);

int usb_urb_ep_type_check(const struct urb *urb)
{
	return 0;
}
EXPORT_SYMBOL(usb_urb_ep_type_check);

void *usb_alloc_coherent(struct usb_device *dev, size_t size, gfp_t mem_flags, dma_addr_t *dma)
{
	if (dma)
		*dma = 0;
	return kmalloc(size, mem_flags);
}
EXPORT_SYMBOL(usb_alloc_coherent);

void usb_free_coherent(struct usb_device *dev, size_t size, void *addr, dma_addr_t dma)
{
	kfree(addr);
}
EXPORT_SYMBOL(usb_free_coherent);

/* ---------------------------------------------------------------------- */
/* Transferencias sincronas                                                */
/* ---------------------------------------------------------------------- */

int usb_control_msg(struct usb_device *dev, unsigned int pipe, __u8 request, __u8 requesttype,
		    __u16 value, __u16 index, void *data, __u16 size, int timeout)
{
	struct lkpi_usbdev *ud = to_ud(dev);
	int rc;

	if (ud->gone)
		return -ENODEV;
	rc = lkpi_usb_ctrl(ud->h, requesttype, request, value, index, data, size,
			   timeout > 0 ? timeout : 5000);
	return rc;
}
EXPORT_SYMBOL(usb_control_msg);

int usb_control_msg_send(struct usb_device *dev, __u8 endpoint, __u8 request, __u8 requesttype,
			 __u16 value, __u16 index, const void *driver_data, __u16 size, int timeout,
			 gfp_t memflags)
{
	void *data = NULL;
	int rc;

	if (size) {
		data = kmemdup(driver_data, size, memflags);
		if (!data)
			return -ENOMEM;
	}
	rc = usb_control_msg(dev, usb_sndctrlpipe(dev, endpoint), request, requesttype, value, index,
			     data, size, timeout);
	kfree(data);
	if (rc < 0)
		return rc;
	return 0;
}
EXPORT_SYMBOL(usb_control_msg_send);

int usb_control_msg_recv(struct usb_device *dev, __u8 endpoint, __u8 request, __u8 requesttype,
			 __u16 value, __u16 index, void *driver_data, __u16 size, int timeout,
			 gfp_t memflags)
{
	void *data = NULL;
	int rc;

	if (size) {
		data = kmalloc(size, memflags);
		if (!data)
			return -ENOMEM;
	}
	rc = usb_control_msg(dev, usb_rcvctrlpipe(dev, endpoint), request, requesttype, value, index,
			     data, size, timeout);
	if (rc < 0 || rc != size) {
		kfree(data);
		return rc < 0 ? rc : -EREMOTEIO;
	}
	if (size)
		memcpy(driver_data, data, size);
	kfree(data);
	return 0;
}
EXPORT_SYMBOL(usb_control_msg_recv);

static int sync_xfer(struct usb_device *dev, unsigned int pipe, void *data, int len, int *actual,
		     int timeout)
{
	struct lkpi_usbdev *ud = to_ud(dev);
	struct usb_host_endpoint *he;
	int epn = usb_pipeendpoint(pipe), act = 0, rc;

	if (ud->gone)
		return -ENODEV;
	he = usb_pipein(pipe) ? dev->ep_in[epn] : dev->ep_out[epn];
	if (!he)
		return -EINVAL;
	rc = lkpi_usb_xfer(ud->h, he->desc.bEndpointAddress, usb_endpoint_type(&he->desc),
			   usb_endpoint_maxp(&he->desc), he->desc.bInterval, data, len,
			   timeout > 0 ? timeout : 5000, &act);
	if (actual)
		*actual = act;
	return rc;
}

int usb_bulk_msg(struct usb_device *usb_dev, unsigned int pipe, void *data, int len,
		 int *actual_length, int timeout)
{
	return sync_xfer(usb_dev, pipe, data, len, actual_length, timeout);
}
EXPORT_SYMBOL(usb_bulk_msg);

int usb_interrupt_msg(struct usb_device *usb_dev, unsigned int pipe, void *data, int len,
		      int *actual_length, int timeout)
{
	return sync_xfer(usb_dev, pipe, data, len, actual_length, timeout);
}
EXPORT_SYMBOL(usb_interrupt_msg);

int usb_clear_halt(struct usb_device *dev, int pipe)
{
	int ep = usb_pipeendpoint(pipe) | (usb_pipein(pipe) ? USB_DIR_IN : 0);
	int rc = usb_control_msg(dev, usb_sndctrlpipe(dev, 0), USB_REQ_CLEAR_FEATURE,
				 USB_RECIP_ENDPOINT, USB_ENDPOINT_HALT, ep, NULL, 0, 1000);

	return rc < 0 ? rc : 0;
}
EXPORT_SYMBOL(usb_clear_halt);

int usb_get_descriptor(struct usb_device *dev, unsigned char type, unsigned char index, void *buf,
		       int size)
{
	return usb_control_msg(dev, usb_rcvctrlpipe(dev, 0), USB_REQ_GET_DESCRIPTOR, USB_DIR_IN,
			       (type << 8) + index, 0, buf, size, 1000);
}
EXPORT_SYMBOL(usb_get_descriptor);

int usb_get_status(struct usb_device *dev, int recip, int type, int target, void *data)
{
	int rc = usb_control_msg(dev, usb_rcvctrlpipe(dev, 0), USB_REQ_GET_STATUS,
				 USB_DIR_IN | recip, 0, target, data, 2, 1000);

	return rc < 0 ? rc : (rc == 2 ? 0 : -EIO);
}
EXPORT_SYMBOL(usb_get_status);

int usb_string(struct usb_device *dev, int index, char *buf, size_t size)
{
	unsigned char *tbuf;
	int rc, i, len;

	if (!size || !buf || index <= 0)
		return -EINVAL;
	tbuf = kmalloc(256, GFP_KERNEL);
	if (!tbuf)
		return -ENOMEM;
	rc = usb_control_msg(dev, usb_rcvctrlpipe(dev, 0), USB_REQ_GET_DESCRIPTOR, USB_DIR_IN,
			     (USB_DT_STRING << 8) + index, 0x0409, tbuf, 255, 1000);
	if (rc < 2) {
		kfree(tbuf);
		return rc < 0 ? rc : -EINVAL;
	}
	len = min_t(int, tbuf[0], rc);
	for (i = 0; i < (len - 2) / 2 && i < (int)size - 1; i++) {
		u16 c = tbuf[2 + 2 * i] | (tbuf[3 + 2 * i] << 8);

		buf[i] = c < 0x80 ? c : '?';
	}
	buf[i] = 0;
	kfree(tbuf);
	return i;
}
EXPORT_SYMBOL(usb_string);

char *usb_cache_string(struct usb_device *udev, int index)
{
	char *buf, *smallbuf = NULL;

	if (index <= 0)
		return NULL;
	buf = kmalloc(256, GFP_KERNEL);
	if (buf && usb_string(udev, index, buf, 256) > 0) {
		smallbuf = kstrdup(buf, GFP_KERNEL);
	}
	kfree(buf);
	return smallbuf;
}
EXPORT_SYMBOL(usb_cache_string);

/* descriptores -------------------------------------------------------- */

struct usb_interface *usb_ifnum_to_if(const struct usb_device *dev, unsigned ifnum)
{
	struct usb_host_config *config = dev->actconfig;
	int i;

	if (!config)
		return NULL;
	for (i = 0; i < config->desc.bNumInterfaces; i++)
		if (config->interface[i]->altsetting[0].desc.bInterfaceNumber == ifnum)
			return config->interface[i];
	return NULL;
}
EXPORT_SYMBOL(usb_ifnum_to_if);

struct usb_host_interface *usb_altnum_to_altsetting(const struct usb_interface *intf,
						    unsigned int altnum)
{
	int i;

	for (i = 0; i < intf->num_altsetting; i++)
		if (intf->altsetting[i].desc.bAlternateSetting == altnum)
			return &intf->altsetting[i];
	return NULL;
}
EXPORT_SYMBOL(usb_altnum_to_altsetting);

static void set_active_endpoints(struct usb_device *dev, struct usb_host_interface *alt)
{
	int i;

	for (i = 0; i < alt->desc.bNumEndpoints; i++) {
		struct usb_host_endpoint *e = &alt->endpoint[i];
		int n = usb_endpoint_num(&e->desc);

		if (usb_endpoint_dir_in(&e->desc))
			dev->ep_in[n] = e;
		else
			dev->ep_out[n] = e;
	}
}

int usb_set_interface(struct usb_device *dev, int ifnum, int alternate)
{
	struct lkpi_usbdev *ud = to_ud(dev);
	struct usb_interface *intf = usb_ifnum_to_if(dev, ifnum);
	struct usb_host_interface *alt;
	int rc, i;

	if (!intf)
		return -EINVAL;
	alt = usb_altnum_to_altsetting(intf, alternate);
	if (!alt)
		return -EINVAL;
	rc = usb_control_msg(dev, usb_sndctrlpipe(dev, 0), USB_REQ_SET_INTERFACE, USB_RECIP_INTERFACE,
			     alternate, ifnum, NULL, 0, 5000);
	if (rc < 0)
		return rc;
	intf->cur_altsetting = alt;
	set_active_endpoints(dev, alt);
	lkpi_usb_ep_forget(ud->h);
	/* ALSA envia los URB isocronos con las IRQ cerradas: el hilo del endpoint se crea ya */
	for (i = 0; i < alt->desc.bNumEndpoints; i++)
		if (usb_endpoint_xfer_isoc(&alt->endpoint[i].desc))
			ep_get(ud, alt->endpoint[i].desc.bEndpointAddress, USB_ENDPOINT_XFER_ISOC);
	return 0;
}
EXPORT_SYMBOL(usb_set_interface);

int usb_reset_configuration(struct usb_device *dev)
{
	return 0;
}
EXPORT_SYMBOL(usb_reset_configuration);

int usb_reset_device(struct usb_device *dev)
{
	return 0;
}
EXPORT_SYMBOL(usb_reset_device);

void usb_queue_reset_device(struct usb_interface *dev) { }
EXPORT_SYMBOL(usb_queue_reset_device);

int usb_lock_device_for_reset(struct usb_device *udev, const struct usb_interface *iface)
{
	return 0;
}
EXPORT_SYMBOL(usb_lock_device_for_reset);

void usb_reset_endpoint(struct usb_device *dev, unsigned int epaddr) { }
EXPORT_SYMBOL(usb_reset_endpoint);

struct usb_device *usb_get_dev(struct usb_device *dev)
{
	if (dev)
		get_device(&dev->dev);
	return dev;
}
EXPORT_SYMBOL(usb_get_dev);

void usb_put_dev(struct usb_device *dev)
{
	if (dev)
		put_device(&dev->dev);
}
EXPORT_SYMBOL(usb_put_dev);

struct usb_interface *usb_get_intf(struct usb_interface *intf)
{
	if (intf)
		get_device(&intf->dev);
	return intf;
}
EXPORT_SYMBOL(usb_get_intf);

void usb_put_intf(struct usb_interface *intf)
{
	if (intf)
		put_device(&intf->dev);
}
EXPORT_SYMBOL(usb_put_intf);

int usb_disabled(void)
{
	return 0;
}
EXPORT_SYMBOL(usb_disabled);

int __usb_get_extra_descriptor(char *buffer, unsigned size, unsigned char type, void **ptr,
			       size_t minsize)
{
	struct usb_descriptor_header *header;

	while (size >= sizeof(struct usb_descriptor_header)) {
		header = (struct usb_descriptor_header *)buffer;
		if (header->bLength < 2 || header->bLength > size) {
			return -1;
		}
		if (header->bDescriptorType == type && header->bLength >= minsize) {
			*ptr = header;
			return 0;
		}
		buffer += header->bLength;
		size -= header->bLength;
	}
	return -1;
}
EXPORT_SYMBOL(__usb_get_extra_descriptor);

bool usb_check_bulk_endpoints(const struct usb_interface *intf, const u8 *ep_addrs)
{
	const struct usb_host_interface *alt = intf->cur_altsetting;
	int i;

	for (; *ep_addrs; ep_addrs++) {
		bool found = false;

		for (i = 0; i < alt->desc.bNumEndpoints; i++) {
			const struct usb_endpoint_descriptor *d = &alt->endpoint[i].desc;

			if (d->bEndpointAddress == *ep_addrs && usb_endpoint_xfer_bulk(d))
				found = true;
		}
		if (!found)
			return false;
	}
	return true;
}
EXPORT_SYMBOL(usb_check_bulk_endpoints);

bool usb_check_int_endpoints(const struct usb_interface *intf, const u8 *ep_addrs)
{
	const struct usb_host_interface *alt = intf->cur_altsetting;
	int i;

	for (; *ep_addrs; ep_addrs++) {
		bool found = false;

		for (i = 0; i < alt->desc.bNumEndpoints; i++) {
			const struct usb_endpoint_descriptor *d = &alt->endpoint[i].desc;

			if (d->bEndpointAddress == *ep_addrs && usb_endpoint_xfer_int(d))
				found = true;
		}
		if (!found)
			return false;
	}
	return true;
}
EXPORT_SYMBOL(usb_check_int_endpoints);

/* Tramas de 1 ms: snd-usb-audio solo usa la diferencia (retardo entre URB). */
int usb_get_current_frame_number(struct usb_device *dev)
{
	return (int)(ktime_to_ms(ktime_get()) & 0x7ff);
}
EXPORT_SYMBOL(usb_get_current_frame_number);

/* ---------------------------------------------------------------------- */
/* Interfaces y enlace con drivers                                         */
/* ---------------------------------------------------------------------- */

int usb_driver_claim_interface(struct usb_driver *driver, struct usb_interface *iface, void *data)
{
	if (iface->condition == USB_INTERFACE_BOUND)
		return -EBUSY;
	iface->condition = USB_INTERFACE_BOUND;
	dev_set_drvdata(&iface->dev, data);
	return 0;
}
EXPORT_SYMBOL(usb_driver_claim_interface);

void usb_driver_release_interface(struct usb_driver *driver, struct usb_interface *iface)
{
	if (iface->condition != USB_INTERFACE_BOUND)
		return;
	iface->condition = USB_INTERFACE_UNBOUND;
	dev_set_drvdata(&iface->dev, NULL);
}
EXPORT_SYMBOL(usb_driver_release_interface);

/* Linux: usb_match_one_id (drivers/usb/core/driver.c) */
bool usb_match_device(struct usb_device *dev, const struct usb_device_id *id)
{
	if ((id->match_flags & USB_DEVICE_ID_MATCH_VENDOR) &&
	    id->idVendor != le16_to_cpu(dev->descriptor.idVendor))
		return false;
	if ((id->match_flags & USB_DEVICE_ID_MATCH_PRODUCT) &&
	    id->idProduct != le16_to_cpu(dev->descriptor.idProduct))
		return false;
	if ((id->match_flags & USB_DEVICE_ID_MATCH_DEV_LO) &&
	    (id->bcdDevice_lo > le16_to_cpu(dev->descriptor.bcdDevice)))
		return false;
	if ((id->match_flags & USB_DEVICE_ID_MATCH_DEV_HI) &&
	    (id->bcdDevice_hi < le16_to_cpu(dev->descriptor.bcdDevice)))
		return false;
	if ((id->match_flags & USB_DEVICE_ID_MATCH_DEV_CLASS) &&
	    (id->bDeviceClass != dev->descriptor.bDeviceClass))
		return false;
	if ((id->match_flags & USB_DEVICE_ID_MATCH_DEV_SUBCLASS) &&
	    (id->bDeviceSubClass != dev->descriptor.bDeviceSubClass))
		return false;
	if ((id->match_flags & USB_DEVICE_ID_MATCH_DEV_PROTOCOL) &&
	    (id->bDeviceProtocol != dev->descriptor.bDeviceProtocol))
		return false;
	return true;
}

static bool match_intf(const struct usb_interface *intf, const struct usb_device_id *id,
		       const struct usb_device_descriptor *dd)
{
	const struct usb_interface_descriptor *d = &intf->cur_altsetting->desc;

	/* como Linux: con una clase de dispositivo no generica, solo si la tabla la pide */
	if (dd->bDeviceClass != USB_CLASS_PER_INTERFACE && dd->bDeviceClass != 0xff &&
	    !(id->match_flags & USB_DEVICE_ID_MATCH_DEV_CLASS) && (id->match_flags &
	    (USB_DEVICE_ID_MATCH_INT_CLASS | USB_DEVICE_ID_MATCH_INT_SUBCLASS |
	     USB_DEVICE_ID_MATCH_INT_PROTOCOL)) && false)
		return false;
	if ((id->match_flags & USB_DEVICE_ID_MATCH_INT_CLASS) &&
	    (id->bInterfaceClass != d->bInterfaceClass))
		return false;
	if ((id->match_flags & USB_DEVICE_ID_MATCH_INT_SUBCLASS) &&
	    (id->bInterfaceSubClass != d->bInterfaceSubClass))
		return false;
	if ((id->match_flags & USB_DEVICE_ID_MATCH_INT_PROTOCOL) &&
	    (id->bInterfaceProtocol != d->bInterfaceProtocol))
		return false;
	if ((id->match_flags & USB_DEVICE_ID_MATCH_INT_NUMBER) &&
	    (id->bInterfaceNumber != d->bInterfaceNumber))
		return false;
	return true;
}

static bool id_is_end(const struct usb_device_id *id)
{
	return !id->idVendor && !id->match_flags && !id->bDeviceClass && !id->bInterfaceClass &&
	       !id->driver_info;
}

const struct usb_device_id *usb_match_id(struct usb_interface *interface,
					 const struct usb_device_id *id)
{
	struct usb_device *dev;

	if (!id)
		return NULL;
	dev = interface_to_usbdev(interface);
	for (; !id_is_end(id); id++)
		if (usb_match_device(dev, id) && match_intf(interface, id, &dev->descriptor))
			return id;
	return NULL;
}
EXPORT_SYMBOL(usb_match_id);

int usb_match_one_id(struct usb_interface *interface, const struct usb_device_id *id)
{
	struct usb_device *dev = interface_to_usbdev(interface);

	return usb_match_device(dev, id) && match_intf(interface, id, &dev->descriptor);
}
EXPORT_SYMBOL(usb_match_one_id);

struct usb_interface *usb_find_interface(struct usb_driver *drv, int minor)
{
	return NULL;
}
EXPORT_SYMBOL(usb_find_interface);

/* ---------------------------------------------------------------------- */
/* Montaje de las estructuras de Linux a partir del descriptor en bruto     */
/* ---------------------------------------------------------------------- */

static int build_config(struct lkpi_usbdev *ud, unsigned char *raw, int len)
{
	struct usb_host_config *cfg = &ud->cfg;
	int pos, nalt_total = 0, nep_total = 0;
	int ifaces[USB_MAXINTERFACES] = { 0 };
	struct usb_interface *intf[USB_MAXINTERFACES] = { NULL };
	int i;

	memcpy(&cfg->desc, raw, min_t(int, len, USB_DT_CONFIG_SIZE));
	if (len < USB_DT_CONFIG_SIZE || raw[1] != USB_DT_CONFIG)
		return -EINVAL;

	/* pasada 1: cuantas alternativas por interfaz y endpoints */
	for (pos = raw[0]; pos + 2 <= len && raw[pos] >= 2; pos += raw[pos]) {
		if (raw[pos + 1] == USB_DT_INTERFACE && raw[pos] >= USB_DT_INTERFACE_SIZE) {
			u8 n = raw[pos + 2];

			if (n < USB_MAXINTERFACES) {
				ifaces[n]++;
				nalt_total++;
			}
		} else if (raw[pos + 1] == USB_DT_ENDPOINT && raw[pos] >= USB_DT_ENDPOINT_SIZE) {
			nep_total++;
		}
	}
	if (!nalt_total)
		return -EINVAL;

	{
		struct usb_host_interface *alts = kcalloc(nalt_total, sizeof(*alts), GFP_KERNEL);
		struct usb_host_endpoint *eps = kcalloc(max(nep_total, 1), sizeof(*eps), GFP_KERNEL);
		int next_alt = 0, next_ep = 0;
		struct usb_host_interface *cur = NULL;
		u8 seen[USB_MAXINTERFACES] = { 0 };

		if (!alts || !eps) {
			kfree(alts);
			kfree(eps);
			return -ENOMEM;
		}
		ud->alts_blk = alts;
		ud->ep_blk = eps;
		for (i = 0; i < USB_MAXINTERFACES; i++) {
			if (!ifaces[i])
				continue;
			intf[i] = kzalloc(sizeof(*intf[i]), GFP_KERNEL);
			if (!intf[i])
				return -ENOMEM;
			intf[i]->altsetting = &alts[next_alt];
			intf[i]->num_altsetting = ifaces[i];
			next_alt += ifaces[i];
		}
		/* pasada 2: rellenar */
		cfg->extra = NULL;
		cfg->extralen = 0;
		for (pos = raw[0]; pos + 2 <= len && raw[pos] >= 2;) {
			unsigned char *d = raw + pos;
			int dl = d[0];

			if (pos + dl > len)
				break;
			if (d[1] == USB_DT_INTERFACE && dl >= USB_DT_INTERFACE_SIZE &&
			    d[2] < USB_MAXINTERFACES && intf[d[2]]) {
				struct usb_interface *it = intf[d[2]];

				cur = &it->altsetting[seen[d[2]]++];
				memcpy(&cur->desc, d, USB_DT_INTERFACE_SIZE);
				cur->endpoint = &eps[next_ep];
				cur->extra = NULL;
				cur->extralen = 0;
			} else if (d[1] == USB_DT_ENDPOINT && dl >= USB_DT_ENDPOINT_SIZE && cur) {
				struct usb_host_endpoint *e = &eps[next_ep++];

				memcpy(&e->desc, d, min(dl, (int)USB_DT_ENDPOINT_AUDIO_SIZE));
				e->enabled = 1;
			} else if (d[1] == USB_DT_INTERFACE_ASSOCIATION && !cur) {
				/* IAD: sin interpretar */
			} else if (cur && cur->desc.bNumEndpoints &&
				   cur->endpoint + cur->desc.bNumEndpoints > &eps[next_ep]) {
				/* extra de interfaz entre la interfaz y sus endpoints: se agrupa abajo */
			}
			pos += dl;
		}
		/* extras de cada alternativa: los bytes que siguen al descriptor de interfaz
		 * hasta el primer endpoint (o la siguiente interfaz) */
		memset(seen, 0, sizeof(seen));
		cur = NULL;
		{
			unsigned char *ext_start = NULL;

			for (pos = raw[0]; pos + 2 <= len && raw[pos] >= 2;) {
				unsigned char *d = raw + pos;
				int dl = d[0];

				if (pos + dl > len)
					break;
				if (d[1] == USB_DT_INTERFACE || d[1] == USB_DT_ENDPOINT) {
					if (cur && ext_start && !cur->extra) {
						cur->extra = ext_start;
						cur->extralen = d - ext_start;
					}
					ext_start = NULL;
					if (d[1] == USB_DT_INTERFACE && dl >= USB_DT_INTERFACE_SIZE &&
					    d[2] < USB_MAXINTERFACES && intf[d[2]]) {
						cur = &intf[d[2]]->altsetting[seen[d[2]]++];
						ext_start = d + dl;
					} else if (d[1] == USB_DT_ENDPOINT) {
						cur = cur;
					}
				}
				pos += dl;
			}
			if (cur && ext_start && !cur->extra && ext_start < raw + len) {
				cur->extra = ext_start;
				cur->extralen = raw + len - ext_start;
			}
		}
		/* el "extra" se aplica solo al tramo previo al primer endpoint: recortarlo */
		for (i = 0; i < USB_MAXINTERFACES; i++) {
			int a;

			if (!intf[i])
				continue;
			for (a = 0; a < intf[i]->num_altsetting; a++) {
				struct usb_host_interface *h = &intf[i]->altsetting[a];
				int off = 0;

				while (h->extra && off + 2 <= h->extralen) {
					if (h->extra[off + 1] == USB_DT_ENDPOINT ||
					    h->extra[off + 1] == USB_DT_INTERFACE)
						break;
					off += h->extra[off] ? h->extra[off] : h->extralen;
				}
				if (h->extra && off < h->extralen)
					h->extralen = off;
				if (h->extra && !h->extralen)
					h->extra = NULL;
			}
		}
	}
	/* cabecera de la configuracion: IADs */
	for (i = 0; i < USB_MAXINTERFACES; i++) {
		int a;

		if (!intf[i])
			continue;
		/* altsetting[0] por numero de alternativa */
		for (a = 0; a < intf[i]->num_altsetting; a++)
			if (intf[i]->altsetting[a].desc.bAlternateSetting == 0) {
				if (a) {
					struct usb_host_interface tmp = intf[i]->altsetting[0];

					intf[i]->altsetting[0] = intf[i]->altsetting[a];
					intf[i]->altsetting[a] = tmp;
				}
				break;
			}
		intf[i]->cur_altsetting = &intf[i]->altsetting[0];
	}
	{
		int k = 0;

		for (i = 0; i < USB_MAXINTERFACES; i++)
			if (intf[i]) {
				cfg->interface[k] = intf[i];
				ud->intfs[k] = intf[i];
				k++;
			}
		cfg->desc.bNumInterfaces = k;
	}
	return 0;
}

static void ep_stop_all(struct lkpi_usbdev *ud)
{
	int i;

	ud->gone = true;
	for (i = 0; i < ARRAY_SIZE(ud->eps); i++) {
		struct lkpi_ep *ep = ud->eps[i];

		if (!ep)
			continue;
		ep->stop = true;
		wake_up(&ep->wq);
	}
	for (i = 0; i < ARRAY_SIZE(ud->eps); i++) {
		struct lkpi_ep *ep = ud->eps[i];

		if (!ep)
			continue;
		kthread_stop(ep->th);
		kfree(ep);
		ud->eps[i] = NULL;
	}
}

static void ud_free(struct lkpi_usbdev *ud)
{
	int i;

	ep_stop_all(ud);
	for (i = 0; i < USB_MAXINTERFACES; i++)
		kfree(ud->intfs[i]);
	kfree(ud->alts_blk);
	kfree(ud->ep_blk);
	kfree(ud->rawcfg);
	kfree(ud->udev.product);
	kfree(ud->udev.manufacturer);
	kfree(ud->udev.serial);
	kfree(ud);
}

/* RNDIS: usb_choose_configuration salta una configuracion que empiece por RNDIS
 * (CDC-ACM vendor 2/2/0xff, Wireless Controller 0xe0/1/3, 0xef/4/1) si hay otra. */
static bool cfg_is_rndis(const unsigned char *raw, int len)
{
	int pos;

	for (pos = raw[0]; pos + 9 <= len && raw[pos] >= 2; pos += raw[pos])
		if (raw[pos + 1] == USB_DT_INTERFACE)
			return (raw[pos + 5] == USB_CLASS_COMM && raw[pos + 6] == 2 && raw[pos + 7] == 0xff) ||
			       (raw[pos + 5] == USB_CLASS_WIRELESS_CONTROLLER && raw[pos + 6] == 1 &&
				raw[pos + 7] == 3) ||
			       (raw[pos + 5] == USB_CLASS_MISC && raw[pos + 6] == 4 && raw[pos + 7] == 1);
	return false;
}

static int fetch_cfg(struct lkpi_usbdev *ud, int i, unsigned char **out)
{
	unsigned char hdr[9], *raw;
	int total, rc;

	rc = usb_control_msg(&ud->udev, 0, USB_REQ_GET_DESCRIPTOR, USB_DIR_IN, (USB_DT_CONFIG << 8) + i,
			     0, hdr, 9, 1000);
	if (rc < 9)
		return rc < 0 ? rc : -EIO;
	total = hdr[2] | (hdr[3] << 8);
	raw = kmalloc(total, GFP_KERNEL);
	if (!raw)
		return -ENOMEM;
	rc = usb_control_msg(&ud->udev, 0, USB_REQ_GET_DESCRIPTOR, USB_DIR_IN, (USB_DT_CONFIG << 8) + i,
			     0, raw, total, 1000);
	if (rc < 9) {
		kfree(raw);
		return rc < 0 ? rc : -EIO;
	}
	*out = raw;
	return rc;
}

/* libera la configuracion montada para poder probar otra */
static void cfg_reset(struct lkpi_usbdev *ud)
{
	int i;

	ep_stop_all(ud);
	ud->gone = false;
	for (i = 0; i < USB_MAXINTERFACES; i++) {
		kfree(ud->intfs[i]);
		ud->intfs[i] = NULL;
	}
	kfree(ud->alts_blk);
	kfree(ud->ep_blk);
	kfree(ud->rawcfg);
	ud->alts_blk = NULL;
	ud->ep_blk = NULL;
	ud->rawcfg = NULL;
	memset(&ud->cfg, 0, sizeof(ud->cfg));
	memset(ud->udev.ep_in, 0, sizeof(ud->udev.ep_in));
	memset(ud->udev.ep_out, 0, sizeof(ud->udev.ep_out));
	ud->udev.config = ud->udev.actconfig = NULL;
	ud->bound = NULL;
}

/* ---------------------------------------------------------------------- */
/* Probe / remove desde el bus de Aurora                                   */
/* ---------------------------------------------------------------------- */

/* el kernel nos pasa solo el handle: la tabla (handle -> driver) la guardamos aqui */
struct lkpi_bind {
	void *h;
	struct lkpi_usbdev *ud;
	struct list_head node;
};
static LIST_HEAD(lkpi_binds);
static DEFINE_SPINLOCK(lkpi_binds_lock);

/* un probe por driver de Linux: el kernel llama a la misma funcion para todos, asi que cada
 * driver registra la suya con un trampolin que lleva su struct */
#define LKPI_MAX_DRVS 24
static struct lkpi_drv *lkpi_slots[LKPI_MAX_DRVS];

static int do_probe(struct lkpi_drv *ld, void *h, int idx)
{
	struct usb_driver *drv = ld->drv;
	struct lkpi_usbdev *ud;
	struct lkpi_usb_info info;
	struct usb_device *udev;
	u8 dd[18];
	int rc, nconf, cfgval = 0, i, c, norder;
	int order[8], rlens[8] = { 0 };
	unsigned char *raws[8] = { NULL };
	const struct usb_device_id *id;
	bool ok = false;
	struct lkpi_bind *b;

	ud = kzalloc(sizeof(*ud), GFP_KERNEL);
	if (!ud)
		return -ENOMEM;
	ud->h = h;
	ud->drv = ld;
	init_waitqueue_head(&ud->idle_wq);
	udev = &ud->udev;
	device_initialize(&udev->dev);
	lkpi_usb_info_get(h, &info);
	dev_set_name(&udev->dev, "%d-%u", 1, info.addr);
	udev->devnum = info.addr;
	snprintf(udev->devpath, sizeof(udev->devpath), "%u", info.addr);
	udev->route = info.route;
	udev->state = USB_STATE_CONFIGURED;
	udev->speed = info.speed == 1 ? USB_SPEED_LOW : info.speed == 2 ? USB_SPEED_FULL :
		      info.speed == 3 ? USB_SPEED_HIGH : info.speed == 4 ? USB_SPEED_SUPER :
		      info.speed >= 5 ? USB_SPEED_SUPER_PLUS : USB_SPEED_UNKNOWN;
	ud->bus.busnum = 1;
	ud->bus.bus_name = "xhci-user";
	udev->bus = &ud->bus;
	udev->product = kstrdup(info.product_name, GFP_KERNEL);
	udev->manufacturer = kstrdup(info.manufacturer, GFP_KERNEL);
	udev->serial = kstrdup(info.serial, GFP_KERNEL);
	udev->ep0.desc.bLength = USB_DT_ENDPOINT_SIZE;
	udev->ep0.desc.bDescriptorType = USB_DT_ENDPOINT;
	udev->ep0.desc.wMaxPacketSize = cpu_to_le16(64);
	udev->can_submit = 1;

	rc = lkpi_usb_ctrl(h, USB_DIR_IN, USB_REQ_GET_DESCRIPTOR, USB_DT_DEVICE << 8, 0, dd, 18, 2000);
	if (rc < 18) {
		rc = rc < 0 ? rc : -EIO;
		goto fail;
	}
	memcpy(&udev->descriptor, dd, 18);
	nconf = udev->descriptor.bNumConfigurations;
	if (nconf < 1)
		nconf = 1;
	if (nconf > 8)
		nconf = 8;
	for (i = 0; i < nconf; i++) {
		rc = fetch_cfg(ud, i, &raws[i]);
		if (rc < 0)
			goto fail;
		rlens[i] = rc;
	}
	/* candidatas: la que elegiria Linux primero, luego las demas */
	for (i = 0; i < nconf; i++)
		if (!cfg_is_rndis(raws[i], rlens[i]))
			break;
	order[0] = i < nconf ? i : 0;
	for (i = 0, norder = 1; i < nconf; i++)
		if (i != order[0])
			order[norder++] = i;

	for (c = 0; c < norder && !ok; c++) {
		int k = order[c], a;
		bool any = false;

		ud->rawcfg = raws[k];
		raws[k] = NULL;
		cfgval = ud->rawcfg[5];
		rc = build_config(ud, ud->rawcfg, rlens[k]);
		if (rc) {
			cfg_reset(ud);
			continue;
		}
		udev->config = &ud->cfg;
		udev->actconfig = &ud->cfg;
		for (i = 0; i < ud->cfg.desc.bNumInterfaces; i++) {
			struct usb_interface *it = ud->intfs[i];

			it->dev.parent = &udev->dev;
			it->usb_dev = &udev->dev;
			device_initialize(&it->dev);
			dev_set_name(&it->dev, "%d-%u:%u.%u", 1, info.addr, cfgval,
				     it->altsetting[0].desc.bInterfaceNumber);
			it->dev.parent = &udev->dev;
			for (a = 0; a < it->num_altsetting; a++)
				if (it->altsetting[a].desc.bAlternateSetting == 0)
					set_active_endpoints(udev, &it->altsetting[a]);
			it->condition = USB_INTERFACE_UNBOUND;
			for (id = drv->id_table; id && !id_is_end(id); id++)
				if (usb_match_device(udev, id) && match_intf(it, id, &udev->descriptor))
					any = true;
		}
		if (!any) {
			cfg_reset(ud);
			continue;
		}
		/* la configuracion activa del kernel puede ser otra */
		rc = lkpi_usb_ctrl(h, 0, USB_REQ_SET_CONFIGURATION, cfgval, 0, NULL, 0, 3000);
		if (rc < 0)
			pr_warn("usb: SET_CONFIGURATION(%d): %d\n", cfgval, rc);
		lkpi_usb_ep_forget(h);
		for (i = 0; i < ud->cfg.desc.bNumInterfaces && !ok; i++) {
			struct usb_interface *it = ud->intfs[i];

			if (it->condition == USB_INTERFACE_BOUND)
				continue;
			for (id = drv->id_table; id && !id_is_end(id); id++) {
				if (!usb_match_device(udev, id) || !match_intf(it, id, &udev->descriptor))
					continue;
				it->dev.driver = &drv->driver;
				lkpi_netdev_probe_begin(&it->dev);
				rc = drv->probe(it, id);
				lkpi_netdev_probe_end(&it->dev);
				if (!rc) {
					it->condition = USB_INTERFACE_BOUND;
					ud->bound = it;
					ok = true;
					break;
				}
				it->dev.driver = NULL;
			}
		}
		if (!ok)
			cfg_reset(ud);
	}
	for (i = 0; i < 8; i++) {
		kfree(raws[i]);
		raws[i] = NULL;
	}
	if (!ok) {
		rc = -ENODEV;
		goto fail;
	}
	b = kzalloc(sizeof(*b), GFP_KERNEL);
	if (!b) {
		/* sin registro no hay remove ordenado: seguimos igual y se pierde en la descarga */
		return 0;
	}
	b->h = h;
	b->ud = ud;
	spin_lock(&lkpi_binds_lock);
	list_add(&b->node, &lkpi_binds);
	spin_unlock(&lkpi_binds_lock);
	return 0;
fail:
	for (i = 0; i < 8; i++)
		kfree(raws[i]);
	ud_free(ud);
	return rc;
}

static void do_remove(void *h)
{
	struct lkpi_bind *b, *found = NULL;
	struct lkpi_usbdev *ud;
	int i;

	spin_lock(&lkpi_binds_lock);
	list_for_each_entry(b, &lkpi_binds, node)
		if (b->h == h) {
			found = b;
			list_del(&b->node);
			break;
		}
	spin_unlock(&lkpi_binds_lock);
	if (!found)
		return;
	ud = found->ud;
	kfree(found);
	ud->gone = true;
	if (ud->bound && ud->drv->drv->disconnect)
		ud->drv->drv->disconnect(ud->bound);
	for (i = 0; i < ud->cfg.desc.bNumInterfaces; i++)
		ud->intfs[i]->condition = USB_INTERFACE_UNBOUND;
	ud->udev.state = USB_STATE_NOTATTACHED;
	ud_free(ud);
}

/* trampolines: uno por driver (el kernel no pasa el contexto del driver) */
#define TRAMP(n) \
static int tramp_probe##n(void *h, int idx) { return lkpi_slots[n] ? do_probe(lkpi_slots[n], h, idx) : -ENODEV; } \
static void tramp_remove##n(void *h) { do_remove(h); }
TRAMP(0) TRAMP(1) TRAMP(2) TRAMP(3) TRAMP(4) TRAMP(5) TRAMP(6) TRAMP(7)
TRAMP(8) TRAMP(9) TRAMP(10) TRAMP(11) TRAMP(12) TRAMP(13) TRAMP(14) TRAMP(15)
TRAMP(16) TRAMP(17) TRAMP(18) TRAMP(19) TRAMP(20) TRAMP(21) TRAMP(22) TRAMP(23)
#define TP(n) { tramp_probe##n, tramp_remove##n }
static const struct { int (*probe)(void *, int); void (*remove)(void *); } lkpi_tramps[LKPI_MAX_DRVS] = {
	TP(0), TP(1), TP(2), TP(3), TP(4), TP(5), TP(6), TP(7), TP(8), TP(9), TP(10), TP(11),
	TP(12), TP(13), TP(14), TP(15), TP(16), TP(17), TP(18), TP(19), TP(20), TP(21), TP(22), TP(23),
};

static u16 xlat_flags(u16 f)
{
	u16 k = 0;

	if (f & USB_DEVICE_ID_MATCH_VENDOR)
		k |= 0x0001;
	if (f & USB_DEVICE_ID_MATCH_PRODUCT)
		k |= 0x0002;
	if (f & USB_DEVICE_ID_MATCH_DEV_CLASS)
		k |= 0x0004;
	if (f & USB_DEVICE_ID_MATCH_DEV_SUBCLASS)
		k |= 0x0008;
	if (f & USB_DEVICE_ID_MATCH_DEV_PROTOCOL)
		k |= 0x0010;
	if (f & USB_DEVICE_ID_MATCH_INT_CLASS)
		k |= 0x0020;
	if (f & USB_DEVICE_ID_MATCH_INT_SUBCLASS)
		k |= 0x0040;
	if (f & USB_DEVICE_ID_MATCH_INT_PROTOCOL)
		k |= 0x0080;
	return k;
}

int usb_register_driver(struct usb_driver *driver, struct module *owner, const char *mod_name)
{
	struct lkpi_drv *ld;
	const struct usb_device_id *id;
	int n = 0, i, slot;

	if (!driver->id_table)
		return -EINVAL;
	for (id = driver->id_table; !id_is_end(id); id++)
		n++;
	ld = kzalloc(sizeof(*ld), GFP_KERNEL);
	if (!ld)
		return -ENOMEM;
	ld->kids = kcalloc(n + 1, sizeof(*ld->kids), GFP_KERNEL);
	if (!ld->kids) {
		kfree(ld);
		return -ENOMEM;
	}
	for (i = 0; i < n; i++) {
		const struct usb_device_id *s = &driver->id_table[i];
		struct lkpi_usb_id *k = &ld->kids[i];

		k->match_flags = xlat_flags(s->match_flags);
		k->id_vendor = s->idVendor;
		k->id_product = s->idProduct;
		k->dev_class = s->bDeviceClass;
		k->dev_subclass = s->bDeviceSubClass;
		k->dev_protocol = s->bDeviceProtocol;
		k->int_class = s->bInterfaceClass;
		k->int_subclass = s->bInterfaceSubClass;
		k->int_protocol = s->bInterfaceProtocol;
		if (!k->match_flags) {	/* solo bcdDevice/numero de interfaz: nunca casa en el kernel */
			k->match_flags = 0x0001;
			k->id_vendor = 0;
		}
	}
	ld->nids = n;
	ld->drv = driver;
	driver->driver.name = driver->name;
	driver->driver.owner = owner;
	mutex_lock(&lkpi_drvs_lock);
	for (slot = 0; slot < LKPI_MAX_DRVS; slot++)
		if (!lkpi_slots[slot])
			break;
	if (slot == LKPI_MAX_DRVS) {
		mutex_unlock(&lkpi_drvs_lock);
		kfree(ld->kids);
		kfree(ld);
		return -ENOSPC;
	}
	lkpi_slots[slot] = ld;
	list_add(&ld->node, &lkpi_drvs);
	mutex_unlock(&lkpi_drvs_lock);
	ld->kdrv = lkpi_usb_drv_register(driver->name, ld->kids, n, lkpi_tramps[slot].probe,
					 lkpi_tramps[slot].remove);
	if (!ld->kdrv) {
		mutex_lock(&lkpi_drvs_lock);
		lkpi_slots[slot] = NULL;
		list_del(&ld->node);
		mutex_unlock(&lkpi_drvs_lock);
		kfree(ld->kids);
		kfree(ld);
		return -ENOMEM;
	}
	pr_info("usbcore: driver '%s' registrado (%d IDs)\n", driver->name, n);
	return 0;
}
EXPORT_SYMBOL(usb_register_driver);

void usb_deregister(struct usb_driver *driver)
{
	struct lkpi_drv *ld, *found = NULL;
	int slot;

	mutex_lock(&lkpi_drvs_lock);
	list_for_each_entry(ld, &lkpi_drvs, node)
		if (ld->drv == driver) {
			found = ld;
			list_del(&ld->node);
			break;
		}
	for (slot = 0; slot < LKPI_MAX_DRVS; slot++)
		if (lkpi_slots[slot] == found)
			lkpi_slots[slot] = NULL;
	mutex_unlock(&lkpi_drvs_lock);
	if (!found)
		return;
	lkpi_usb_drv_unregister(found->kdrv);
	kfree(found->kids);
	kfree(found);
}
EXPORT_SYMBOL(usb_deregister);


/* ---------------------------------------------------------------------- */
/* crc16() y sha256(): lib/crc16.c y lib/crypto/sha256.c, compactos          */
/* ---------------------------------------------------------------------- */
static u16 const crc16_table[256] = {
	0x0000, 0xc0c1, 0xc181, 0x0140, 0xc301, 0x03c0, 0x0280, 0xc241,
	0xc601, 0x06c0, 0x0780, 0xc741, 0x0500, 0xc5c1, 0xc481, 0x0440,
	0xcc01, 0x0cc0, 0x0d80, 0xcd41, 0x0f00, 0xcfc1, 0xce81, 0x0e40,
	0x0a00, 0xcac1, 0xcb81, 0x0b40, 0xc901, 0x09c0, 0x0880, 0xc841,
	0xd801, 0x18c0, 0x1980, 0xd941, 0x1b00, 0xdbc1, 0xda81, 0x1a40,
	0x1e00, 0xdec1, 0xdf81, 0x1f40, 0xdd01, 0x1dc0, 0x1c80, 0xdc41,
	0x1400, 0xd4c1, 0xd581, 0x1540, 0xd701, 0x17c0, 0x1680, 0xd641,
	0xd201, 0x12c0, 0x1380, 0xd341, 0x1100, 0xd1c1, 0xd081, 0x1040,
	0xf001, 0x30c0, 0x3180, 0xf141, 0x3300, 0xf3c1, 0xf281, 0x3240,
	0x3600, 0xf6c1, 0xf781, 0x3740, 0xf501, 0x35c0, 0x3480, 0xf441,
	0x3c00, 0xfcc1, 0xfd81, 0x3d40, 0xff01, 0x3fc0, 0x3e80, 0xfe41,
	0xfa01, 0x3ac0, 0x3b80, 0xfb41, 0x3900, 0xf9c1, 0xf881, 0x3840,
	0x2800, 0xe8c1, 0xe981, 0x2940, 0xeb01, 0x2bc0, 0x2a80, 0xea41,
	0xee01, 0x2ec0, 0x2f80, 0xef41, 0x2d00, 0xedc1, 0xec81, 0x2c40,
	0xe401, 0x24c0, 0x2580, 0xe541, 0x2700, 0xe7c1, 0xe681, 0x2640,
	0x2200, 0xe2c1, 0xe381, 0x2340, 0xe101, 0x21c0, 0x2080, 0xe041,
	0xa001, 0x60c0, 0x6180, 0xa141, 0x6300, 0xa3c1, 0xa281, 0x6240,
	0x6600, 0xa6c1, 0xa781, 0x6740, 0xa501, 0x65c0, 0x6480, 0xa441,
	0x6c00, 0xacc1, 0xad81, 0x6d40, 0xaf01, 0x6fc0, 0x6e80, 0xae41,
	0xaa01, 0x6ac0, 0x6b80, 0xab41, 0x6900, 0xa9c1, 0xa881, 0x6840,
	0x7800, 0xb8c1, 0xb981, 0x7940, 0xbb01, 0x7bc0, 0x7a80, 0xba41,
	0xbe01, 0x7ec0, 0x7f80, 0xbf41, 0x7d00, 0xbdc1, 0xbc81, 0x7c40,
	0xb401, 0x74c0, 0x7580, 0xb541, 0x7700, 0xb7c1, 0xb681, 0x7640,
	0x7200, 0xb2c1, 0xb381, 0x7340, 0xb101, 0x71c0, 0x7080, 0xb041,
	0x5000, 0x90c1, 0x9181, 0x5140, 0x9301, 0x53c0, 0x5280, 0x9241,
	0x9601, 0x56c0, 0x5780, 0x9741, 0x5500, 0x95c1, 0x9481, 0x5440,
	0x9c01, 0x5cc0, 0x5d80, 0x9d41, 0x5f00, 0x9fc1, 0x9e81, 0x5e40,
	0x5a00, 0x9ac1, 0x9b81, 0x5b40, 0x9901, 0x59c0, 0x5880, 0x9841,
	0x8801, 0x48c0, 0x4980, 0x8941, 0x4b00, 0x8bc1, 0x8a81, 0x4a40,
	0x4e00, 0x8ec1, 0x8f81, 0x4f40, 0x8d01, 0x4dc0, 0x4c80, 0x8c41,
	0x4400, 0x84c1, 0x8581, 0x4540, 0x8701, 0x47c0, 0x4680, 0x8641,
	0x8201, 0x42c0, 0x4380, 0x8341, 0x4100, 0x81c1, 0x8081, 0x4040
};

u16 crc16(u16 crc, const u8 *buffer, size_t len)
{
	while (len--)
		crc = (crc >> 8) ^ crc16_table[(crc ^ *buffer++) & 0xff];
	return crc;
}
EXPORT_SYMBOL(crc16);

static const u32 sha_k[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha_block(u32 h[8], const u8 *p)
{
	u32 w[64], a, b, c, d, e, f, g, hh, t1, t2;
	int i;

	for (i = 0; i < 16; i++)
		w[i] = (u32)p[4 * i] << 24 | (u32)p[4 * i + 1] << 16 | (u32)p[4 * i + 2] << 8 | p[4 * i + 3];
	for (; i < 64; i++) {
		u32 s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
		u32 s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);

		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = h[0]; b = h[1]; c = h[2]; d = h[3]; e = h[4]; f = h[5]; g = h[6]; hh = h[7];
	for (i = 0; i < 64; i++) {
		t1 = hh + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + sha_k[i] + w[i];
		t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
		hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
	}
	h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void sha256(const u8 *data, size_t len, u8 out[SHA256_DIGEST_SIZE])
{
	u32 h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
	u8 tail[128];
	size_t i, rem = len % 64, tl = rem < 56 ? 64 : 128;
	u64 bits = (u64)len * 8;

	for (i = 0; i + 64 <= len; i += 64)
		sha_block(h, data + i);
	memset(tail, 0, sizeof(tail));
	memcpy(tail, data + i, rem);
	tail[rem] = 0x80;
	for (i = 0; i < 8; i++)
		tail[tl - 1 - i] = bits >> (8 * i);
	sha_block(h, tail);
	if (tl == 128)
		sha_block(h, tail + 64);
	for (i = 0; i < 8; i++) {
		out[4 * i] = h[i] >> 24;
		out[4 * i + 1] = h[i] >> 16;
		out[4 * i + 2] = h[i] >> 8;
		out[4 * i + 3] = h[i];
	}
}
EXPORT_SYMBOL(sha256);

/* ---- cdc_parse_cdc_header (drivers/usb/core/message.c de Linux 6.18) ---- */
#include <linux/usb/cdc.h>
/**
 * cdc_parse_cdc_header - parse the extra headers present in CDC devices
 * @hdr: the place to put the results of the parsing
 * @intf: the interface for which parsing is requested
 * @buffer: pointer to the extra headers to be parsed
 * @buflen: length of the extra headers
 *
 * This evaluates the extra headers present in CDC devices which
 * bind the interfaces for data and control and provide details
 * about the capabilities of the device.
 *
 * Return: number of descriptors parsed or -EINVAL
 * if the header is contradictory beyond salvage
 */

int cdc_parse_cdc_header(struct usb_cdc_parsed_header *hdr,
				struct usb_interface *intf,
				u8 *buffer,
				int buflen)
{
	/* duplicates are ignored */
	struct usb_cdc_union_desc *union_header = NULL;

	/* duplicates are not tolerated */
	struct usb_cdc_header_desc *header = NULL;
	struct usb_cdc_ether_desc *ether = NULL;
	struct usb_cdc_mdlm_detail_desc *detail = NULL;
	struct usb_cdc_mdlm_desc *desc = NULL;

	unsigned int elength;
	int cnt = 0;

	memset(hdr, 0x00, sizeof(struct usb_cdc_parsed_header));
	hdr->phonet_magic_present = false;
	while (buflen > 0) {
		elength = buffer[0];
		if (!elength) {
			dev_err(&intf->dev, "skipping garbage byte\n");
			elength = 1;
			goto next_desc;
		}
		if ((buflen < elength) || (elength < 3)) {
			dev_err(&intf->dev, "invalid descriptor buffer length\n");
			break;
		}
		if (buffer[1] != USB_DT_CS_INTERFACE) {
			dev_err(&intf->dev, "skipping garbage\n");
			goto next_desc;
		}

		switch (buffer[2]) {
		case USB_CDC_UNION_TYPE: /* we've found it */
			if (elength < sizeof(struct usb_cdc_union_desc))
				goto next_desc;
			if (union_header) {
				dev_err(&intf->dev, "More than one union descriptor, skipping ...\n");
				goto next_desc;
			}
			union_header = (struct usb_cdc_union_desc *)buffer;
			break;
		case USB_CDC_COUNTRY_TYPE:
			if (elength < sizeof(struct usb_cdc_country_functional_desc))
				goto next_desc;
			hdr->usb_cdc_country_functional_desc =
				(struct usb_cdc_country_functional_desc *)buffer;
			break;
		case USB_CDC_HEADER_TYPE:
			if (elength != sizeof(struct usb_cdc_header_desc))
				goto next_desc;
			if (header)
				return -EINVAL;
			header = (struct usb_cdc_header_desc *)buffer;
			break;
		case USB_CDC_ACM_TYPE:
			if (elength < sizeof(struct usb_cdc_acm_descriptor))
				goto next_desc;
			hdr->usb_cdc_acm_descriptor =
				(struct usb_cdc_acm_descriptor *)buffer;
			break;
		case USB_CDC_ETHERNET_TYPE:
			if (elength != sizeof(struct usb_cdc_ether_desc))
				goto next_desc;
			if (ether)
				return -EINVAL;
			ether = (struct usb_cdc_ether_desc *)buffer;
			break;
		case USB_CDC_CALL_MANAGEMENT_TYPE:
			if (elength < sizeof(struct usb_cdc_call_mgmt_descriptor))
				goto next_desc;
			hdr->usb_cdc_call_mgmt_descriptor =
				(struct usb_cdc_call_mgmt_descriptor *)buffer;
			break;
		case USB_CDC_DMM_TYPE:
			if (elength < sizeof(struct usb_cdc_dmm_desc))
				goto next_desc;
			hdr->usb_cdc_dmm_desc =
				(struct usb_cdc_dmm_desc *)buffer;
			break;
		case USB_CDC_MDLM_TYPE:
			if (elength < sizeof(struct usb_cdc_mdlm_desc))
				goto next_desc;
			if (desc)
				return -EINVAL;
			desc = (struct usb_cdc_mdlm_desc *)buffer;
			break;
		case USB_CDC_MDLM_DETAIL_TYPE:
			if (elength < sizeof(struct usb_cdc_mdlm_detail_desc))
				goto next_desc;
			if (detail)
				return -EINVAL;
			detail = (struct usb_cdc_mdlm_detail_desc *)buffer;
			break;
		case USB_CDC_NCM_TYPE:
			if (elength < sizeof(struct usb_cdc_ncm_desc))
				goto next_desc;
			hdr->usb_cdc_ncm_desc = (struct usb_cdc_ncm_desc *)buffer;
			break;
		case USB_CDC_MBIM_TYPE:
			if (elength < sizeof(struct usb_cdc_mbim_desc))
				goto next_desc;

			hdr->usb_cdc_mbim_desc = (struct usb_cdc_mbim_desc *)buffer;
			break;
		case USB_CDC_MBIM_EXTENDED_TYPE:
			if (elength < sizeof(struct usb_cdc_mbim_extended_desc))
				goto next_desc;
			hdr->usb_cdc_mbim_extended_desc =
				(struct usb_cdc_mbim_extended_desc *)buffer;
			break;
		case CDC_PHONET_MAGIC_NUMBER:
			hdr->phonet_magic_present = true;
			break;
		default:
			/*
			 * there are LOTS more CDC descriptors that
			 * could legitimately be found here.
			 */
			dev_dbg(&intf->dev, "Ignoring descriptor: type %02x, length %ud\n",
					buffer[2], elength);
			goto next_desc;
		}
		cnt++;
next_desc:
		buflen -= elength;
		buffer += elength;
	}
	hdr->usb_cdc_union_desc = union_header;
	hdr->usb_cdc_header_desc = header;
	hdr->usb_cdc_mdlm_detail_desc = detail;
	hdr->usb_cdc_mdlm_desc = desc;
	hdr->usb_cdc_ether_desc = ether;
	return cnt;
}

EXPORT_SYMBOL(cdc_parse_cdc_header);


/* ---- busqueda de endpoints comunes (drivers/usb/core/usb.c) ---- */
int usb_find_common_endpoints(struct usb_host_interface *alt, struct usb_endpoint_descriptor **bulk_in,
			      struct usb_endpoint_descriptor **bulk_out,
			      struct usb_endpoint_descriptor **int_in,
			      struct usb_endpoint_descriptor **int_out)
{
	struct usb_endpoint_descriptor *epd;
	int i;

	if (bulk_in)
		*bulk_in = NULL;
	if (bulk_out)
		*bulk_out = NULL;
	if (int_in)
		*int_in = NULL;
	if (int_out)
		*int_out = NULL;
	for (i = 0; i < alt->desc.bNumEndpoints; ++i) {
		epd = &alt->endpoint[i].desc;
		if (bulk_in && !*bulk_in && usb_endpoint_is_bulk_in(epd))
			*bulk_in = epd;
		else if (bulk_out && !*bulk_out && usb_endpoint_is_bulk_out(epd))
			*bulk_out = epd;
		else if (int_in && !*int_in && usb_endpoint_is_int_in(epd))
			*int_in = epd;
		else if (int_out && !*int_out && usb_endpoint_is_int_out(epd))
			*int_out = epd;
		if ((!bulk_in || *bulk_in) && (!bulk_out || *bulk_out) && (!int_in || *int_in) &&
		    (!int_out || *int_out))
			return 0;
	}
	return -ENXIO;
}
EXPORT_SYMBOL(usb_find_common_endpoints);

int usb_find_common_endpoints_reverse(struct usb_host_interface *alt,
				      struct usb_endpoint_descriptor **bulk_in,
				      struct usb_endpoint_descriptor **bulk_out,
				      struct usb_endpoint_descriptor **int_in,
				      struct usb_endpoint_descriptor **int_out)
{
	struct usb_endpoint_descriptor *epd;
	int i;

	if (bulk_in)
		*bulk_in = NULL;
	if (bulk_out)
		*bulk_out = NULL;
	if (int_in)
		*int_in = NULL;
	if (int_out)
		*int_out = NULL;
	for (i = alt->desc.bNumEndpoints - 1; i >= 0; --i) {
		epd = &alt->endpoint[i].desc;
		if (bulk_in && !*bulk_in && usb_endpoint_is_bulk_in(epd))
			*bulk_in = epd;
		else if (bulk_out && !*bulk_out && usb_endpoint_is_bulk_out(epd))
			*bulk_out = epd;
		else if (int_in && !*int_in && usb_endpoint_is_int_in(epd))
			*int_in = epd;
		else if (int_out && !*int_out && usb_endpoint_is_int_out(epd))
			*int_out = epd;
		if ((!bulk_in || *bulk_in) && (!bulk_out || *bulk_out) && (!int_in || *int_in) &&
		    (!int_out || *int_out))
			return 0;
	}
	return -ENXIO;
}
EXPORT_SYMBOL(usb_find_common_endpoints_reverse);

/* drivers de dispositivo (selectores de configuracion de r8152...): sin efecto */
int usb_register_device_driver(struct usb_device_driver *new_udriver, struct module *owner)
{
	return 0;
}
EXPORT_SYMBOL(usb_register_device_driver);
void usb_deregister_device_driver(struct usb_device_driver *udriver) { }
EXPORT_SYMBOL(usb_deregister_device_driver);
void usb_enable_lpm(struct usb_device *udev) { }
EXPORT_SYMBOL(usb_enable_lpm);
int usb_disable_lpm(struct usb_device *udev) { return 0; }
EXPORT_SYMBOL(usb_disable_lpm);

static int __init lkpi_usbcore_init(void)
{
	pr_info("usbcore: USB de Linux sobre el bus USB de Aurora\n");
	return 0;
}
module_init(lkpi_usbcore_init);
MODULE_LICENSE("GPL");
