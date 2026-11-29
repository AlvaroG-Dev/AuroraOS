#ifndef _LKPI_LINUX_LEDS_H
#define _LKPI_LINUX_LEDS_H
#include <linux/types.h>
#include <linux/list.h>
/* LEDs: sin subsistema; solo los tipos para que compilen los callbacks de los drivers. */
enum led_brightness { LED_OFF = 0, LED_ON = 1, LED_HALF = 127, LED_FULL = 255 };
struct led_classdev {
	const char *name;
	enum led_brightness brightness;
	enum led_brightness max_brightness;
	const char *default_trigger;
	int (*blink_set)(struct led_classdev *led, unsigned long *delay_on, unsigned long *delay_off);
	void (*brightness_set)(struct led_classdev *led, enum led_brightness brightness);
	int (*brightness_set_blocking)(struct led_classdev *led, enum led_brightness brightness);
};
struct device;
static inline int led_classdev_register(struct device *parent, struct led_classdev *led) { return 0; }
static inline int devm_led_classdev_register(struct device *parent, struct led_classdev *led) { return 0; }
static inline void led_classdev_unregister(struct led_classdev *led) { }
struct gpio_led {
	const char *name;
	const char *default_trigger;
	unsigned gpio;
	unsigned active_low : 1;
	unsigned retain_state_suspended : 1;
	unsigned panic_indicator : 1;
	unsigned default_state : 2;
	unsigned retain_state_shutdown : 1;
	struct gpio_desc *gpiod;
};
#endif
