/* Se incluye antes de cada fuente de MEI: en Linux synchronize_irq es una funcion y MEI la usa de
 * miembro de mei_hw_ops (ops->synchronize_irq(dev)); en la capa es una macro. */
#include <linux/interrupt.h>
#include <linux/types.h>
#include <linux/uuid.h>
#include <linux/mod_devicetable.h>
#undef synchronize_irq
static inline void synchronize_irq(unsigned int irq) { lkpi_synchronize_irq(irq); }
