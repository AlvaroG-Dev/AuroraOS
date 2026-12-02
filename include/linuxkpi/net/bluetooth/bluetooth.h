/* SPDX-License-Identifier: GPL-2.0-only */
/* Bluetooth sin sockets (Plan_Bluetooth.md B1): lo que usan los controladores
 * (btusb, btintel...). La pila de sockets de Linux no existe aqui. */
#ifndef _LKPI_NET_BLUETOOTH_H
#define _LKPI_NET_BLUETOOTH_H

#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/skbuff.h>
#include <linux/string.h>
#include <linux/errno.h>

struct hci_dev;
struct sock;
#define BT_SUBSYS_VERSION	2
#define BT_SUBSYS_REVISION	22
#define BT_SKB_RESERVE		8

#define BLUETOOTH_VER_1_1	1
#define BLUETOOTH_VER_1_2	2
#define BLUETOOTH_VER_2_0	3
#define BLUETOOTH_VER_2_1	4
#define BLUETOOTH_VER_4_0	6
#define BT_VOICE_TRANSPARENT		0x0003
#define BT_VOICE_CVSD_16BIT		0x0060
#define BT_VOICE_TRANSPARENT_16BIT	0x0063

#define BT_INFO(fmt, ...)	pr_info("Bluetooth: " fmt "\n", ##__VA_ARGS__)
#define BT_WARN(fmt, ...)	pr_warn("Bluetooth: " fmt "\n", ##__VA_ARGS__)
#define BT_ERR(fmt, ...)	pr_err("Bluetooth: " fmt "\n", ##__VA_ARGS__)
#define BT_DBG(fmt, ...)	pr_debug("Bluetooth: " fmt "\n", ##__VA_ARGS__)
#define bt_info(fmt, ...)	pr_info("Bluetooth: " fmt, ##__VA_ARGS__)
#define bt_warn(fmt, ...)	pr_warn("Bluetooth: " fmt, ##__VA_ARGS__)
#define bt_err(fmt, ...)	pr_err("Bluetooth: " fmt, ##__VA_ARGS__)

#define bt_dev_name(hdev) ((hdev) ? (hdev)->name : "null")
#define bt_dev_info(hdev, fmt, ...)	BT_INFO("%s: " fmt, bt_dev_name(hdev), ##__VA_ARGS__)
#define bt_dev_warn(hdev, fmt, ...)	BT_WARN("%s: " fmt, bt_dev_name(hdev), ##__VA_ARGS__)
#define bt_dev_err(hdev, fmt, ...)	BT_ERR("%s: " fmt, bt_dev_name(hdev), ##__VA_ARGS__)
#define bt_dev_dbg(hdev, fmt, ...)	BT_DBG("%s: " fmt, bt_dev_name(hdev), ##__VA_ARGS__)
#define bt_dev_warn_ratelimited(hdev, fmt, ...)	bt_dev_warn(hdev, fmt, ##__VA_ARGS__)
#define bt_dev_err_ratelimited(hdev, fmt, ...)	bt_dev_err(hdev, fmt, ##__VA_ARGS__)

typedef struct { __u8 b[6]; } __packed bdaddr_t;
typedef struct { bdaddr_t bdaddr; __u8 bdaddr_type; } __packed bdaddr_and_type_t;

#define BDADDR_BREDR		0x00
#define BDADDR_LE_PUBLIC	0x01
#define BDADDR_LE_RANDOM	0x02

#define BDADDR_ANY   (&(bdaddr_t) {{0, 0, 0, 0, 0, 0}})
#define BDADDR_NONE  (&(bdaddr_t) {{0xff, 0xff, 0xff, 0xff, 0xff, 0xff}})

static inline int bacmp(const bdaddr_t *ba1, const bdaddr_t *ba2) { return memcmp(ba1, ba2, sizeof(bdaddr_t)); }
static inline void bacpy(bdaddr_t *dst, const bdaddr_t *src) { memcpy(dst, src, sizeof(bdaddr_t)); }
static inline void baswap(bdaddr_t *dst, const bdaddr_t *src)
{
	unsigned char *d = (unsigned char *)dst;
	const unsigned char *s = (const unsigned char *)src;
	int i;

	for (i = 0; i < 6; i++)
		d[i] = s[5 - i];
}

struct l2cap_ctrl { u8 dummy; };
struct hci_ctrl {
	struct sock *sk;
	u16 opcode;
	u8 req_flags;
	u8 req_event;
	u8 req_complete;
	void *req_complete_skb;
};
struct mgmt_ctrl { void *hdev; u16 opcode; };

struct bt_codec {
	__u8	id;
	__u16	cid;
	__u16	vid;
	__u8	data_path;
	__u8	num_caps;
} __packed;
int bt_to_errno(u16 code);

struct bt_skb_cb {
	u8 pkt_type;
	u8 force_active;
	u16 expect;
	u16 pkt_seqnum;
	u8 incoming:1;
	u8 pkt_status:2;
	union {
		struct l2cap_ctrl l2cap;
		struct hci_ctrl hci;
		struct mgmt_ctrl mgmt;
	};
};
#define bt_cb(skb) ((struct bt_skb_cb *)((skb)->cb))

#define hci_skb_pkt_type(skb) bt_cb((skb))->pkt_type
#define hci_skb_pkt_status(skb) bt_cb((skb))->pkt_status
#define hci_skb_pkt_seqnum(skb) bt_cb((skb))->pkt_seqnum
#define hci_skb_expect(skb) bt_cb((skb))->expect
#define hci_skb_opcode(skb) bt_cb((skb))->hci.opcode
#define hci_skb_event(skb) bt_cb((skb))->hci.req_event
#define hci_skb_sk(skb) bt_cb((skb))->hci.sk

static inline struct sk_buff *bt_skb_alloc(unsigned int len, gfp_t how)
{
	struct sk_buff *skb = alloc_skb(len + BT_SKB_RESERVE, how);

	if (skb)
		skb_reserve(skb, BT_SKB_RESERVE);
	return skb;
}

#endif
