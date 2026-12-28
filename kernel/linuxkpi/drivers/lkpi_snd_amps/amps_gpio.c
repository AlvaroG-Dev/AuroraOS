/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * GPIO de los amplificadores (reset, identificacion del altavoz, chip select): los nombra ACPI y se
 * tocan directamente en los registros del chipset, Intel (tablas de amps_pins_intel.c) o AMD. Solo
 * se escribe en pines que el _CRS del propio amplificador declara y que el firmware deja al sistema.
 */
#include <linux/acpi.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include "pinctrl-intel.h"
#include "amps.h"

/* Intel: los mismos registros que pinctrl-intel.c */
#define REVID			0x000
#define PADBAR			0x00c
#define PADCFG0_PMODE_MASK	GENMASK(13, 10)
#define PADCFG0_GPIORXDIS	BIT(9)
#define PADCFG0_GPIOTXDIS	BIT(8)
#define PADCFG0_GPIORXSTATE	BIT(1)
#define PADCFG0_GPIOTXSTATE	BIT(0)
/* AMD: los de pinctrl-amd.h */
#define AMD_PIN_STS		BIT(16)
#define AMD_OUTPUT_VALUE	BIT(22)
#define AMD_OUTPUT_ENABLE	BIT(23)

#define MAX_COMM 8

struct chip {
	struct chip *next;
	char path[96];
	const struct intel_pinctrl_soc_data *soc;	/* NULL: AMD */
	int nmem;
	void __iomem *mem[MAX_COMM];
	u64 len[MAX_COMM];
};

struct gpio_desc {
	void __iomem *reg;
	bool amd, active_low;
	unsigned int pin;
};

static DEFINE_MUTEX(chips_lock);
static struct chip *chips;
static DEFINE_SPINLOCK(pad_lock);

static struct chip *chip_get(const char *path)
{
	static const char *const amd[] = { "AMDI0030", "AMD0030", "AMDI0031" };
	struct acpi_crs_item *it;
	char hid[16] = "", uid[16] = "";
	struct chip *c;
	bool is_amd = false;
	u64 v;
	int i, n;

	mutex_lock(&chips_lock);
	for (c = chips; c; c = c->next)
		if (!strcmp(c->path, path))
			goto out;
	acpi_dev_string(path, "_HID", hid, sizeof(hid));
	if (acpi_dev_string(path, "_UID", uid, sizeof(uid)) && !acpi_dev_integer(path, "_UID", (void *)&v))
		snprintf(uid, sizeof(uid), "%llu", v);
	for (i = 0; i < ARRAY_SIZE(amd); i++)
		is_amd |= !strcmp(hid, amd[i]);
	it = kcalloc(24, sizeof(*it), GFP_KERNEL);
	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!it || !c)
		goto fail;
	strscpy(c->path, path, sizeof(c->path));
	if (!is_amd) {
		c->soc = amps_intel_soc(hid, uid);
		if (!c->soc) {
			pr_warn("amplificadores: controlador GPIO %s (%s) sin tabla de pines\n", path, hid);
			goto fail;
		}
	}
	n = acpi_dev_crs(path, it, 24);
	for (i = 0; i < n && i < 24 && c->nmem < MAX_COMM; i++) {
		if (it[i].type != ACPI_CRS_MEM || !it[i].len)
			continue;
		c->mem[c->nmem] = ioremap(it[i].addr, it[i].len);
		c->len[c->nmem] = it[i].len;
		if (!c->mem[c->nmem])
			break;
		c->nmem++;
	}
	if (!c->nmem)
		goto fail;
	pr_info("amplificadores: GPIO %s (%s), %d zona(s)\n", path, hid, c->nmem);
	c->next = chips;
	chips = c;
	kfree(it);
out:
	mutex_unlock(&chips_lock);
	return c;
fail:
	kfree(it);
	kfree(c);
	mutex_unlock(&chips_lock);
	return NULL;
}

/* Registro PADCFG0 del GPIO `gpio` (numeracion de ACPI), o NULL si no es del sistema operativo. */
static void __iomem *intel_pad(struct chip *c, unsigned int gpio)
{
	const struct intel_pinctrl_soc_data *soc = c->soc;
	int i, j;

	for (i = 0; i < soc->ncommunities; i++) {
		const struct intel_community *cm = &soc->communities[i];
		int ngpps = cm->gpps ? cm->ngpps : DIV_ROUND_UP(cm->npins, cm->gpp_size);
		unsigned int padown_num = 0;

		for (j = 0; j < ngpps; j++) {
			unsigned int base, size, gbase, pin, padno, nregs, pown;
			void __iomem *regs;
			u32 v, padbar;

			if (cm->gpps) {
				base = cm->gpps[j].base;
				size = cm->gpps[j].size;
				gbase = cm->gpps[j].gpio_base == INTEL_GPIO_BASE_MATCH ? base :
					cm->gpps[j].gpio_base == INTEL_GPIO_BASE_ZERO ? 0 : cm->gpps[j].gpio_base;
			} else {
				base = cm->pin_base + j * cm->gpp_size;
				size = min_t(unsigned int, cm->gpp_size, cm->npins - j * cm->gpp_size);
				gbase = base;
			}
			pown = padown_num;
			padown_num += cm->gpps ? DIV_ROUND_UP(size * 4, 32) : cm->gpp_num_padown_regs;
			if (cm->gpps && cm->gpps[j].gpio_base == INTEL_GPIO_BASE_NOMAP)
				continue;
			if (gpio < gbase || gpio >= gbase + size)
				continue;
			if (cm->barno >= c->nmem)
				return NULL;
			regs = c->mem[cm->barno];
			v = readl(regs + REVID);
			if (v == ~0u)
				return NULL;
			pin = base + gpio - gbase;
			padno = pin - cm->pin_base;
			nregs = (v >> 16) >= 0x92 || (cm->features & PINCTRL_FEATURE_DEBOUNCE) ? 4 : 2;
			padbar = readl(regs + PADBAR);
			if (padbar + (padno + 1) * nregs * 4 > c->len[cm->barno])
				return NULL;
			if (cm->padown_offset) {
				unsigned int k = pin - base;

				v = readl(regs + cm->padown_offset + (pown + k / 8) * 4);
				if (v & (0xf << (k % 8 * 4))) {
					pr_warn("amplificadores: el GPIO %u no es del sistema operativo\n", gpio);
					return NULL;
				}
			}
			return regs + padbar + padno * nregs * 4;
		}
	}
	return NULL;
}

static void desc_dir(struct gpio_desc *d, bool out, int phys)
{
	unsigned long fl;
	u32 v;

	spin_lock_irqsave(&pad_lock, fl);
	v = readl(d->reg);
	if (d->amd) {
		v &= ~(AMD_OUTPUT_ENABLE | (out ? AMD_OUTPUT_VALUE : 0));
		if (out)
			v |= AMD_OUTPUT_ENABLE | (phys ? AMD_OUTPUT_VALUE : 0);
	} else {
		v &= ~(PADCFG0_PMODE_MASK | PADCFG0_GPIORXDIS | PADCFG0_GPIOTXDIS);
		if (out) {
			v &= ~PADCFG0_GPIOTXSTATE;
			v |= PADCFG0_GPIORXDIS | (phys ? PADCFG0_GPIOTXSTATE : 0);
		} else {
			v |= PADCFG0_GPIOTXDIS;
		}
	}
	writel(v, d->reg);
	readl(d->reg);
	spin_unlock_irqrestore(&pad_lock, fl);
}

void gpiod_set_value_cansleep(struct gpio_desc *d, int value)
{
	if (!IS_ERR_OR_NULL(d))
		desc_dir(d, true, !!value ^ d->active_low);
}

int gpiod_get_value_cansleep(const struct gpio_desc *d)
{
	u32 v;

	if (IS_ERR_OR_NULL(d))
		return 0;
	v = readl(d->reg);
	if (d->amd)
		v = !!(v & AMD_PIN_STS);
	else
		v = !!(v & (v & PADCFG0_GPIOTXDIS ? PADCFG0_GPIORXSTATE : PADCFG0_GPIOTXSTATE));
	return v ^ d->active_low;
}

/* Conexion GPIO numero `crs`, linea `line` del _CRS de `a` */
static struct gpio_desc *from_crs(struct acpi_device *a, unsigned int crs, unsigned int line, int active_low,
				  enum gpiod_flags flags)
{
	struct acpi_crs_item *it = kcalloc(24, sizeof(*it), GFP_KERNEL);
	struct gpio_desc *d = ERR_PTR(-ENOENT);
	struct chip *c;
	int i, n;

	if (!it)
		return ERR_PTR(-ENOMEM);
	n = acpi_dev_crs(a->path, it, 24);
	for (i = 0; i < n && i < 24; i++) {
		if (it[i].type != ACPI_CRS_GPIO || it[i].gpio_no != crs || it[i].pin_no != line)
			continue;
		c = chip_get(it[i].path);
		if (!c)
			break;
		d = kzalloc(sizeof(*d), GFP_KERNEL);
		if (!d) {
			d = ERR_PTR(-ENOMEM);
			break;
		}
		d->pin = it[i].pin;
		d->amd = !c->soc;
		d->active_low = active_low < 0 ? it[i].active_low : active_low;
		d->reg = c->soc ? intel_pad(c, it[i].pin) :
			 (it[i].pin + 1) * 4 <= c->len[0] ? c->mem[0] + it[i].pin * 4 : NULL;
		if (!d->reg) {
			kfree(d);
			d = ERR_PTR(-ENOENT);
			break;
		}
		if (flags == GPIOD_IN)
			desc_dir(d, false, 0);
		else if (flags == GPIOD_OUT_LOW || flags == GPIOD_OUT_HIGH)
			desc_dir(d, true, (flags == GPIOD_OUT_HIGH) ^ d->active_low);
		break;
	}
	kfree(it);
	return d;
}

/* "<con_id>-gpios" del _DSD: grupos de {dispositivo, indice en _CRS, linea, activo a nivel bajo}, o
 * un 0 suelto donde no hay GPIO. Con idx < 0 devuelve cuantos hay. */
static int from_dsd(struct acpi_device *a, const char *name, int idx, u64 out[3])
{
	u64 v[64];
	int n = acpi_dev_prop(a->path, name, (void *)v, ARRAY_SIZE(v)), i, k = 0;

	if (n < 0)
		return -ENOENT;
	n = min_t(int, n, ARRAY_SIZE(v));
	for (i = 0; i < n; k++) {
		bool ref = v[i] == ~0ull;

		if (k == idx) {
			if (!ref || i + 3 >= n)
				return -ENOENT;
			memcpy(out, &v[i + 1], 3 * sizeof(u64));
			return 0;
		}
		i += ref ? 4 : 1;
	}
	return idx < 0 ? k : -ENOENT;
}

static const struct acpi_gpio_mapping *from_table(struct acpi_device *a, const char *name)
{
	const struct acpi_gpio_mapping *m;

	for (m = a->driver_gpios; m && m->name; m++)
		if (!strcmp(m->name, name) && m->data && m->size)
			return m;
	return NULL;
}

struct gpio_desc *amps_gpiod_get(const struct fwnode_handle *fwnode, const char *con_id, int idx,
				 enum gpiod_flags flags)
{
	struct device tmp = { .fwnode = (struct fwnode_handle *)fwnode };
	struct acpi_device *a = ACPI_COMPANION(&tmp);
	const struct acpi_gpio_mapping *m;
	char name[40];
	u64 v[3] = {};

	if (!a)
		return ERR_PTR(-ENOENT);
	if (con_id) {
		snprintf(name, sizeof(name), "%s-gpios", con_id);
		if (!from_dsd(a, name, idx, v))
			return from_crs(a, v[0], v[1], !!v[2], flags);
		m = from_table(a, name);
		if (m && idx < m->size)
			return from_crs(a, m->data[idx].crs_entry_index, m->data[idx].line_index,
					m->data[idx].active_low, flags);
		return ERR_PTR(-ENOENT);
	}
	/* sin nombre: por su orden en el _CRS, si el firmware no los nombra */
	if (a->driver_gpios || acpi_dev_has_props(a))
		return ERR_PTR(-ENOENT);
	return from_crs(a, idx, 0, -1, flags);
}

int amps_gpiod_count(const struct fwnode_handle *fwnode, const char *con_id)
{
	struct device tmp = { .fwnode = (struct fwnode_handle *)fwnode };
	struct acpi_device *a = ACPI_COMPANION(&tmp);
	const struct acpi_gpio_mapping *m;
	char name[40];
	int n;

	if (!a || !con_id)
		return -ENOENT;
	snprintf(name, sizeof(name), "%s-gpios", con_id);
	n = from_dsd(a, name, -1, NULL);
	if (n > 0)
		return n;
	m = from_table(a, name);
	return m ? m->size : -ENOENT;
}

void gpiod_put(struct gpio_desc *d)
{
	if (!IS_ERR_OR_NULL(d))
		kfree(d);
}

static void devm_put(void *d) { gpiod_put(d); }

struct gpio_desc *devm_gpiod_get_index_optional(struct device *dev, const char *con_id, unsigned int idx,
						enum gpiod_flags flags)
{
	struct gpio_desc *d = amps_gpiod_get(dev_fwnode(dev), con_id, idx, flags);
	int r;

	if (IS_ERR(d))
		return PTR_ERR(d) == -ENOENT ? NULL : d;
	r = devm_add_action_or_reset(dev, devm_put, d);
	return r ? ERR_PTR(r) : d;
}

struct gpio_descs *gpiod_get_array_optional(struct device *dev, const char *con_id, enum gpiod_flags flags)
{
	int i, n = amps_gpiod_count(dev_fwnode(dev), con_id);
	struct gpio_descs *ds;

	if (n <= 0)
		return NULL;
	ds = kzalloc(struct_size(ds, desc, n), GFP_KERNEL);
	if (!ds)
		return ERR_PTR(-ENOMEM);
	for (i = 0; i < n; i++) {
		struct gpio_desc *d = amps_gpiod_get(dev_fwnode(dev), con_id, i, flags);

		if (IS_ERR(d)) {
			gpiod_put_array(ds);
			return ERR_CAST(d);
		}
		ds->desc[ds->ndescs++] = d;
	}
	return ds;
}

void gpiod_put_array(struct gpio_descs *ds)
{
	unsigned int i;

	for (i = 0; i < ds->ndescs; i++)
		gpiod_put(ds->desc[i]);
	kfree(ds);
}

int acpi_dev_add_driver_gpios(struct acpi_device *a, const struct acpi_gpio_mapping *gpios)
{
	if (!a)
		return -EINVAL;
	a->driver_gpios = gpios;
	return 0;
}

void acpi_dev_remove_driver_gpios(struct acpi_device *a)
{
	if (a)
		a->driver_gpios = NULL;
}

/* physdev es el propio acpi_device, que no se libera: la tabla dura lo que el modulo */
int devm_acpi_dev_add_driver_gpios(struct device *dev, const struct acpi_gpio_mapping *gpios)
{
	return acpi_dev_add_driver_gpios(ACPI_COMPANION(dev), gpios);
}
