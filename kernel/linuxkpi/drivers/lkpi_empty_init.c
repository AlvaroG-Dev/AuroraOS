/* Modulo biblioteca (solo exporta simbolos): el cargador exige un kur_init. */
#include <linux/module.h>
#include <linux/init.h>

static int __init lkpi_lib_init(void) { return 0; }
module_init(lkpi_lib_init);
MODULE_LICENSE("GPL");
