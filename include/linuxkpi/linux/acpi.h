/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * ACPI para drivers de Linux (L7). Aurora tiene un interprete AML limitado
 * (kernel/acpi_aml.c: evaluar rutas sin argumentos), asi que aqui no hay
 * namespace por dispositivo: ACPI_HANDLE()/ACPI_COMPANION() son NULL y todo
 * lo que evalua metodos (_DSM, _DOD, _ADR) falla con AE_NOT_FOUND. i915 sigue
 * funcionando: el opregion se lee por ASLS (config PCI), no por ACPI.
 * Pendiente (L9): exponer aml_eval con argumentos y handles por dispositivo.
 */
#ifndef _LKPI_LINUX_ACPI_H
#define _LKPI_LINUX_ACPI_H

#include <linux/types.h>
#include <linux/list.h>
#include <linux/notifier.h>
#include <linux/uuid.h>
#include <linux/device.h>
#include <linux/property.h>
#include <linux/slab.h>

typedef void *acpi_handle;
typedef char *acpi_string;
typedef u32 acpi_status;
typedef u32 acpi_object_type;
typedef u64 acpi_integer;

#define AE_OK			0x0000
#define AE_ERROR		0x0001
#define AE_NOT_FOUND		0x0005
#define AE_NOT_EXIST		0x0006
#define AE_SUPPORT		0x0003
#define ACPI_SUCCESS(a)		(!(a))
#define ACPI_FAILURE(a)		(a)

#define ACPI_TYPE_ANY		0
#define ACPI_TYPE_INTEGER	1
#define ACPI_TYPE_STRING	2
#define ACPI_TYPE_BUFFER	3
#define ACPI_TYPE_PACKAGE	4
#define ACPI_TYPE_LOCAL_REFERENCE 0x14

#define ACPI_FULL_PATHNAME	0
#define ACPI_SINGLE_NAME	1
#define ACPI_ALLOCATE_BUFFER	((size_t)-1)

#define ACPI_STATE_S0	0
#define ACPI_STATE_S3	3
#define ACPI_STATE_S4	4
#define ACPI_STATE_S5	5

struct acpi_buffer {
	size_t length;
	void *pointer;
};

union acpi_object {
	acpi_object_type type;
	struct { acpi_object_type type; u64 value; } integer;
	struct { acpi_object_type type; u32 length; char *pointer; } string;
	struct { acpi_object_type type; u32 length; u8 *pointer; } buffer;
	struct { acpi_object_type type; u32 count; union acpi_object *elements; } package;
	struct { acpi_object_type type; u32 actual_type; acpi_handle handle; } reference;
};

struct acpi_gpio_mapping;
struct acpi_device {
	acpi_handle handle;		/* el propio acpi_device */
	struct device dev;		/* hace tambien de "physical node" */
	struct fwnode_handle fwnode;
	const struct acpi_gpio_mapping *driver_gpios;
	char path[96];			/* ruta en el espacio de nombres */
	char hid[16];
	struct acpi_device *next;
};

struct acpi_bus_event {
	struct list_head node;
	char device_class[20];
	char bus_id[15];
	u32 type;
	u32 data;
};

struct acpi_resource_source { u8 index; u16 string_length; char *string_ptr; };
struct acpi_resource_i2c_serialbus {
	u8 revision_id;
	u16 slave_address;
	u32 connection_speed;
	struct acpi_resource_source resource_source;
};
struct acpi_resource {
	u32 type;
	u32 length;
	union { struct acpi_resource_i2c_serialbus i2c_serial_bus; } data;
};
#define ACPI_RESOURCE_TYPE_SERIAL_BUS	19

#define ACPI_FREE(p)		kfree(p)

typedef void (*acpi_notify_handler)(acpi_handle handle, u32 event, void *data);
#define ACPI_SYSTEM_NOTIFY	1
#define ACPI_DEVICE_NOTIFY	2

#ifdef LKPI_ACPI_DEV
/*
 * Dispositivos ACPI de verdad (kernel/linuxkpi/misc/acpi-dev.c), para los drivers que compilan con
 * -DLKPI_ACPI_DEV: amplificadores de sonido. El resto (i915...) sigue sin companero ACPI.
 */
struct acpi_device *lkpi_acpi_companion(const struct device *dev);
struct acpi_device *lkpi_acpi_dev_get(const char *hid, int nth);
struct acpi_device *lkpi_acpi_dev_path(const char *path);	/* cualquier dispositivo, por su ruta */
char *lkpi_acpi_subsystem_id(acpi_handle handle);
int lkpi_acpi_count_serial(struct acpi_device *adev, bool spi);
u64 lkpi_acpi_dsm(acpi_handle handle, const guid_t *guid, u64 rev, u64 func, int *type);
int lkpi_acpi_notify(acpi_handle handle, acpi_notify_handler fn, void *data, bool on);
/* Solo objetos que son un paquete de enteros (los tiempos SSCN/FMCN de un bus I2C). */
acpi_status lkpi_acpi_evaluate(acpi_handle handle, const char *name, void *args, struct acpi_buffer *ret);
#define acpi_evaluate_object(h, n, a, r) lkpi_acpi_evaluate(h, n, a, r)
bool lkpi_acpi_has_props(const struct acpi_device *adev);

#define ACPI_COMPANION(dev)	lkpi_acpi_companion(dev)
#define ACPI_HANDLE(dev)	acpi_device_handle(ACPI_COMPANION(dev))
#define ACPI_COMPANION_SET(d, adev) \
	((d)->fwnode = (adev) ? &((struct acpi_device *)(adev))->fwnode : NULL)
#define has_acpi_companion(dev)	(ACPI_COMPANION(dev) != NULL)

static inline acpi_handle acpi_device_handle(struct acpi_device *adev) { return adev ? adev->handle : NULL; }
static inline struct fwnode_handle *acpi_fwnode_handle(struct acpi_device *adev)
{
	return adev ? &adev->fwnode : NULL;
}
static inline struct acpi_device *acpi_dev_get_first_match_dev(const char *hid, const char *uid, s64 hrv)
{
	return lkpi_acpi_dev_get(hid, 0);
}
static inline void acpi_dev_put(struct acpi_device *adev) {}
static inline struct device *acpi_get_first_physical_node(struct acpi_device *adev) { return &adev->dev; }
static inline const char *acpi_get_subsystem_id(acpi_handle handle) { return lkpi_acpi_subsystem_id(handle); }
static inline const char *acpi_dev_name(struct acpi_device *adev) { return dev_name(&adev->dev); }
static inline bool acpi_dev_has_props(const struct acpi_device *adev) { return lkpi_acpi_has_props(adev); }
static inline int i2c_acpi_client_count(struct acpi_device *adev) { return lkpi_acpi_count_serial(adev, false); }
static inline bool acpi_check_dsm(acpi_handle handle, const guid_t *guid, u64 rev, u64 funcs)
{
	int type;
	u64 mask = lkpi_acpi_dsm(handle, guid, rev, 0, &type);

	/* bit 0: hay alguna funcion ademas de la 0 */
	return type && funcs && (mask & 1) && (mask & funcs) == funcs;
}
static inline union acpi_object *acpi_evaluate_dsm_typed(acpi_handle handle, const guid_t *guid, u64 rev, u64 func,
							 union acpi_object *argv4, acpi_object_type type)
{
	int t;
	u64 v = lkpi_acpi_dsm(handle, guid, rev, func, &t);
	union acpi_object *o;

	if (type != ACPI_TYPE_INTEGER || t != ACPI_TYPE_INTEGER)
		return NULL;
	o = kzalloc(sizeof(*o), GFP_KERNEL);
	if (o) {
		o->type = ACPI_TYPE_INTEGER;
		o->integer.value = v;
	}
	return o;
}
static inline acpi_status acpi_install_notify_handler(acpi_handle handle, u32 type, acpi_notify_handler fn, void *data)
{
	return lkpi_acpi_notify(handle, fn, data, true) ? AE_ERROR : AE_OK;
}
static inline acpi_status acpi_remove_notify_handler(acpi_handle handle, u32 type, acpi_notify_handler fn)
{
	return lkpi_acpi_notify(handle, fn, NULL, false) ? AE_ERROR : AE_OK;
}
#else
#define ACPI_HANDLE(dev)	((acpi_handle)NULL)
#define ACPI_COMPANION(dev)	((struct acpi_device *)NULL)
#define has_acpi_companion(dev)	(false)

static inline acpi_handle acpi_device_handle(struct acpi_device *adev) { return adev ? adev->handle : NULL; }
static inline struct fwnode_handle *acpi_fwnode_handle(struct acpi_device *adev) { return NULL; }
static inline union acpi_object *acpi_evaluate_dsm_typed(acpi_handle handle, const guid_t *guid, u64 rev, u64 func,
							 union acpi_object *argv4, acpi_object_type type)
{
	return NULL;
}
static inline bool acpi_check_dsm(acpi_handle handle, const guid_t *guid, u64 rev, u64 funcs) { return false; }
#endif /* LKPI_ACPI_DEV */
static inline struct acpi_device *acpi_find_child_device(struct acpi_device *parent, u64 address, bool check_children)
{
	return NULL;
}
static inline acpi_status acpi_get_handle(acpi_handle parent, const char *pathname, acpi_handle *ret)
{
	return AE_NOT_FOUND;
}
#ifndef LKPI_ACPI_DEV
static inline acpi_status acpi_evaluate_object(acpi_handle handle, const char *pathname, void *args, struct acpi_buffer *ret)
{
	return AE_NOT_FOUND;
}
#endif
static inline acpi_status acpi_get_name(acpi_handle handle, u32 name_type, struct acpi_buffer *buffer)
{
	return AE_NOT_FOUND;
}
static inline union acpi_object *acpi_evaluate_dsm(acpi_handle handle, const guid_t *guid, u64 rev, u64 func,
						   union acpi_object *argv4)
{
	return NULL;
}
#ifdef LKPI_ACPI_DEV
/* Solo los recursos I2C, que es lo que miran los amplificadores. */
int lkpi_acpi_dev_get_resources(struct acpi_device *adev, struct list_head *list,
					 int (*preproc)(struct acpi_resource *, void *), void *preproc_data);
#define acpi_dev_get_resources(a, l, p, d) lkpi_acpi_dev_get_resources(a, l, p, d)
#else
static inline int acpi_dev_get_resources(struct acpi_device *adev, struct list_head *list,
					 int (*preproc)(struct acpi_resource *, void *), void *preproc_data)
{
	return 0;
}
#endif
static inline void acpi_dev_free_resource_list(struct list_head *list) {}
static inline int register_acpi_notifier(struct notifier_block *nb) { return 0; }
static inline int unregister_acpi_notifier(struct notifier_block *nb) { return 0; }
static inline u32 acpi_target_system_state(void) { return ACPI_STATE_S0; }

static inline bool acpi_has_method(acpi_handle handle, const char *name) { return false; }
static inline const char *acpi_format_exception(acpi_status s) { return "acpi"; }
#endif
