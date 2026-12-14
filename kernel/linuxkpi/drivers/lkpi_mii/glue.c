/* mii.kur: biblioteca (mii.c solo exporta funciones); modulo sin init propio. */
#include <linux/module.h>
#include <linux/init.h>

static int __init lkpi_mii_init(void) { return 0; }
module_init(lkpi_mii_init);
MODULE_LICENSE("GPL");
