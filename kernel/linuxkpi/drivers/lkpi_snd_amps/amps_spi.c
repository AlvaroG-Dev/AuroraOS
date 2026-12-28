/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * SPI para los amplificadores: un nucleo de bus reducido (transferencias sincronas y en orden, sin
 * colas ni DMA) y dos controladores: el SSP de Intel LPSS por programa y el de los chipsets de AMD
 * (spi-amd.c de Linux, compilado aparte).
 */
#include <linux/acpi.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/pxa2xx_ssp.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/spi/spi-mem.h>
#include "amps.h"

/* --------------------------------------------------------------- bus */

const struct spi_device_id *spi_get_device_id(const struct spi_device *sdev)
{
	const struct spi_driver *drv = to_spi_driver(sdev->dev.driver);
	const struct spi_device_id *id;

	for (id = drv->id_table; id && id->name[0]; id++)
		if (!strcmp(sdev->modalias, id->name))
			return id;
	return NULL;
}

static int spi_match(struct device *dev, const struct device_driver *drv)
{
	const struct spi_driver *sdrv = to_spi_driver(drv);
	const struct spi_device_id *id;

	for (id = sdrv->id_table; id && id->name[0]; id++)
		if (!strcmp(to_spi_device(dev)->modalias, id->name))
			return 1;
	return 0;
}

static int spi_probe(struct device *dev)
{
	struct spi_driver *drv = to_spi_driver(dev->driver);

	return drv->probe ? drv->probe(to_spi_device(dev)) : -ENODEV;
}

static void spi_remove(struct device *dev)
{
	struct spi_driver *drv = dev->driver ? to_spi_driver(dev->driver) : NULL;

	if (drv && drv->remove)
		drv->remove(to_spi_device(dev));
}

const struct bus_type spi_bus_type = {
	.name = "spi",
	.match = spi_match,
	.probe = spi_probe,
	.remove = spi_remove,
};

static bool bus_ready;

int __spi_register_driver(struct module *owner, struct spi_driver *sdrv)
{
	if (!bus_ready) {
		int r = bus_register((struct bus_type *)&spi_bus_type);

		if (r)
			return r;
		bus_ready = true;
	}
	sdrv->driver.owner = owner;
	sdrv->driver.bus = &spi_bus_type;
	return driver_register(&sdrv->driver);
}

/* ------------------------------------------------- transferencias */

static void set_cs(struct spi_device *spi, bool active)
{
	bool level = (spi->mode & SPI_CS_HIGH) ? active : !active;

	if (spi_get_csgpiod(spi, 0))
		gpiod_set_value_cansleep(spi_get_csgpiod(spi, 0), level);
	else if (spi->controller->set_cs)
		spi->controller->set_cs(spi, level);
	if (active)
		udelay(1);
}

void spi_finalize_current_message(struct spi_controller *ctlr) { }

static int one_message(struct spi_device *spi, struct spi_message *msg)
{
	struct spi_controller *ctlr = spi->controller;
	struct spi_transfer *x;
	int r = 0;

	msg->spi = spi;
	msg->actual_length = 0;
	msg->status = 0;
	ctlr->cur_msg = msg;
	list_for_each_entry(x, &msg->transfers, transfer_list) {
		if (!x->bits_per_word)
			x->bits_per_word = spi->bits_per_word ? spi->bits_per_word : 8;
		if (!x->speed_hz)
			x->speed_hz = spi->max_speed_hz;
		if (ctlr->max_speed_hz && (!x->speed_hz || x->speed_hz > ctlr->max_speed_hz))
			x->speed_hz = ctlr->max_speed_hz;
	}
	if (ctlr->transfer_one_message) {
		if (spi_get_csgpiod(spi, 0))
			set_cs(spi, true);
		r = ctlr->transfer_one_message(ctlr, msg);
		if (spi_get_csgpiod(spi, 0))
			set_cs(spi, false);
	} else {
		set_cs(spi, true);
		list_for_each_entry(x, &msg->transfers, transfer_list) {
			if (x->len && (x->tx_buf || x->rx_buf))
				r = ctlr->transfer_one(ctlr, spi, x);
			if (r)
				break;
			msg->actual_length += x->len;
			spi_delay_exec(&x->delay, x);
			if (x->cs_change && !list_is_last(&x->transfer_list, &msg->transfers)) {
				set_cs(spi, false);
				udelay(10);
				set_cs(spi, true);
			}
		}
		set_cs(spi, false);
	}
	ctlr->cur_msg = NULL;
	msg->status = r;
	return r;
}

int spi_delay_exec(struct spi_delay *d, struct spi_transfer *x)
{
	unsigned int ns = d ? d->value : 0;

	if (!ns)
		return 0;
	if (d->unit == SPI_DELAY_UNIT_USECS)
		ns *= 1000;
	else if (d->unit == SPI_DELAY_UNIT_SCK)
		ns *= DIV_ROUND_UP(1000000000u, x && x->speed_hz ? x->speed_hz : 1000000);
	udelay(DIV_ROUND_UP(ns, 1000));
	return 0;
}

int spi_sync(struct spi_device *spi, struct spi_message *msg)
{
	int r;

	mutex_lock(&spi->controller->bus_lock_mutex);
	r = one_message(spi, msg);
	mutex_unlock(&spi->controller->bus_lock_mutex);
	return r;
}

int spi_sync_locked(struct spi_device *spi, struct spi_message *msg) { return one_message(spi, msg); }

int spi_bus_lock(struct spi_controller *ctlr)
{
	mutex_lock(&ctlr->bus_lock_mutex);
	return 0;
}

int spi_bus_unlock(struct spi_controller *ctlr)
{
	mutex_unlock(&ctlr->bus_lock_mutex);
	return 0;
}

/* Quien la pide puede dormir (regmap la usa solo en las escrituras asincronas del DSP). */
int spi_async(struct spi_device *spi, struct spi_message *msg)
{
	spi_sync(spi, msg);
	if (msg->complete)
		(msg->complete)(msg->context);
	return 0;
}

int spi_write_then_read(struct spi_device *spi, const void *txbuf, unsigned int n_tx, void *rxbuf, unsigned int n_rx)
{
	struct spi_transfer x[2] = {};
	struct spi_message m;
	u8 *b = kzalloc(n_tx + n_rx + 1, GFP_KERNEL);	/* fuera de la pila, como Linux */
	int r;

	if (!b)
		return -ENOMEM;
	memcpy(b, txbuf, n_tx);
	spi_message_init(&m);
	if (n_tx) {
		x[0].len = n_tx;
		x[0].tx_buf = b;
		spi_message_add_tail(&x[0], &m);
	}
	if (n_rx) {
		x[1].len = n_rx;
		x[1].rx_buf = b + n_tx;
		spi_message_add_tail(&x[1], &m);
	}
	r = spi_sync(spi, &m);
	if (!r)
		memcpy(rxbuf, b + n_tx, n_rx);
	kfree(b);
	return r;
}

int spi_setup(struct spi_device *spi)
{
	int r = 0;

	if (!spi->bits_per_word)
		spi->bits_per_word = 8;
	if (spi->controller->max_speed_hz &&
	    (!spi->max_speed_hz || spi->max_speed_hz > spi->controller->max_speed_hz))
		spi->max_speed_hz = spi->controller->max_speed_hz;
	mutex_lock(&spi->controller->bus_lock_mutex);
	if (spi->controller->setup)
		r = spi->controller->setup(spi);
	if (!r)
		set_cs(spi, false);
	mutex_unlock(&spi->controller->bus_lock_mutex);
	return r;
}

/* ---------------------------------------------- controladores */

static void ctlr_release(struct device *dev) { kfree(container_of(dev, struct spi_controller, dev)); }

static struct spi_controller *ctlr_alloc(struct device *parent, unsigned int priv)
{
	struct spi_controller *c = kzalloc(ALIGN(sizeof(*c), 64) + priv, GFP_KERNEL);

	if (!c)
		return NULL;
	device_initialize(&c->dev);
	c->dev.parent = parent;
	c->dev.release = ctlr_release;
	mutex_init(&c->bus_lock_mutex);
	spi_controller_set_devdata(c, (void *)c + ALIGN(sizeof(*c), 64));
	return c;
}

/* spi-amd.c los pide asi; aqui no se liberan hasta descargar el modulo */
struct spi_controller *__devm_spi_alloc_controller(struct device *dev, unsigned int size, bool target)
{
	return target ? NULL : ctlr_alloc(dev, size);
}
int devm_spi_register_controller(struct device *dev, struct spi_controller *ctlr) { return 0; }

/* ---- Intel LPSS (SSP de PXA2xx), por programa ---- */
#define LPSS_PRIV		0x200
#define LPSS_CS_CONTROL		0x24
#define LPSS_CS_SW_MODE		BIT(0)
#define LPSS_CS_HIGH		BIT(1)
#define LPSS_CS_SEL_SHIFT	8
#define LPSS_CS_SEL_MASK	(3 << 8)
#define LPSS_CLOCK_GATE		0x38
#define LPSS_CLOCK_GATE_MASK	0x3
#define LPSS_FIFO_BURST		16	/* la cola mas corta tiene 32 */

struct lpss_spi {
	void __iomem *base;
	bool has_cs_sel;	/* BXT, CNL y posteriores; SPT solo tiene un chip select */
};

static void lpss_set_cs(struct spi_device *spi, bool level)
{
	struct lpss_spi *l = spi_controller_get_devdata(spi->controller);
	void __iomem *p = l->base + LPSS_PRIV;
	u32 v = readl(p + LPSS_CS_CONTROL) | LPSS_CS_SW_MODE;

	if (l->has_cs_sel) {
		u32 sel = (spi_get_chipselect(spi, 0) << LPSS_CS_SEL_SHIFT) & LPSS_CS_SEL_MASK;

		if ((v & LPSS_CS_SEL_MASK) != sel) {
			v = (v & ~LPSS_CS_SEL_MASK) | sel;
			writel(v, p + LPSS_CS_CONTROL);
			udelay(1);
		}
	}
	v = level ? v | LPSS_CS_HIGH : v & ~LPSS_CS_HIGH;
	writel(v, p + LPSS_CS_CONTROL);
	if (l->has_cs_sel) {
		/* con el reloj parado el pin no se mueve: se fuerza un momento */
		u32 g = readl(p + LPSS_CLOCK_GATE) & ~LPSS_CLOCK_GATE_MASK;

		writel(g | LPSS_CLOCK_GATE_MASK, p + LPSS_CLOCK_GATE);
		writel(g, p + LPSS_CLOCK_GATE);
	}
}

static int lpss_transfer_one(struct spi_controller *ctlr, struct spi_device *spi, struct spi_transfer *x)
{
	struct lpss_spi *l = spi_controller_get_devdata(ctlr);
	unsigned int bits = x->bits_per_word, nb = bits <= 8 ? 1 : bits <= 16 ? 2 : 4;
	unsigned int n = x->len / nb, tx = 0, rx = 0;
	u32 div = (DIV_ROUND_UP(ctlr->max_speed_hz, x->speed_hz) - 1) & 0xfff;
	u32 cr0, cr1;
	unsigned long end = jiffies + msecs_to_jiffies(500);

	if (x->len % nb || bits < 4 || bits > 32)
		return -EINVAL;
	/* vaciar lo que quede y parar */
	while (readl(l->base + SSSR) & SSSR_RNE)
		readl(l->base + SSDR);
	writel(readl(l->base + SSCR0) & ~SSCR0_SSE, l->base + SSCR0);
	cr0 = div << 8 | SSCR0_Motorola | (bits > 16 ? SSCR0_EDSS : 0) | SSCR0_DataSize(bits > 16 ? bits - 16 : bits);
	cr1 = (spi->mode & SPI_CPHA ? SSCR1_SPH : 0) | (spi->mode & SPI_CPOL ? SSCR1_SPO : 0) |
	      (spi->mode & SPI_LOOP ? SSCR1_LBM : 0);
	writel(SSSR_ROR | SSSR_TINT, l->base + SSSR);
	writel(cr1, l->base + SSCR1);
	writel(cr0, l->base + SSCR0);
	writel(cr0 | SSCR0_SSE, l->base + SSCR0);
	while (rx < n) {
		u32 st = readl(l->base + SSSR);

		if (tx < n && tx - rx < LPSS_FIFO_BURST && (st & SSSR_TNF)) {
			u32 v = 0;

			if (x->tx_buf)
				memcpy(&v, x->tx_buf + tx * nb, nb);
			writel(v, l->base + SSDR);
			tx++;
			continue;
		}
		if (st & SSSR_RNE) {
			u32 v = readl(l->base + SSDR);

			if (x->rx_buf)
				memcpy(x->rx_buf + rx * nb, &v, nb);
			rx++;
			continue;
		}
		if (time_after(jiffies, end)) {
			dev_err(&spi->dev, "SPI sin respuesta (SSSR=%#x)\n", st);
			writel(cr0, l->base + SSCR0);
			return -ETIMEDOUT;
		}
		cpu_relax();
	}
	return 0;
}

/* intel-lpss-pci.c (tabla de identificadores): ver amps_lpss.c */
int amps_lpss_info(struct pci_dev *pdev, unsigned long *clk, u32 *ssp_type);

static struct spi_controller *lpss_spi_new(struct pci_dev *pdev)
{
	struct spi_controller *c;
	struct lpss_spi *l;
	unsigned long clk;
	u32 type = 0;
	int r;

	if (amps_lpss_info(pdev, &clk, &type) || !type)
		return ERR_PTR(-ENODEV);
	r = pci_enable_device(pdev);
	if (r)
		return ERR_PTR(r);
	c = ctlr_alloc(&pdev->dev, sizeof(*l));
	if (!c)
		return ERR_PTR(-ENOMEM);
	l = spi_controller_get_devdata(c);
	l->base = pci_ioremap_bar(pdev, 0);
	if (!l->base) {
		put_device(&c->dev);
		return ERR_PTR(-ENOMEM);
	}
	l->has_cs_sel = type != LPSS_SPT_SSP;
	amps_lpss_init(l->base, true);
	c->max_speed_hz = clk;
	c->num_chipselect = 4;
	c->set_cs = lpss_set_cs;
	c->transfer_one = lpss_transfer_one;
	return c;
}

/* ---- AMD ---- */
struct spi_controller *amps_amd_spi_new(void __iomem *base, int version, struct device *parent);	/* amps_spi_amd.c */

static struct spi_controller *amd_spi_new(const char *path, int version)
{
	struct acpi_crs_item it[4];
	int i, n = acpi_dev_crs(path, it, ARRAY_SIZE(it));

	for (i = 0; i < n && i < ARRAY_SIZE(it); i++)
		if (it[i].type == ACPI_CRS_MEM && it[i].len) {
			void __iomem *b = ioremap(it[i].addr, it[i].len);

			return b ? amps_amd_spi_new(b, version, NULL) : ERR_PTR(-ENOMEM);
		}
	return ERR_PTR(-ENODEV);
}

static struct known {
	struct known *next;
	struct spi_controller *c;
	char path[96];
} *known;
static int next_bus;

struct spi_controller *amps_spi_get(const char *path)
{
	static const struct { const char *hid; int version; } amd[] = { { "AMDI0061", 1 }, { "AMDI0062", 2 } };
	struct spi_controller *c = ERR_PTR(-ENODEV);
	struct pci_dev *pdev;
	struct known *k;
	char hid[16];
	int i;

	for (k = known; k; k = k->next)
		if (!strcmp(k->path, path))
			return k->c;
	pdev = amps_pci_of(path);
	if (pdev)
		c = lpss_spi_new(pdev);
	else if (!acpi_dev_string(path, "_HID", hid, sizeof(hid)))
		for (i = 0; i < ARRAY_SIZE(amd); i++)
			if (!strcmp(hid, amd[i].hid))
				c = amd_spi_new(path, amd[i].version);
	if (IS_ERR(c))
		return c;
	k = kzalloc(sizeof(*k), GFP_KERNEL);
	if (!k)
		return ERR_PTR(-ENOMEM);
	c->bus_num = next_bus++;
	dev_set_name(&c->dev, "spi%d", c->bus_num);
	strscpy(k->path, path, sizeof(k->path));
	k->c = c;
	k->next = known;
	known = k;
	return c;
}

/* ---------------------------------------------------- dispositivos */

static void spidev_release(struct device *dev)
{
	struct spi_device *spi = to_spi_device(dev);

	gpiod_put(spi_get_csgpiod(spi, 0));
	kfree(spi);
}

struct spi_device *amps_spi_new(struct spi_controller *ctlr, const char *modalias, const char *name,
				const struct acpi_crs_item *res, struct acpi_device *adev)
{
	struct spi_device *spi = kzalloc(sizeof(*spi), GFP_KERNEL);
	struct acpi_device *host = lkpi_acpi_dev_path(res->path);
	struct gpio_desc *cs;
	int r;

	if (!spi)
		return ERR_PTR(-ENOMEM);
	device_initialize(&spi->dev);
	spi->controller = ctlr;
	spi->dev.parent = &ctlr->dev;
	spi->dev.bus = &spi_bus_type;
	spi->dev.release = spidev_release;
	spi_set_chipselect(spi, 0, res->addr);
	spi->max_speed_hz = res->speed;
	spi->bits_per_word = res->bits ? res->bits : 8;
	spi->mode = res->spi_mode | (res->cs_high ? SPI_CS_HIGH : 0);
	strscpy(spi->modalias, modalias, sizeof(spi->modalias));
	dev_set_name(&spi->dev, "%s-%s", dev_name(&ctlr->dev), name);
	/* chip select por GPIO, si el controlador lo declara ("cs-gpios") */
	cs = host ? fwnode_gpiod_get_index(acpi_fwnode_handle(host), "cs", res->addr, GPIOD_ASIS, "cs") : NULL;
	if (!IS_ERR_OR_NULL(cs))
		spi_set_csgpiod(spi, 0, cs);
	r = spi_setup(spi);
	if (!r)
		r = device_add(&spi->dev);
	if (r) {
		put_device(&spi->dev);
		return ERR_PTR(r);
	}
	return spi;
}

void amps_spi_del(struct spi_device *spi) { device_unregister(&spi->dev); }

void amps_spi_exit(void)
{
	while (known) {
		struct known *k = known;

		known = k->next;
		put_device(&k->c->dev);
		kfree(k);
	}
	if (bus_ready)
		bus_unregister((struct bus_type *)&spi_bus_type);
	bus_ready = false;
}
