/* SPDX-License-Identifier: GPL-2.0-only */
/* hci_core.h minimo (Plan_Bluetooth.md B1): el struct hci_dev y las funciones
 * que usan los controladores. La implementacion esta en lkpi_bt (hci.c): un
 * motor HCI sin pila de sockets que expone cada controlador como /dev/hciN
 * con tramas H4 crudas para un servicio en usuario. */
#ifndef _LKPI_NET_BLUETOOTH_HCI_CORE_H
#define _LKPI_NET_BLUETOOTH_HCI_CORE_H

#include <linux/types.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/wait.h>
#include <linux/device.h>
#include <linux/skbuff.h>
#include <linux/bitops.h>
#include <linux/idr.h>
#include <linux/leds.h>
#include <linux/rculist.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci.h>
#include <net/bluetooth/hci_drv.h>
#include <linux/wait_bit.h>
#include <net/bluetooth/coredump.h>

#define HCI_MAX_SHORT_NAME_LENGTH	10
#define HCI_MAX_ACL_SIZE	1024
#define HCI_MAX_SCO_SIZE	255
#define HCI_MAX_EIR_LENGTH	240

struct hci_drv;
struct dentry;
struct msft_data;
struct hci_dev;

struct hci_dev_stats {
	__u32 err_rx, err_tx;
	__u32 cmd_tx, evt_rx, acl_tx, acl_rx, sco_tx, sco_rx, byte_rx, byte_tx;
};

#define HCI_NUM_FLAG_BITS	(__HCI_NUM_FLAGS + 32)
#define HCI_MAX_QUIRK_BITS	128

struct hci_dev {
	struct list_head list;
	struct mutex	lock;

	struct ida	unset_handle_ida;

	const char	*name_ptr;
	unsigned long	flags;
	__u16		id;
	__u8		bus;
	bdaddr_t	bdaddr;
	bdaddr_t	public_addr;
	bdaddr_t	random_addr;
	bdaddr_t	static_addr;
	__u8		adv_addr_type;
	__u8		dev_name[HCI_MAX_NAME_LENGTH];
	__u8		short_name[HCI_MAX_SHORT_NAME_LENGTH];
	__u8		eir[HCI_MAX_EIR_LENGTH];
	__u16		appearance;
	__u8		dev_class[3];
	__u8		major_class;
	__u8		minor_class;
	__u8		dev_type;
	__u8		hci_ver;
	__u16		hci_rev;
	__u8		lmp_ver;
	__u16		manufacturer;
	__u16		lmp_subver;
	__u16		voice_setting;
	__u8		num_iac;
	__u16		stored_max_keys;
	__u16		stored_num_keys;
	__u8		io_capability;
	__u16		sco_mtu;
	__u16		acl_mtu;
	__u16		acl_pkts;
	__u16		sco_pkts;
	__u16		le_mtu;
	__u16		le_pkts;

	unsigned long	quirk_flags[BITS_TO_LONGS(HCI_MAX_QUIRK_BITS)];
	unsigned long	dev_flags[BITS_TO_LONGS(HCI_NUM_FLAG_BITS)];

	struct hci_dev_stats stat;

	atomic_t	cmd_cnt;
	unsigned int	acl_cnt, sco_cnt, le_cnt;

	struct sk_buff_head	rx_q;
	struct sk_buff_head	raw_q;		/* tramas hacia /dev/hciN */
	struct work_struct	rx_work;
	struct work_struct	power_on;
	wait_queue_head_t	raw_wait;
	struct mutex		req_lock;
	wait_queue_head_t	req_wait_q;
	u16			sent_opcode;
	int			req_status;
	struct sk_buff		*req_skb;
	u8			req_event;
	bool			req_pending;

	struct device	dev;
	char		name[8];
	struct dentry	*debugfs;

	void		*driver_data;
	void		*priv_area;
	struct hci_drv	*hci_drv;
	void		*raw_misc;		/* struct miscdevice * */
	bool		raw_open;
	bool		registered;

	int (*open)(struct hci_dev *hdev);
	int (*close)(struct hci_dev *hdev);
	int (*flush)(struct hci_dev *hdev);
	int (*setup)(struct hci_dev *hdev);
	int (*shutdown)(struct hci_dev *hdev);
	int (*send)(struct hci_dev *hdev, struct sk_buff *skb);
	void (*notify)(struct hci_dev *hdev, unsigned int evt);
	void (*hw_error)(struct hci_dev *hdev, u8 code);
	int (*post_init)(struct hci_dev *hdev);
	int (*set_diag)(struct hci_dev *hdev, bool enable);
	int (*set_bdaddr)(struct hci_dev *hdev, const bdaddr_t *bdaddr);
	void (*reset)(struct hci_dev *hdev);
	bool (*wakeup)(struct hci_dev *hdev);
	int (*get_data_path_id)(struct hci_dev *hdev, __u8 *data_path);
	int (*get_codec_config_data)(struct hci_dev *hdev, __u8 type, struct bt_codec *codec,
				     __u8 *vnd_len, __u8 **vnd_data);
	u8 (*classify_pkt_type)(struct hci_dev *hdev, struct sk_buff *skb);

	int (*set_quality_report)(struct hci_dev *hdev, bool enable);
	struct hci_devcoredump dump;
	bool suspended;
};

#define hci_set_quirk(hdev, nr) set_bit((nr), (hdev)->quirk_flags)
#define hci_clear_quirk(hdev, nr) clear_bit((nr), (hdev)->quirk_flags)
#define hci_test_quirk(hdev, nr) test_bit((nr), (hdev)->quirk_flags)

#define hci_dev_set_flag(hdev, nr)	set_bit((nr), (hdev)->dev_flags)
#define hci_dev_clear_flag(hdev, nr)	clear_bit((nr), (hdev)->dev_flags)
#define hci_dev_change_flag(hdev, nr)	change_bit((nr), (hdev)->dev_flags)
#define hci_dev_test_flag(hdev, nr)	test_bit((nr), (hdev)->dev_flags)
#define hci_dev_test_and_set_flag(hdev, nr)	test_and_set_bit((nr), (hdev)->dev_flags)
#define hci_dev_test_and_clear_flag(hdev, nr)	test_and_clear_bit((nr), (hdev)->dev_flags)

#define hci_dev_name(hdev) ((hdev)->name)

static inline void *hci_get_drvdata(struct hci_dev *hdev) { return hdev->driver_data; }
static inline void hci_set_drvdata(struct hci_dev *hdev, void *data) { hdev->driver_data = data; }
static inline void *hci_get_priv(struct hci_dev *hdev) { return hdev->priv_area; }
#define SET_HCIDEV_DEV(hdev, pdev) ((hdev)->dev.parent = (pdev))

struct hci_dev *hci_alloc_dev_priv(int sizeof_priv);
static inline struct hci_dev *hci_alloc_dev(void) { return hci_alloc_dev_priv(0); }
void hci_free_dev(struct hci_dev *hdev);
int hci_register_dev(struct hci_dev *hdev);
void hci_unregister_dev(struct hci_dev *hdev);
void hci_release_dev(struct hci_dev *hdev);
int hci_recv_frame(struct hci_dev *hdev, struct sk_buff *skb);
int hci_recv_diag(struct hci_dev *hdev, struct sk_buff *skb);
int hci_reset_dev(struct hci_dev *hdev);
int hci_suspend_dev(struct hci_dev *hdev);
int hci_resume_dev(struct hci_dev *hdev);
int hci_cmd_send(struct hci_dev *hdev, u16 opcode, u32 plen, const void *param);
struct sk_buff *hci_cmd_sync(struct hci_dev *hdev, u16 opcode, u32 plen, const void *param, u32 timeout);
struct sk_buff *__hci_cmd_sync(struct hci_dev *hdev, u16 opcode, u32 plen, const void *param, u32 timeout);
struct sk_buff *hci_cmd_sync_ev(struct hci_dev *hdev, u16 opcode, u32 plen, const void *param, u8 event, u32 timeout);
struct sk_buff *__hci_cmd_sync_ev(struct hci_dev *hdev, u16 opcode, u32 plen, const void *param, u8 event, u32 timeout);
int __hci_cmd_sync_status(struct hci_dev *hdev, u16 opcode, u32 plen, const void *param, u32 timeout);
int hci_cmd_sync_status(struct hci_dev *hdev, u16 opcode, u32 plen, const void *param, u32 timeout);
void hci_cmd_sync_cancel(struct hci_dev *hdev, int err);
int hci_recv_raw_event(struct hci_dev *hdev, struct sk_buff *skb);

static inline int hci_conn_num(struct hci_dev *hdev, __u8 type) { return 0; }
static inline int hci_conn_count(struct hci_dev *hdev) { return 0; }
static inline __u8 hci_conn_lookup_type(struct hci_dev *hdev, __u16 handle) { return 0; }
static inline void hci_set_msft_opcode(struct hci_dev *hdev, __u16 opcode) { }
#define hci_dev_lock(d)		mutex_lock(&(d)->lock)
#define hci_dev_unlock(d)	mutex_unlock(&(d)->lock)
int __hci_cmd_send(struct hci_dev *hdev, u16 opcode, u32 plen, const void *param);
#define hci_req_sync_lock(hdev)   mutex_lock(&(hdev)->req_lock)
#define hci_req_sync_unlock(hdev) mutex_unlock(&(hdev)->req_lock)
#define iso_capable(dev) 0
typedef int (*hci_cmd_sync_work_func_t)(struct hci_dev *hdev, void *data);
typedef void (*hci_cmd_sync_work_destroy_t)(struct hci_dev *hdev, void *data, int err);
int hci_cmd_sync_queue(struct hci_dev *hdev, hci_cmd_sync_work_func_t func, void *data,
		       hci_cmd_sync_work_destroy_t destroy);
static inline void hci_set_hw_info(struct hci_dev *hdev, const char *fmt, ...) { }
static inline void hci_set_fw_info(struct hci_dev *hdev, const char *fmt, ...) { }
static inline void hci_set_aosp_capable(struct hci_dev *hdev) { }

#define HCI_DEV_REG_DONE 0
#endif
