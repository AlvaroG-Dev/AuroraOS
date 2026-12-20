/* bootloader/bios/slots.h - slots A/B con cuenta de intentos (como el cargador UEFI) */
#ifndef AURORA_BIOS_SLOTS_H
#define AURORA_BIOS_SLOTS_H
#include "bios.h"

/* Lee /aurora/boot.state de la ESP, elige el slot, cuenta el intento ANTES de
 * arrancar y anade aur.slot=/aur.trial=/aur.slotfailed= a la cmdline. */
void bios_slot_select(bios_config_t *cfg);

#endif
