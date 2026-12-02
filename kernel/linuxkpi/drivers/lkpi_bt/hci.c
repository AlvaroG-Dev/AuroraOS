// SPDX-License-Identifier: GPL-2.0-only
/*
 * lkpi_bt: motor HCI minimo de AuroraOS (Plan_Bluetooth.md B1).
 *
 * Da a los controladores de Linux (btusb, btintel, btbcm, btrtl, btmtk, btqca)
 * el API de hci_core que usan (hci_alloc_dev, hci_register_dev, hci_recv_frame,
 * hci_cmd_sync...) sin la pila de sockets de Linux. Cada controlador queda como
 * /dev/hciN: lectura y escritura de tramas H4 (tipo + trama) para un servicio en
 * usuario que hace el init HCI, el escaneo y los perfiles.
 *
 * Al registrar: open() del driver y setup() (descarga de firmware), como en
 * Linux; el init HCI (Reset, Read Local Features...) lo hace el servicio.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/uaccess.h>
#include <linux/fs.h>
#include <linux/poll.h>
#include <linux/miscdevice.h>
#include <linux/workqueue.h>
#include <net/bluetooth/hci_core.h>

struct hci_raw {
	struct miscdevice misc;
	char name[8];
	struct hci_dev *hdev;
};

static atomic_t hci_next_id = ATOMIC_INIT(0);
static LIST_HEAD(hci_devs);
static DEFINE_MUTEX(hci_devs_lock);

/* ------------------------------------------------------------ motor */

struct hci_dev *hci_alloc_dev_priv(int sizeof_priv)
{
	struct hci_dev *hdev = kzalloc(sizeof(*hdev) + sizeof_priv, GFP_KERNEL);

	if (!hdev)
		return NULL;
	if (sizeof_priv)
		hdev->priv_area = hdev + 1;
	hdev->acl_mtu = 678;
	hdev->sco_mtu = 60;
	hdev->acl_pkts = 8;
	hdev->sco_pkts = 8;
	hdev->le_mtu = 0;
	atomic_set(&hdev->cmd_cnt, 1);
	mutex_init(&hdev->lock);
	mutex_init(&hdev->req_lock);
	init_waitqueue_head(&hdev->req_wait_q);
	init_waitqueue_head(&hdev->raw_wait);
	skb_queue_head_init(&hdev->rx_q);
	skb_queue_head_init(&hdev->raw_q);
	INIT_LIST_HEAD(&hdev->list);
	ida_init(&hdev->unset_handle_ida);
	return hdev;
}
EXPORT_SYMBOL(hci_alloc_dev_priv);

void hci_free_dev(struct hci_dev *hdev)
{
	kfree(hdev);
}
EXPORT_SYMBOL(hci_free_dev);

void hci_release_dev(struct hci_dev *hdev)
{
	kfree(hdev);
}
EXPORT_SYMBOL(hci_release_dev);

static void raw_queue(struct hci_dev *hdev, struct sk_buff *skb)
{
	struct sk_buff *c;

	if (!hdev->raw_open)
		return;
	c = skb_clone(skb, GFP_ATOMIC);
	if (!c)
		return;
	skb_queue_tail(&hdev->raw_q, c);
	wake_up_interruptible(&hdev->raw_wait);
}

/* Entrada de una trama del controlador. Consume el skb. */
int hci_recv_frame(struct hci_dev *hdev, struct sk_buff *skb)
{
	u8 type = hci_skb_pkt_type(skb);

	if (!hdev->registered && !test_bit(HCI_SETUP, hdev->dev_flags) && !hdev->req_pending) {
		kfree_skb(skb);
		return -ENXIO;
	}
	if (type == HCI_EVENT_PKT && skb->len >= HCI_EVENT_HDR_SIZE) {
		struct hci_event_hdr *eh = (void *)skb->data;
		u8 *p = skb->data + HCI_EVENT_HDR_SIZE;
		u8 evt = eh->evt;
		u16 plen = skb->len - HCI_EVENT_HDR_SIZE;

		hdev->stat.evt_rx++;
		if (hdev->req_pending) {
			struct sk_buff *rsp = NULL;
			int status = 0;

			if (evt == HCI_EV_CMD_COMPLETE && plen >= sizeof(struct hci_ev_cmd_complete)) {
				struct hci_ev_cmd_complete *cc = (void *)p;

				if (le16_to_cpu(cc->opcode) == hdev->sent_opcode) {
					if (hdev->req_event == 0 || hdev->req_event == HCI_EV_CMD_COMPLETE) {
						rsp = skb_clone(skb, GFP_ATOMIC);
						if (rsp) {
							skb_pull(rsp, HCI_EVENT_HDR_SIZE + sizeof(*cc));
							status = rsp->len ? rsp->data[0] : 0;
						}
						hdev->req_status = status ? -EIO : 1;
					}
				}
			} else if (evt == HCI_EV_CMD_STATUS && plen >= sizeof(struct hci_ev_cmd_status)) {
				struct hci_ev_cmd_status *cs = (void *)p;

				if (le16_to_cpu(cs->opcode) == hdev->sent_opcode && cs->status)
					hdev->req_status = -EIO;
			} else if (hdev->req_event && evt == hdev->req_event) {
				rsp = skb_clone(skb, GFP_ATOMIC);
				if (rsp)
					skb_pull(rsp, HCI_EVENT_HDR_SIZE);
				hdev->req_status = 1;
			}
			if (rsp)
				hdev->req_skb = rsp;
			if (hdev->req_status)
				wake_up_interruptible(&hdev->req_wait_q);
		}
	} else if (type == HCI_ACLDATA_PKT) {
		hdev->stat.acl_rx++;
	} else if (type == HCI_SCODATA_PKT) {
		hdev->stat.sco_rx++;
	}
	hdev->stat.byte_rx += skb->len;
	raw_queue(hdev, skb);
	kfree_skb(skb);
	return 0;
}
EXPORT_SYMBOL(hci_recv_frame);

int hci_recv_diag(struct hci_dev *hdev, struct sk_buff *skb)
{
	hci_skb_pkt_type(skb) = HCI_DIAG_PKT;
	raw_queue(hdev, skb);
	kfree_skb(skb);
	return 0;
}
EXPORT_SYMBOL(hci_recv_diag);

static int hci_send_skb(struct hci_dev *hdev, struct sk_buff *skb)
{
	if (hci_skb_pkt_type(skb) == HCI_COMMAND_PKT)
		hdev->stat.cmd_tx++;
	hdev->stat.byte_tx += skb->len;
	return hdev->send ? hdev->send(hdev, skb) : -ENODEV;
}

static struct sk_buff *hci_build_cmd(u16 opcode, u32 plen, const void *param)
{
	struct hci_command_hdr *hdr;
	struct sk_buff *skb = bt_skb_alloc(HCI_COMMAND_HDR_SIZE + plen, GFP_KERNEL);

	if (!skb)
		return NULL;
	hdr = skb_put(skb, HCI_COMMAND_HDR_SIZE);
	hdr->opcode = cpu_to_le16(opcode);
	hdr->plen = plen;
	if (plen)
		skb_put_data(skb, param, plen);
	hci_skb_pkt_type(skb) = HCI_COMMAND_PKT;
	hci_skb_opcode(skb) = opcode;
	return skb;
}

int hci_cmd_send(struct hci_dev *hdev, u16 opcode, u32 plen, const void *param)
{
	struct sk_buff *skb = hci_build_cmd(opcode, plen, param);

	if (!skb)
		return -ENOMEM;
	return hci_send_skb(hdev, skb);
}
EXPORT_SYMBOL(hci_cmd_send);

int __hci_cmd_send(struct hci_dev *hdev, u16 opcode, u32 plen, const void *param)
{
	return hci_cmd_send(hdev, opcode, plen, param);
}
EXPORT_SYMBOL(__hci_cmd_send);

/* Sin cola de trabajo de init: se ejecuta en linea y se avisa al destructor. */
int hci_cmd_sync_queue(struct hci_dev *hdev, hci_cmd_sync_work_func_t func, void *data,
		       hci_cmd_sync_work_destroy_t destroy)
{
	int err = func(hdev, data);

	if (destroy)
		destroy(hdev, data, err);
	return 0;
}
EXPORT_SYMBOL(hci_cmd_sync_queue);

struct sk_buff *__hci_cmd_sync_ev(struct hci_dev *hdev, u16 opcode, u32 plen,
				  const void *param, u8 event, u32 timeout)
{
	struct sk_buff *skb, *rsp;
	long left;
	int err;

	skb = hci_build_cmd(opcode, plen, param);
	if (!skb)
		return ERR_PTR(-ENOMEM);
	mutex_lock(&hdev->req_lock);
	hdev->sent_opcode = opcode;
	hdev->req_event = event;
	hdev->req_status = 0;
	hdev->req_skb = NULL;
	hdev->req_pending = true;
	err = hci_send_skb(hdev, skb);
	if (err < 0) {
		hdev->req_pending = false;
		mutex_unlock(&hdev->req_lock);
		return ERR_PTR(err);
	}
	left = wait_event_timeout(hdev->req_wait_q, hdev->req_status != 0, timeout ? timeout : HZ * 2);
	hdev->req_pending = false;
	rsp = hdev->req_skb;
	hdev->req_skb = NULL;
	err = left == 0 ? -ETIMEDOUT : (hdev->req_status < 0 ? hdev->req_status : 0);
	mutex_unlock(&hdev->req_lock);
	if (err) {
		kfree_skb(rsp);
		return ERR_PTR(err);
	}
	if (!rsp)
		return ERR_PTR(-ENODATA);
	return rsp;
}
EXPORT_SYMBOL(__hci_cmd_sync_ev);

struct sk_buff *hci_cmd_sync_ev(struct hci_dev *hdev, u16 opcode, u32 plen, const void *param,
				u8 event, u32 timeout)
{
	return __hci_cmd_sync_ev(hdev, opcode, plen, param, event, timeout);
}
EXPORT_SYMBOL(hci_cmd_sync_ev);

struct sk_buff *__hci_cmd_sync(struct hci_dev *hdev, u16 opcode, u32 plen, const void *param, u32 timeout)
{
	return __hci_cmd_sync_ev(hdev, opcode, plen, param, 0, timeout);
}
EXPORT_SYMBOL(__hci_cmd_sync);

struct sk_buff *hci_cmd_sync(struct hci_dev *hdev, u16 opcode, u32 plen, const void *param, u32 timeout)
{
	return __hci_cmd_sync_ev(hdev, opcode, plen, param, 0, timeout);
}
EXPORT_SYMBOL(hci_cmd_sync);

int __hci_cmd_sync_status(struct hci_dev *hdev, u16 opcode, u32 plen, const void *param, u32 timeout)
{
	struct sk_buff *skb = __hci_cmd_sync_ev(hdev, opcode, plen, param, 0, timeout);

	if (IS_ERR(skb))
		return PTR_ERR(skb);
	kfree_skb(skb);
	return 0;
}
EXPORT_SYMBOL(__hci_cmd_sync_status);

int hci_cmd_sync_status(struct hci_dev *hdev, u16 opcode, u32 plen, const void *param, u32 timeout)
{
	return __hci_cmd_sync_status(hdev, opcode, plen, param, timeout);
}
EXPORT_SYMBOL(hci_cmd_sync_status);

void hci_cmd_sync_cancel(struct hci_dev *hdev, int err)
{
	if (hdev->req_pending && !hdev->req_status) {
		hdev->req_status = err ? -abs(err) : -ECANCELED;
		wake_up_interruptible(&hdev->req_wait_q);
	}
}
EXPORT_SYMBOL(hci_cmd_sync_cancel);

/* ------------------------------------------------------- /dev/hciN */

static ssize_t raw_read(struct file *f, char __user *to, size_t count, loff_t *ppos)
{
	struct hci_raw *r = container_of((struct miscdevice *)f->private_data, struct hci_raw, misc);
	struct hci_dev *hdev = r->hdev;
	struct sk_buff *skb;
	size_t n;
	int err;

	while (!(skb = skb_dequeue(&hdev->raw_q))) {
		if (f->f_flags & O_NONBLOCK)
			return -EAGAIN;
		err = wait_event_interruptible(hdev->raw_wait, !skb_queue_empty(&hdev->raw_q) || !hdev->registered);
		if (err)
			return err;
		if (!hdev->registered && skb_queue_empty(&hdev->raw_q))
			return 0;
	}
	/* H4: tipo + trama; un read = una trama */
	n = skb->len + 1;
	if (n > count) {
		kfree_skb(skb);
		return -EMSGSIZE;
	}
	if (put_user(hci_skb_pkt_type(skb), to) || copy_to_user(to + 1, skb->data, skb->len)) {
		kfree_skb(skb);
		return -EFAULT;
	}
	kfree_skb(skb);
	return n;
}

static ssize_t raw_write(struct file *f, const char __user *from, size_t count, loff_t *ppos)
{
	struct hci_raw *r = container_of((struct miscdevice *)f->private_data, struct hci_raw, misc);
	struct hci_dev *hdev = r->hdev;
	struct sk_buff *skb;
	u8 type;
	int err;

	if (count < 2 || count > 1 + 4 + HCI_MAX_FRAME_SIZE)
		return -EINVAL;
	if (get_user(type, from))
		return -EFAULT;
	if (type != HCI_COMMAND_PKT && type != HCI_ACLDATA_PKT && type != HCI_SCODATA_PKT &&
	    type != HCI_ISODATA_PKT)
		return -EINVAL;
	skb = bt_skb_alloc(count - 1, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;
	if (copy_from_user(skb_put(skb, count - 1), from + 1, count - 1)) {
		kfree_skb(skb);
		return -EFAULT;
	}
	hci_skb_pkt_type(skb) = type;
	err = hci_send_skb(hdev, skb);
	return err < 0 ? err : (ssize_t)count;
}

static __poll_t raw_poll(struct file *f, poll_table *wait)
{
	struct hci_raw *r = container_of((struct miscdevice *)f->private_data, struct hci_raw, misc);
	struct hci_dev *hdev = r->hdev;

	poll_wait(f, &hdev->raw_wait, wait);
	return EPOLLOUT | EPOLLWRNORM | (skb_queue_empty(&hdev->raw_q) ? 0 : EPOLLIN | EPOLLRDNORM);
}

static int raw_open(struct inode *i, struct file *f)
{
	struct hci_raw *r = container_of((struct miscdevice *)f->private_data, struct hci_raw, misc);

	if (r->hdev->raw_open)
		return -EBUSY;
	skb_queue_purge(&r->hdev->raw_q);
	r->hdev->raw_open = true;
	return 0;
}

static int raw_release(struct inode *i, struct file *f)
{
	struct hci_raw *r = container_of((struct miscdevice *)f->private_data, struct hci_raw, misc);

	r->hdev->raw_open = false;
	skb_queue_purge(&r->hdev->raw_q);
	return 0;
}

static const struct file_operations raw_fops = {
	.owner = THIS_MODULE,
	.open = raw_open,
	.release = raw_release,
	.read = raw_read,
	.write = raw_write,
	.poll = raw_poll,
	.llseek = noop_llseek,
};

/* --------------------------------------------- registro del controlador */

static void hci_power_on(struct work_struct *w)
{
	struct hci_dev *hdev = container_of(w, struct hci_dev, power_on);
	struct hci_raw *r;
	int err;

	set_bit(HCI_SETUP, hdev->dev_flags);
	if (hdev->open) {
		err = hdev->open(hdev);
		if (err) {
			bt_dev_err(hdev, "open falla (%d)", err);
			goto out;
		}
	}
	if (hdev->setup) {
		err = hdev->setup(hdev);
		if (err) {
			bt_dev_err(hdev, "setup falla (%d)", err);
			if (hdev->close)
				hdev->close(hdev);
			goto out;
		}
	}
	set_bit(HCI_UP, &hdev->flags);
	if (hdev->post_init)
		hdev->post_init(hdev);
	r = kzalloc(sizeof(*r), GFP_KERNEL);
	if (r) {
		r->hdev = hdev;
		snprintf(r->name, sizeof(r->name), "%s", hdev->name);
		r->misc.minor = MISC_DYNAMIC_MINOR;
		r->misc.name = r->name;
		r->misc.fops = &raw_fops;
		if (misc_register(&r->misc)) {
			kfree(r);
		} else {
			hdev->raw_misc = r;
			bt_dev_info(hdev, "listo: /dev/%s (tramas H4)", r->name);
		}
	}
	hdev->registered = true;
out:
	clear_bit(HCI_SETUP, hdev->dev_flags);
}

int hci_register_dev(struct hci_dev *hdev)
{
	hdev->id = atomic_inc_return(&hci_next_id) - 1;
	snprintf(hdev->name, sizeof(hdev->name), "hci%d", hdev->id);
	mutex_lock(&hci_devs_lock);
	list_add_tail(&hdev->list, &hci_devs);
	mutex_unlock(&hci_devs_lock);
	INIT_WORK(&hdev->power_on, hci_power_on);
	schedule_work(&hdev->power_on);
	return hdev->id;
}
EXPORT_SYMBOL(hci_register_dev);

void hci_unregister_dev(struct hci_dev *hdev)
{
	struct hci_raw *r = hdev->raw_misc;

	cancel_work_sync(&hdev->power_on);
	hdev->registered = false;
	hci_cmd_sync_cancel(hdev, ENODEV);
	wake_up_interruptible(&hdev->raw_wait);
	if (r) {
		misc_deregister(&r->misc);
		kfree(r);
		hdev->raw_misc = NULL;
	}
	if (test_and_clear_bit(HCI_UP, &hdev->flags)) {
		if (hdev->shutdown)
			hdev->shutdown(hdev);
		if (hdev->flush)
			hdev->flush(hdev);
		if (hdev->close)
			hdev->close(hdev);
	}
	skb_queue_purge(&hdev->raw_q);
	mutex_lock(&hci_devs_lock);
	list_del(&hdev->list);
	mutex_unlock(&hci_devs_lock);
}
EXPORT_SYMBOL(hci_unregister_dev);

int hci_reset_dev(struct hci_dev *hdev)
{
	if (hdev->reset)
		hdev->reset(hdev);
	return 0;
}
EXPORT_SYMBOL(hci_reset_dev);
int hci_suspend_dev(struct hci_dev *hdev) { return 0; }
EXPORT_SYMBOL(hci_suspend_dev);
int hci_resume_dev(struct hci_dev *hdev) { return 0; }
EXPORT_SYMBOL(hci_resume_dev);

/* canal de gestion de driver (hci_drv.c de Linux): sin canal HCI_CHANNEL_USER, sin efecto */
int hci_drv_cmd_status(struct hci_dev *hdev, u16 cmd, u8 status) { return 0; }
EXPORT_SYMBOL(hci_drv_cmd_status);
int hci_drv_cmd_complete(struct hci_dev *hdev, u16 cmd, u8 status, void *rp, size_t rp_len) { return 0; }
EXPORT_SYMBOL(hci_drv_cmd_complete);
int hci_drv_process_cmd(struct hci_dev *hdev, struct sk_buff *cmd_skb) { kfree_skb(cmd_skb); return -EOPNOTSUPP; }
EXPORT_SYMBOL(hci_drv_process_cmd);

/* Codigos de estado HCI -> errno (tabla de net/bluetooth/lib.c, resumida). */
int bt_to_errno(u16 code)
{
	switch (code) {
	case 0x00: return 0;
	case 0x01: return EBADRQC;
	case 0x02: return ENOTCONN;
	case 0x03: return EIO;
	case 0x04: case 0x3c: return EHOSTDOWN;
	case 0x05: case 0x06: case 0x0e: case 0x0f: return EACCES;
	case 0x07: case 0x0d: case 0x14: return ENOMEM;
	case 0x08: case 0x10: case 0x22: return ETIMEDOUT;
	case 0x09: return EMLINK;
	case 0x0b: return EALREADY;
	case 0x0c: case 0x0a: return EBUSY;
	case 0x11: case 0x1a: return EOPNOTSUPP;
	case 0x12: return EINVAL;
	case 0x13: case 0x15: case 0x16: return ECONNRESET;
	case 0x18: return EALREADY;
	case 0x1f: return EPROTO;
	default: return ENOSYS;
	}
}
EXPORT_SYMBOL(bt_to_errno);
