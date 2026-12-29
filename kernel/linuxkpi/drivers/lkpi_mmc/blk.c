// SPDX-License-Identifier: GPL-2.0-only
/*
 * Sustituto de drivers/mmc/core/block.c: cada tarjeta MMC/SD/SDHC que el nucleo
 * MMC de Linux inicializa se registra como disco de Aurora (mmcblkN) a traves
 * del puente de bloques del kernel (kernel/blk_lkpi.c). Sin blk-mq: lectura y
 * escritura sincronas con mmc_wait_for_req, serializadas con el host.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/idr.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/scatterlist.h>
#include <linux/mmc/card.h>
#include <linux/mmc/host.h>
#include <linux/mmc/mmc.h>
#include <linux/mmc/sd.h>
#include "bus.h"
#include "core.h"
#include "card.h"
#include "mmc_ops.h"

/* kernel/blk_lkpi.c */
void *lkpi_blk_register(const char *name, u64 sectors, u32 sector_size, int read_only, int is_usb,
			int (*rw)(void *priv, int write, u64 lba, u32 count, void *buf), void *priv);
void lkpi_blk_unregister(void *h);

#define MMCBLK_CHUNK_SECTORS 128 /* 64 KiB por peticion */

struct lkpi_mmcblk {
	struct mmc_card *card;
	void *handle;
	struct mutex lock;
	char name[16];
	void *bounce;
};

static DEFINE_IDA(lkpi_mmcblk_ida);

static int mmcblk_wait_ready(struct mmc_card *card)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(3000);
	u32 status = 0;
	int err;

	do {
		err = mmc_send_status(card, &status);
		if (err)
			return err;
		if ((status & R1_READY_FOR_DATA) && R1_CURRENT_STATE(status) != R1_STATE_PRG)
			return 0;
		if (status & (R1_ERROR | R1_CC_ERROR | R1_CARD_ECC_FAILED))
			return -EIO;
		usleep_range(500, 1000);
	} while (time_before(jiffies, timeout));
	return -ETIMEDOUT;
}

static int mmcblk_xfer(struct mmc_card *card, int write, u64 lba, u32 count, void *buf)
{
	struct mmc_request mrq = {};
	struct mmc_command cmd = {}, stop = {};
	struct mmc_data data = {};
	struct scatterlist sg;
	int err;

	if (count > 1)
		cmd.opcode = write ? MMC_WRITE_MULTIPLE_BLOCK : MMC_READ_MULTIPLE_BLOCK;
	else
		cmd.opcode = write ? MMC_WRITE_BLOCK : MMC_READ_SINGLE_BLOCK;
	cmd.arg = mmc_card_blockaddr(card) ? (u32)lba : (u32)(lba << 9);
	cmd.flags = MMC_RSP_SPI_R1 | MMC_RSP_R1 | MMC_CMD_ADTC;
	data.blksz = 512;
	data.blocks = count;
	data.flags = write ? MMC_DATA_WRITE : MMC_DATA_READ;
	data.sg = &sg;
	data.sg_len = 1;
	sg_init_one(&sg, buf, count * 512);
	mrq.cmd = &cmd;
	mrq.data = &data;
	if (count > 1) {
		stop.opcode = MMC_STOP_TRANSMISSION;
		stop.flags = MMC_RSP_SPI_R1B | MMC_RSP_R1B | MMC_CMD_AC;
		mrq.stop = &stop;
	}
	mmc_set_data_timeout(&data, card);
	mmc_wait_for_req(card->host, &mrq);
	if (cmd.error)
		return cmd.error;
	if (data.error)
		return data.error;
	if (stop.error)
		return stop.error;
	if (write)
		err = mmcblk_wait_ready(card);
	else
		err = 0;
	return err;
}

static int lkpi_mmcblk_rw(void *priv, int write, u64 lba, u32 count, void *buf)
{
	struct lkpi_mmcblk *mb = priv;
	struct mmc_card *card = mb->card;
	int err = 0;

	mutex_lock(&mb->lock);
	mmc_claim_host(card->host);
	if (!mmc_card_present(card)) {
		err = -ENODEV;
		goto out;
	}
	while (count && !err) {
		u32 n = min_t(u32, count, MMCBLK_CHUNK_SECTORS);
		u32 total = n * 512;

		if (write)
			memcpy(mb->bounce, buf, total);
		err = mmcblk_xfer(card, write, lba, n, mb->bounce);
		if (err && !write)
			err = mmcblk_xfer(card, write, lba, n, mb->bounce); /* un reintento */
		if (!err && !write)
			memcpy(buf, mb->bounce, total);
		lba += n;
		count -= n;
		buf += total;
	}
out:
	mmc_release_host(card->host);
	mutex_unlock(&mb->lock);
	return err;
}

static int lkpi_mmcblk_probe(struct mmc_card *card)
{
	struct lkpi_mmcblk *mb;
	int id;

	if (card->type == MMC_TYPE_SDIO)
		return -ENODEV;
	mb = kzalloc(sizeof(*mb), GFP_KERNEL);
	if (!mb)
		return -ENOMEM;
	mb->bounce = kmalloc(MMCBLK_CHUNK_SECTORS * 512, GFP_KERNEL | GFP_DMA32);
	if (!mb->bounce) {
		kfree(mb);
		return -ENOMEM;
	}
	mutex_init(&mb->lock);
	mb->card = card;
	id = ida_alloc(&lkpi_mmcblk_ida, GFP_KERNEL);
	if (id < 0) {
		kfree(mb->bounce);
		kfree(mb);
		return id;
	}
	snprintf(mb->name, sizeof(mb->name), "mmcblk%d", id);
	if (!mmc_card_blockaddr(card)) {
		/* SD de capacidad estandar y MMC antiguas: direccion en bytes, bloque de 512 */
		mmc_claim_host(card->host);
		mmc_set_blocklen(card, 512);
		mmc_release_host(card->host);
	}
	pr_info("%s: %s %s %s %uMiB\n", mb->name, mmc_card_sd(card) ? "SD" : "MMC",
		mmc_card_id(card), card->cid.prod_name, (u32)(card->csd.capacity >> (20 - card->csd.read_blkbits)));
	mb->handle = lkpi_blk_register(mb->name, (u64)card->csd.capacity << (card->csd.read_blkbits - 9), 512,
				       mmc_card_readonly(card), 1, lkpi_mmcblk_rw, mb);
	if (!mb->handle) {
		ida_free(&lkpi_mmcblk_ida, id);
		kfree(mb->bounce);
		kfree(mb);
		return -ENODEV;
	}
	dev_set_drvdata(&card->dev, mb);
	return 0;
}

static void lkpi_mmcblk_remove(struct mmc_card *card)
{
	struct lkpi_mmcblk *mb = dev_get_drvdata(&card->dev);
	int id;

	if (!mb)
		return;
	lkpi_blk_unregister(mb->handle);
	if (sscanf(mb->name, "mmcblk%d", &id) == 1)
		ida_free(&lkpi_mmcblk_ida, id);
	dev_set_drvdata(&card->dev, NULL);
	kfree(mb->bounce);
	kfree(mb);
}

static struct mmc_driver lkpi_mmcblk_driver = {
	.drv = {
		.name = "mmcblk",
	},
	.probe = lkpi_mmcblk_probe,
	.remove = lkpi_mmcblk_remove,
};

static int __init lkpi_mmcblk_init(void)
{
	return mmc_register_driver(&lkpi_mmcblk_driver);
}

static void __exit lkpi_mmcblk_exit(void)
{
	mmc_unregister_driver(&lkpi_mmcblk_driver);
}

module_init(lkpi_mmcblk_init);
module_exit(lkpi_mmcblk_exit);
MODULE_LICENSE("GPL");
