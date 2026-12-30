/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Enumera los amplificadores que declara ACPI y crea sus dispositivos I2C o SPI, con los nombres que
 * espera el codec Realtek (hda_component.c). En Linux lo reparten serial-multi-instantiate, i2c-acpi,
 * intel-lpss y acpi-apd. Solo se despierta el controlador del que cuelga un amplificador.
 */
#include <linux/acpi.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include "i2c-designware-core.h"
#include "amps.h"

int amps_lpss_info(struct pci_dev *pdev, unsigned long *clk, u32 *ssp_type);
void amps_lpss_i2c_timings(struct pci_dev *pdev, u32 *sda_hold, u32 *sda_fall, u32 *scl_fall);
struct i2c_adapter *amps_fake_i2c(const char *hid);	/* amps_fake.c */

/* Un solo dispositivo ACPI con varios amplificadores: uno por direccion ("multi") o todos a la vez. */
static const struct amp {
	const char *hid, *type;
	bool multi;
} amps[] = {
	{ "CSC3551", "cs35l41-hda", true },
	{ "CLSA0100", "cs35l41-hda", true },
	{ "CLSA0101", "cs35l41-hda", true },
	{ "CSC3554", "cs35l54-hda", true },
	{ "CSC3556", "cs35l56-hda", true },
	{ "CSC3557", "cs35l57-hda", true },
	{ "TXNW2781", "tas2781-hda", true },
	{ "TIAS2781", "tas2781-hda", false },
	{ "INT8866", "tas2781-hda", false },
	{ "TXNW2770", "tas2781-hda", false },
	{ "TXNW5825", "tas2781-hda", false },
};
#define MAX_PER_DEV	4	/* una quinta direccion es un alias comun, no otro chip */
#define MAX_RES		24

static struct {
	struct i2c_client *i2c;
	struct spi_device *spi;
} made[8];
static int nmade;

/* ---- controladores I2C ---- */
struct bus {
	struct bus *next;
	char path[96];
	struct i2c_adapter *adap;
	struct dw_i2c_dev *dw;
};
static struct bus *buses;

struct dw_bus {
	struct dw_i2c_dev d;
	unsigned long clk;	/* Hz */
};

static u32 clk_khz(struct dw_i2c_dev *dev) { return container_of(dev, struct dw_bus, d)->clk / 1000; }

struct pci_dev *amps_pci_of(const char *path)
{
	u64 adr;

	if (acpi_dev_integer(path, "_ADR", (void *)&adr))
		return NULL;
	/* LPSS cuelga del bus 0 */
	return pci_get_domain_bus_and_slot(0, 0, PCI_DEVFN((adr >> 16) & 0x1f, adr & 7));
}

static struct i2c_adapter *dw_new(struct bus *b, const char *path, struct device *parent, void __iomem *base,
				  unsigned long clk, u32 speed, struct pci_dev *lpss)
{
	struct dw_bus *w = kzalloc(sizeof(*w), GFP_KERNEL);
	struct dw_i2c_dev *d = w ? &w->d : NULL;
	u32 hold = 0;
	int r;

	if (!d)
		return ERR_PTR(-ENOMEM);
	d->dev = parent;
	d->base = base;
	d->flags = ACCESS_POLLING;	/* sin IRQ: son pocas transferencias y muy espaciadas */
	w->clk = clk;
	d->get_clk_rate_khz = clk_khz;
	d->bus_capacitance_pF = 100;
	/* el DesignWare solo admite estas velocidades */
	d->timings.bus_freq_hz = speed >= I2C_MAX_FAST_MODE_PLUS_FREQ ? I2C_MAX_FAST_MODE_PLUS_FREQ :
				 speed >= I2C_MAX_FAST_MODE_FREQ ? I2C_MAX_FAST_MODE_FREQ : I2C_MAX_STANDARD_MODE_FREQ;
	if (lpss)
		amps_lpss_i2c_timings(lpss, &hold, &d->timings.sda_fall_ns, &d->timings.scl_fall_ns);
	/* los tiempos del firmware (SSCN, FMCN...) mandan sobre los de la tabla */
	ACPI_COMPANION_SET(parent, lkpi_acpi_dev_path(path));
	r = i2c_dw_fw_parse_and_configure(d);
	if (r) {
		kfree(w);
		return ERR_PTR(r);
	}
	if (hold && !d->sda_hold_time)
		d->sda_hold_time = DIV_ROUND_CLOSEST_ULL((u64)clk_khz(d) * hold, 1000000);
	i2c_dw_configure(d);
	d->adapter.owner = THIS_MODULE;
	d->adapter.nr = -1;
	r = i2c_dw_probe(d);
	if (r) {
		kfree(w);
		return ERR_PTR(r);
	}
	b->dw = d;
	return &d->adapter;
}

static struct i2c_adapter *i2c_bus_get(const char *path, u32 speed)
{
	static const struct { const char *hid; unsigned long clk; } apd[] = {	/* acpi_apd.c */
		{ "AMD0010", 133000000 }, { "AMDI0010", 150000000 }, { "HYGO0010", 125000000 },
	};
	struct i2c_adapter *a = ERR_PTR(-ENODEV);
	struct acpi_crs_item it[4];
	struct pci_dev *pdev;
	struct bus *b;
	char hid[16] = "";
	int i, j, n;

	for (b = buses; b; b = b->next)
		if (!strcmp(b->path, path))
			return b->adap;
	b = kzalloc(sizeof(*b), GFP_KERNEL);
	if (!b)
		return ERR_PTR(-ENOMEM);
	acpi_dev_string(path, "_HID", hid, sizeof(hid));
	acpi_dev_power(path, 1);
	pdev = amps_pci_of(path);
	if (pdev) {
		unsigned long clk;
		u32 ssp;

		if (!amps_lpss_info(pdev, &clk, &ssp) && !ssp && !pci_enable_device(pdev)) {
			void __iomem *base = pci_ioremap_bar(pdev, 0);

			if (base) {
				amps_lpss_init(base, false);
				a = dw_new(b, path, &pdev->dev, base, clk, speed, pdev);
			}
		}
	} else if ((a = amps_fake_i2c(hid)) == NULL) {
		struct acpi_device *ad = lkpi_acpi_dev_path(path);

		a = ERR_PTR(-ENODEV);
		n = acpi_dev_crs(path, it, ARRAY_SIZE(it));
		for (i = 0; ad && i < ARRAY_SIZE(apd); i++)
			for (j = 0; !strcmp(hid, apd[i].hid) && j < n && j < ARRAY_SIZE(it); j++)
				if (it[j].type == ACPI_CRS_MEM && it[j].len) {
					void __iomem *base = ioremap(it[j].addr, it[j].len);

					if (base)
						a = dw_new(b, path, &ad->dev, base, apd[i].clk, speed, NULL);
					break;
				}
	}
	if (IS_ERR(a)) {
		pr_warn("amplificadores: no se puede usar el bus I2C %s (%s): %ld\n", path, hid, PTR_ERR(a));
		kfree(b);
		return a;
	}
	strscpy(b->path, path, sizeof(b->path));
	b->adap = a;
	b->next = buses;
	buses = b;
	pr_info("amplificadores: I2C %s (%s) a %u kHz\n", path, hid, b->dw ? b->dw->timings.bus_freq_hz / 1000 : 0);
	return a;
}

/* ---- dispositivos ---- */
static int amp_add(const struct amp *am, struct acpi_device *ad)
{
	struct acpi_crs_item *it = kcalloc(MAX_RES, sizeof(*it), GFP_KERNEL);
	int i, n, k, want, got = 0;
	u32 speed = ~0u;
	char name[48];

	if (!it)
		return -ENOMEM;
	n = min_t(int, acpi_dev_crs(ad->path, it, MAX_RES), MAX_RES);
	/* Como SMI_AUTO_DETECT: I2C si lo hay; si no, SPI */
	want = lkpi_acpi_count_serial(ad, false) > 0 ? ACPI_CRS_I2C : ACPI_CRS_SPI;
	for (i = 0; i < n; i++)
		if (it[i].type == want && it[i].speed)
			speed = min(speed, it[i].speed);
	for (i = 0, k = 0; i < n && nmade < ARRAY_SIZE(made); i++) {
		long err = 0;

		if (it[i].type != want || k >= (am->multi ? MAX_PER_DEV : 1))
			continue;
		if (am->multi)
			snprintf(name, sizeof(name), "%s-%s.%d", acpi_dev_name(ad), am->type, k);
		else
			strscpy(name, acpi_dev_name(ad), sizeof(name));
		k++;
		if (want == ACPI_CRS_I2C) {
			struct i2c_board_info bi = { .addr = it[i].addr, .dev_name = name };
			struct i2c_adapter *a = i2c_bus_get(it[i].path, speed);
			struct i2c_client *c;

			strscpy(bi.type, am->type, sizeof(bi.type));
			c = IS_ERR(a) ? ERR_CAST(a) : i2c_new_client_device(a, &bi);
			if (!IS_ERR(c))
				made[nmade].i2c = c;
			err = PTR_ERR_OR_ZERO(c);
		} else {
			struct spi_controller *c = amps_spi_get(it[i].path);
			struct spi_device *s = IS_ERR(c) ? ERR_CAST(c) : amps_spi_new(c, am->type, name, &it[i], ad);

			if (!IS_ERR(s))
				made[nmade].spi = s;
			err = PTR_ERR_OR_ZERO(s);
		}
		pr_info("amplificadores: %s en %s %s 0x%llx: %ld\n", name, want == ACPI_CRS_I2C ? "I2C" : "SPI",
			it[i].path, (u64)it[i].addr, err);
		if (!err) {
			nmade++;
			got++;
		}
	}
	kfree(it);
	return got;
}

static int __init amps_bus_init(void)
{
	struct acpi_device *ad;
	int i, j, n = 0;

	for (i = 0; i < ARRAY_SIZE(amps); i++)
		for (j = 0; (ad = lkpi_acpi_dev_get(amps[i].hid, j)); j++) {
			acpi_dev_power(ad->path, 1);
			n += max(amp_add(&amps[i], ad), 0);
		}
	pr_info("amplificadores: %d\n", n);
	return n ? 0 : -ENODEV;
}

static void __exit amps_bus_exit(void)
{
	while (nmade--)
		if (made[nmade].i2c)
			i2c_unregister_device(made[nmade].i2c);
		else
			amps_spi_del(made[nmade].spi);
	while (buses) {
		struct bus *b = buses;

		buses = b->next;
		i2c_del_adapter(b->adap);
		if (b->dw) {
			i2c_dw_disable(b->dw);
			kfree(container_of(b->dw, struct dw_bus, d));
		}
		kfree(b);
	}
	amps_spi_exit();
}

module_init(amps_bus_init);
module_exit(amps_bus_exit);
MODULE_LICENSE("GPL");
