/* Se incluye antes de cada fuente del nucleo MMC: lo que Linux saca de device tree, propiedades de
 * firmware, LEDs, wakeup y entropia, que en Aurora no existe (el lector de tarjetas es PCI). */
#include <linux/types.h>
#include <linux/device.h>
#include <linux/notifier.h>
#include <linux/mod_devicetable.h>
#include <linux/random.h>
#include <linux/property.h>
#include <linux/pm_runtime.h>

#ifndef NOTIFY_DONE
#define NOTIFY_DONE 0x0000
#define NOTIFY_OK 0x0001
#endif
static inline void lkpi_add_randomness(const void *buf, size_t len) { }
#define add_device_randomness(b, l) lkpi_add_randomness(b, l)
static inline int device_property_count_u32(const struct device *dev, const char *name) { return -22; }
static inline int device_property_read_u32_array(const struct device *dev, const char *name, u32 *val, size_t n) { return -22; }
static inline int of_alias_get_id(void *np, const char *stem) { return -19; }
static inline int of_alias_get_highest_id(const char *stem) { return -19; }
struct wakeup_source;
static inline struct wakeup_source *wakeup_source_register(struct device *dev, const char *name) { return NULL; }
static inline void wakeup_source_unregister(struct wakeup_source *ws) { }
static inline int pm_generic_suspend(struct device *dev) { return 0; }
static inline int pm_generic_resume(struct device *dev) { return 0; }
static inline int pm_generic_runtime_suspend(struct device *dev) { return 0; }
static inline int pm_generic_runtime_resume(struct device *dev) { return 0; }
struct led_trigger;
static inline void led_trigger_register_simple(const char *name, struct led_trigger **trigger) { *trigger = NULL; }
static inline void led_trigger_unregister_simple(struct led_trigger *trigger) { }
static inline void led_trigger_event(struct led_trigger *trigger, int event) { }
static inline int pm_runtime_put_sync_suspend(struct device *dev) { return 0; }
static inline void __pm_wakeup_event(struct wakeup_source *ws, unsigned int msec) { }
/* ---- SDHCI ---- */
#ifndef PCI_CLASS_SYSTEM_SDHCI
#define PCI_CLASS_SYSTEM_SDHCI 0x0805
#endif
struct regulator;
static inline int regulator_get_current_limit(struct regulator *r) { return -22; }
static inline int regulator_is_supported_voltage(struct regulator *r, int min_uV, int max_uV) { return 0; }
static inline int device_property_read_u64(const struct device *dev, const char *name, u64 *val) { return -22; }
struct dma_chan;
static inline int dmaengine_terminate_sync(struct dma_chan *chan) { return 0; }
#define PM_QOS_LATENCY_ANY ((s32)(~(__u32)0 >> 1))
static inline int dev_pm_qos_expose_latency_tolerance(struct device *dev) { return 0; }
static inline void dev_pm_qos_hide_latency_tolerance(struct device *dev) { }
static inline void device_wakeup_disable(struct device *dev) { }
static inline void pm_suspend_ignore_children(struct device *dev, bool enable) { }
#define DEFINE_DYNAMIC_DEBUG_METADATA(name, fmt) static const int name __attribute__((unused)) = 0
#define DYNAMIC_DEBUG_BRANCH(name) 0
