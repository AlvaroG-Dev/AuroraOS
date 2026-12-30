/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Dispositivos ACPI para drivers de Linux que cuelgan de un bus sin enumeracion
 * (amplificadores de sonido por I2C/SPI): struct acpi_device, propiedades _DSD,
 * _SUB, _DSM y avisos Notify, sobre kernel/acpi_crs.c.
 */
#define LKPI_ACPI_DEV 1
#include <linux/acpi.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "../../acpi_crs.h"

int acpi_notify_listen(const char *path, void (*fn)(void *data, unsigned int value), void *data);
void acpi_notify_unlisten(const char *path, void (*fn)(void *, unsigned int));

static DEFINE_MUTEX(adev_lock);
static struct acpi_device *adevs;
static const char acpi_fwnode_mark;	/* fwnode->ops de los nuestros */

/* El nodo no se libera nunca: los hay en el firmware o no los hay. */
static void adev_release(struct device *dev) { }

static struct acpi_device *adev_of(const char *path, const char *hid, int nth)
{
	struct acpi_device *a;

	mutex_lock(&adev_lock);
	for (a = adevs; a; a = a->next)
		if (!strcmp(a->path, path))
			break;
	if (!a) {
		a = kzalloc(sizeof(*a), GFP_KERNEL);
		if (a) {
			strscpy(a->path, path, sizeof(a->path));
			strscpy(a->hid, hid, sizeof(a->hid));
			a->handle = a;
			a->fwnode.ops = &acpi_fwnode_mark;
			device_initialize(&a->dev);
			a->dev.release = adev_release;
			a->dev.fwnode = &a->fwnode;
			dev_set_name(&a->dev, "%s:%02x", hid, nth);
			a->next = adevs;
			adevs = a;
		}
	}
	mutex_unlock(&adev_lock);
	return a;
}

struct acpi_device *lkpi_acpi_dev_get(const char *hid, int nth)
{
	char path[96];

	return acpi_dev_find(hid, nth, path, sizeof(path)) ? NULL : adev_of(path, hid, nth);
}
EXPORT_SYMBOL(lkpi_acpi_dev_get);

struct acpi_device *lkpi_acpi_dev_path(const char *path)
{
	char hid[16] = "device";

	acpi_dev_string(path, "_HID", hid, sizeof(hid));
	return adev_of(path, hid, 0);
}
EXPORT_SYMBOL(lkpi_acpi_dev_path);

static struct acpi_device *fwnode_adev(const struct fwnode_handle *fwnode)
{
	if (IS_ERR_OR_NULL(fwnode) || fwnode->ops != &acpi_fwnode_mark)
		return NULL;
	return container_of((struct fwnode_handle *)fwnode, struct acpi_device, fwnode);
}

struct acpi_device *lkpi_acpi_companion(const struct device *dev)
{
	return dev ? fwnode_adev(dev->fwnode) : NULL;
}
EXPORT_SYMBOL(lkpi_acpi_companion);

struct fwnode_handle *lkpi_dev_acpi_fwnode(const struct device *dev)
{
	return dev ? dev->fwnode : NULL;
}
EXPORT_SYMBOL(lkpi_dev_acpi_fwnode);

/* Como fwnode_property_read_u32_array: con val NULL devuelve cuantos hay. */
int lkpi_fwnode_property_read_u32_array(const struct fwnode_handle *fwnode, const char *propname, u32 *val,
					size_t nval)
{
	struct acpi_device *a = fwnode_adev(fwnode);
	u64 v[16];
	int n, i;

	if (!a)
		return -EINVAL;
	n = acpi_dev_prop(a->path, propname, v, ARRAY_SIZE(v));
	if (n < 0)
		return -EINVAL;
	if (!val)
		return n;
	if (nval > n || nval > ARRAY_SIZE(v))
		return -EOVERFLOW;
	for (i = 0; i < nval; i++) {
		if (v[i] > U32_MAX)
			return -EPROTO;
		val[i] = v[i];
	}
	return 0;
}
EXPORT_SYMBOL(lkpi_fwnode_property_read_u32_array);

bool lkpi_acpi_has_props(const struct acpi_device *adev)
{
	return adev && acpi_dev_prop(adev->path, NULL, NULL, 0) > 0;
}
EXPORT_SYMBOL(lkpi_acpi_has_props);

acpi_status lkpi_acpi_evaluate(acpi_handle handle, const char *name, void *args, struct acpi_buffer *ret)
{
	struct acpi_device *a = handle;
	union acpi_object *o;
	u64 v[8];
	int i, n;

	if (!a || !ret || ret->length != ACPI_ALLOCATE_BUFFER)
		return AE_SUPPORT;
	n = acpi_dev_ints(a->path, name, v, ARRAY_SIZE(v));
	if (n < 1 || n > ARRAY_SIZE(v))
		return AE_NOT_FOUND;
	o = kcalloc(n + 1, sizeof(*o), GFP_KERNEL);
	if (!o)
		return AE_ERROR;
	o[0].type = ACPI_TYPE_PACKAGE;
	o[0].package.count = n;
	o[0].package.elements = &o[1];
	for (i = 0; i < n; i++) {
		o[i + 1].type = ACPI_TYPE_INTEGER;
		o[i + 1].integer.value = v[i];
	}
	ret->pointer = o;
	ret->length = (n + 1) * sizeof(*o);
	return AE_OK;
}
EXPORT_SYMBOL(lkpi_acpi_evaluate);

char *lkpi_acpi_subsystem_id(acpi_handle handle)
{
	struct acpi_device *a = handle;
	char sub[32], *s;

	if (!a || acpi_dev_string(a->path, "_SUB", sub, sizeof(sub)) || !sub[0])
		return ERR_PTR(-ENODATA);
	s = kstrdup(sub, GFP_KERNEL);
	return s ? s : ERR_PTR(-ENOMEM);
}
EXPORT_SYMBOL(lkpi_acpi_subsystem_id);

int lkpi_acpi_count_serial(struct acpi_device *adev, bool spi)
{
	struct acpi_crs_item *it;
	int i, n, c = 0;

	if (!adev)
		return 0;
	it = kcalloc(24, sizeof(*it), GFP_KERNEL);
	if (!it)
		return -ENOMEM;
	n = acpi_dev_crs(adev->path, it, 24);
	for (i = 0; i < n && i < 24; i++)
		c += it[i].type == (spi ? ACPI_CRS_SPI : ACPI_CRS_I2C);
	kfree(it);
	return c;
}
EXPORT_SYMBOL(lkpi_acpi_count_serial);

int lkpi_acpi_dev_get_resources(struct acpi_device *adev, struct list_head *list,
				int (*preproc)(struct acpi_resource *, void *), void *preproc_data)
{
	struct acpi_crs_item *it;
	int i, n, r = 0;

	if (!adev || !preproc)
		return -EINVAL;
	it = kcalloc(24, sizeof(*it), GFP_KERNEL);
	if (!it)
		return -ENOMEM;
	n = acpi_dev_crs(adev->path, it, 24);
	for (i = 0; i < n && i < 24 && r >= 0; i++) {
		struct acpi_resource ar = { .type = ACPI_RESOURCE_TYPE_SERIAL_BUS };

		if (it[i].type != ACPI_CRS_I2C)
			continue;
		ar.data.i2c_serial_bus.slave_address = it[i].addr;
		ar.data.i2c_serial_bus.connection_speed = it[i].speed;
		r = preproc(&ar, preproc_data);
	}
	kfree(it);
	return r < 0 ? r : 0;
}
EXPORT_SYMBOL(lkpi_acpi_dev_get_resources);

/* *type: ACPI_TYPE_INTEGER, ACPI_TYPE_BUFFER (mascara) o 0 si no hay _DSM. */
u64 lkpi_acpi_dsm(acpi_handle handle, const guid_t *guid, u64 rev, u64 func, int *type)
{
	struct acpi_device *a = handle;
	u64 v = 0;
	int r = a ? acpi_dev_dsm(a->path, (const u8 *)guid, rev, func, &v) : -1;

	*type = r == 1 ? ACPI_TYPE_INTEGER : r == 2 ? ACPI_TYPE_BUFFER : 0;
	return v;
}
EXPORT_SYMBOL(lkpi_acpi_dsm);

static struct {
	struct acpi_device *a;
	acpi_notify_handler fn;
	void *data;
} notif[4];

static void notify_tramp(void *data, unsigned int value)
{
	int i = (long)data;
	acpi_notify_handler fn = READ_ONCE(notif[i].fn);

	if (fn)
		fn(notif[i].a, value, notif[i].data);
}

int lkpi_acpi_notify(acpi_handle handle, acpi_notify_handler fn, void *data, bool on)
{
	struct acpi_device *a = handle;
	int i, r = -ENOENT;

	if (!a)
		return -EINVAL;
	mutex_lock(&adev_lock);
	for (i = 0; i < ARRAY_SIZE(notif) && r; i++) {
		if (on && !notif[i].fn) {
			if (!notif[i].a) {
				/* el oyente del nucleo se queda puesto; solo se cambia a quien llama */
				if (acpi_notify_listen(a->path, notify_tramp, (void *)(long)i))
					break;
				notif[i].a = a;
			} else if (notif[i].a != a) {
				continue;
			}
			notif[i].data = data;
			WRITE_ONCE(notif[i].fn, fn);
			r = 0;
		} else if (!on && notif[i].a == a && notif[i].fn == fn) {
			WRITE_ONCE(notif[i].fn, NULL);
			r = 0;
		}
	}
	mutex_unlock(&adev_lock);
	return r;
}
EXPORT_SYMBOL(lkpi_acpi_notify);
