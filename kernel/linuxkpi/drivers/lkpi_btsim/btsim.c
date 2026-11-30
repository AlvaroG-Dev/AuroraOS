// SPDX-License-Identifier: GPL-2.0
/*
 * btsim: controlador Bluetooth simulado. Contesta a los comandos HCI basicos y
 * "descubre" dos dispositivos BR/EDR y un anuncio LE, para probar lkpi_bt y
 * aurora-bt sin hardware. No va en el autoarranque.
 */
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/skbuff.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci.h>
#include <net/bluetooth/hci_core.h>

static struct hci_dev *g_hdev;
static const u8 sim_addr[6] = { 0x01, 0x00, 0x00, 0xac, 0xab, 0x02 };	/* orden HCI: LSB primero */

static void ev(struct hci_dev *hdev, u8 code, const void *p, u8 len)
{
	struct sk_buff *skb = bt_skb_alloc(HCI_EVENT_HDR_SIZE + len, GFP_ATOMIC);
	struct hci_event_hdr *h;

	if (!skb)
		return;
	h = skb_put(skb, HCI_EVENT_HDR_SIZE);
	h->evt = code;
	h->plen = len;
	if (len)
		skb_put_data(skb, p, len);
	hci_skb_pkt_type(skb) = HCI_EVENT_PKT;
	hci_recv_frame(hdev, skb);
}

static void cmd_complete(struct hci_dev *hdev, u16 op, const void *ret, u8 rlen)
{
	u8 b[3 + 64];

	b[0] = 1;
	b[1] = op & 0xff;
	b[2] = op >> 8;
	memcpy(b + 3, ret, rlen);
	ev(hdev, HCI_EV_CMD_COMPLETE, b, 3 + rlen);
}

static void cmd_status(struct hci_dev *hdev, u16 op, u8 status)
{
	u8 b[4] = { status, 1, op & 0xff, op >> 8 };

	ev(hdev, HCI_EV_CMD_STATUS, b, 4);
}

static void inquiry(struct hci_dev *hdev)
{
	static const struct { u8 addr[6]; u8 cls[3]; s8 rssi; } devs[] = {
		{ { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 }, { 0x40, 0x05, 0x00 }, -52 }, /* teclado */
		{ { 0x21, 0x22, 0x33, 0x44, 0x55, 0x66 }, { 0x14, 0x04, 0x24 }, -71 }, /* altavoz */
	};
	u8 b[1 + 2 * 14];
	int i;

	cmd_status(hdev, HCI_OP_INQUIRY, 0);
	b[0] = ARRAY_SIZE(devs);
	for (i = 0; i < ARRAY_SIZE(devs); i++) {
		u8 *e = b + 1 + i * 14;

		memcpy(e, devs[i].addr, 6);
		e[6] = 1;		/* pscan rep mode */
		e[7] = 0;		/* reservado */
		memcpy(e + 8, devs[i].cls, 3);
		e[11] = e[12] = 0;	/* clock offset */
		e[13] = devs[i].rssi;
	}
	ev(hdev, HCI_EV_INQUIRY_RESULT_WITH_RSSI, b, 1 + ARRAY_SIZE(devs) * 14);
	{
		u8 st = 0;

		ev(hdev, HCI_EV_INQUIRY_COMPLETE, &st, 1);
	}
}

static void le_adv(struct hci_dev *hdev)
{
	static const u8 name[] = { 10, 0x09, 'A', 'u', 'r', 'o', 'r', 'a', 'L', 'E', '1' };
	u8 b[1 + 1 + 1 + 1 + 6 + 1 + sizeof(name) + 1];
	u8 *p = b;

	*p++ = HCI_EV_LE_ADVERTISING_REPORT;
	*p++ = 1;		/* num reports */
	*p++ = 0;		/* ADV_IND */
	*p++ = 0;		/* public */
	memcpy(p, "\x31\x32\x33\x34\x35\x36", 6);
	p += 6;
	*p++ = sizeof(name);
	memcpy(p, name, sizeof(name));
	p += sizeof(name);
	*p++ = (u8)-60;
	ev(hdev, HCI_EV_LE_META, b, p - b);
}

static int sim_send(struct hci_dev *hdev, struct sk_buff *skb)
{
	struct hci_command_hdr *h;
	u16 op;
	u8 r[64] = { 0 };

	if (hci_skb_pkt_type(skb) != HCI_COMMAND_PKT || skb->len < HCI_COMMAND_HDR_SIZE) {
		kfree_skb(skb);
		return 0;
	}
	h = (void *)skb->data;
	op = le16_to_cpu(h->opcode);
	switch (op) {
	case HCI_OP_RESET:
	case HCI_OP_SET_EVENT_MASK:
	case HCI_OP_WRITE_SCAN_ENABLE:
	case HCI_OP_WRITE_INQUIRY_MODE:
	case HCI_OP_WRITE_LOCAL_NAME:
	case HCI_OP_LE_SET_SCAN_PARAM:
		cmd_complete(hdev, op, r, 1);
		break;
	case HCI_OP_READ_LOCAL_VERSION:
		/* status, hci_ver 5.2, hci_rev, lmp_ver, mfr(2), lmp_subver(2) */
		r[1] = 0x0b; r[2] = 0x34; r[3] = 0x12; r[4] = 0x0b; r[5] = 0xff; r[6] = 0xff;
		cmd_complete(hdev, op, r, 9);
		break;
	case HCI_OP_READ_BD_ADDR:
		memcpy(r + 1, sim_addr, 6);
		cmd_complete(hdev, op, r, 7);
		break;
	case HCI_OP_READ_LOCAL_NAME:
		strscpy((char *)r + 1, "AuroraOS", 248);
		cmd_complete(hdev, op, r, 249 > 60 ? 60 : 249);
		break;
	case HCI_OP_INQUIRY:
		inquiry(hdev);
		break;
	case HCI_OP_LE_SET_SCAN_ENABLE:
		cmd_complete(hdev, op, r, 1);
		if (skb->len >= HCI_COMMAND_HDR_SIZE + 1 && skb->data[HCI_COMMAND_HDR_SIZE])
			le_adv(hdev);
		break;
	default:
		r[0] = 0x01;	/* comando desconocido */
		cmd_complete(hdev, op, r, 1);
	}
	kfree_skb(skb);
	return 0;
}

static int sim_open(struct hci_dev *hdev) { return 0; }
static int sim_close(struct hci_dev *hdev) { return 0; }
static int sim_flush(struct hci_dev *hdev) { return 0; }

static int __init btsim_init(void)
{
	struct hci_dev *hdev = hci_alloc_dev();

	if (!hdev)
		return -ENOMEM;
	hdev->bus = HCI_VIRTUAL;
	hdev->open = sim_open;
	hdev->close = sim_close;
	hdev->flush = sim_flush;
	hdev->send = sim_send;
	if (hci_register_dev(hdev) < 0) {
		hci_free_dev(hdev);
		return -ENODEV;
	}
	g_hdev = hdev;
	pr_info("btsim: controlador simulado registrado\n");
	return 0;
}

static void __exit btsim_exit(void)
{
	if (g_hdev) {
		hci_unregister_dev(g_hdev);
		hci_free_dev(g_hdev);
	}
}

module_init(btsim_init);
module_exit(btsim_exit);
MODULE_LICENSE("GPL");
