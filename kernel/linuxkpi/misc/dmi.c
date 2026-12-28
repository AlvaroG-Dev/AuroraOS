// SPDX-License-Identifier: GPL-2.0-only
// Ajustes por modelo (DMI) para los drivers de Linux. La tabla SMBIOS la lee
// kernel/dmi.c; aqui estan las comparaciones de drivers/firmware/dmi_scan.c.
#include <linux/kernel.h>
#include <linux/dmi.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/mutex.h>

extern const char *kdmi_get(int field);
extern const u8 *kdmi_table(size_t *len);

static LIST_HEAD(dmi_devices);
static DEFINE_MUTEX(dmi_lock);
static bool dmi_devices_ready;

int dmi_walk(void (*decode)(const struct dmi_header *, void *), void *private_data)
{
	size_t len;
	const u8 *p = kdmi_table(&len), *end = p + len;

	if (!p)
		return -ENXIO;
	while (p + sizeof(struct dmi_header) <= end) {
		const struct dmi_header *dm = (const struct dmi_header *)p;
		const u8 *s = p + dm->length;

		if (dm->length < sizeof(*dm))
			break;
		while (s + 1 < end && (s[0] || s[1]))
			s++;
		if (s + 1 >= end)
			break;
		decode(dm, private_data);
		if (dm->type == 127)
			break;
		p = s + 2;
	}
	return 0;
}
EXPORT_SYMBOL_GPL(dmi_walk);

/* Cadena `idx` de la estructura; dmi_walk ya comprobo el doble NUL final. */
static const char *dmi_string(const struct dmi_header *dm, u8 idx)
{
	const char *s = (const char *)dm + dm->length;

	if (!idx)
		return "";
	while (--idx && *s)
		s += strlen(s) + 1;
	return s;
}

static void dmi_add_device(int type, const char *name)
{
	struct dmi_device *dev = kzalloc(sizeof(*dev), GFP_KERNEL);

	if (!dev)
		return;
	dev->type = type;
	dev->name = name;
	list_add(&dev->list, &dmi_devices);
}

static void dmi_collect(const struct dmi_header *dm, void *unused)
{
	const u8 *d = (const u8 *)dm;
	int i;

	if (dm->type == 10) {	/* dispositivos en placa (pares tipo, cadena) */
		for (i = 0; i < (dm->length - 4) / 2; i++)
			if (d[4 + i * 2] & 0x80)
				dmi_add_device(d[4 + i * 2] & 0x7f, dmi_string(dm, d[5 + i * 2]));
	} else if (dm->type == 11 && dm->length >= 5) {
		for (i = 1; i <= d[4]; i++) {
			const char *s = dmi_string(dm, i);

			if (*s)
				dmi_add_device(DMI_DEV_TYPE_OEM_STRING, s);
		}
	}
}

const struct dmi_device *dmi_find_device(int type, const char *name, const struct dmi_device *from)
{
	const struct list_head *d;

	mutex_lock(&dmi_lock);
	if (!dmi_devices_ready) {
		dmi_devices_ready = true;
		dmi_walk(dmi_collect, NULL);
	}
	mutex_unlock(&dmi_lock);
	for (d = from ? from->list.next : dmi_devices.next; d != &dmi_devices; d = d->next) {
		const struct dmi_device *dev = list_entry(d, struct dmi_device, list);

		if ((type == DMI_DEV_TYPE_ANY || dev->type == type) &&
		    (!name || !strcmp(dev->name, name)))
			return dev;
	}
	return NULL;
}
EXPORT_SYMBOL(dmi_find_device);

static bool dmi_matches(const struct dmi_system_id *dmi)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(dmi->matches); i++) {
		int s = dmi->matches[i].slot;
		const char *id;

		if (s == DMI_NONE)
			break;
		if (s == DMI_OEM_STRING) {
			if (dmi_find_device(DMI_DEV_TYPE_OEM_STRING, dmi->matches[i].substr, NULL))
				continue;
			return false;
		}
		id = kdmi_get(s);
		if (!id)
			return false;
		if (dmi->matches[i].exact_match ? strcmp(id, dmi->matches[i].substr) != 0 :
						  !strstr(id, dmi->matches[i].substr))
			return false;
	}
	return true;
}

int dmi_check_system(const struct dmi_system_id *list)
{
	const struct dmi_system_id *d;
	int count = 0;

	for (d = list; d->matches[0].slot != DMI_NONE; d++)
		if (dmi_matches(d)) {
			count++;
			if (d->callback && d->callback(d))
				break;
		}
	return count;
}
EXPORT_SYMBOL(dmi_check_system);

const struct dmi_system_id *dmi_first_match(const struct dmi_system_id *list)
{
	const struct dmi_system_id *d;

	for (d = list; d->matches[0].slot != DMI_NONE; d++)
		if (dmi_matches(d))
			return d;
	return NULL;
}
EXPORT_SYMBOL(dmi_first_match);

const char *dmi_get_system_info(int field)
{
	return kdmi_get(field);
}
EXPORT_SYMBOL(dmi_get_system_info);

bool dmi_match(enum dmi_field f, const char *str)
{
	const char *info = kdmi_get(f);

	return info && str ? !strcmp(info, str) : (const void *)info == (const void *)str;
}
EXPORT_SYMBOL_GPL(dmi_match);

bool dmi_name_in_vendors(const char *str)
{
	static const int fields[] = { DMI_SYS_VENDOR, DMI_BOARD_VENDOR };
	int i;

	for (i = 0; i < ARRAY_SIZE(fields); i++) {
		const char *s = kdmi_get(fields[i]);

		if (s && strstr(s, str))
			return true;
	}
	return false;
}
EXPORT_SYMBOL(dmi_name_in_vendors);
