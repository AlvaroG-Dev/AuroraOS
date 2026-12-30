// kernel/gfx/uiprefs.h
//
// Preferencias del escritorio que el kernel necesita al pintar: zona horaria
// (desfase en segundos respecto a UTC), que muestra el reloj de la barra
// superior y que elementos extra lleva, el pre-ajuste de apariencia y el
// modo de ahorro de energia. Las escribe Configuracion (root) en
// /sys/kernel/aurora/* y las restaura aurora-boot desde /data/etc/aurora/ui.conf.

#ifndef KERNEL_GFX_UIPREFS_H
#define KERNEL_GFX_UIPREFS_H

#include "../rtc.h"
#include <stdint.h>

// Bits de /sys/kernel/aurora/menubar (que muestra la barra superior).
#define UIP_BAR_SECONDS 0x0001  // reloj con segundos
#define UIP_BAR_WEEKDAY 0x0002  // "lun" delante de la fecha
#define UIP_BAR_DATE 0x0004     // "21 dic"
#define UIP_BAR_12H 0x0008      // 3:05 p. m. en vez de 15:05
#define UIP_BAR_BATPCT 0x0010   // porcentaje junto al icono de bateria
#define UIP_BAR_CPU 0x0020      // uso de CPU (%)
#define UIP_BAR_RAM 0x0040      // memoria usada (GB)
#define UIP_BAR_NET 0x0080      // icono de red
#define UIP_BAR_VOL 0x0100      // icono de volumen
#define UIP_BAR_BAT 0x0200      // icono de bateria
#define UIP_BAR_YEAR 0x0400     // año en la fecha
#define UIP_BAR_DEFAULT                                                        \
  (UIP_BAR_WEEKDAY | UIP_BAR_DATE | UIP_BAR_NET | UIP_BAR_VOL | UIP_BAR_BAT | UIP_BAR_BATPCT)

// Pre-ajustes de apariencia (/sys/kernel/aurora/preset).
enum {
  UIP_PRESET_AURORA = 0, // el de siempre: cristal, esquinas 16 px
  UIP_PRESET_CRISTAL,    // mas transparente y mas desenfoque
  UIP_PRESET_SOLIDO,     // sin transparencias (rapido, legible)
  UIP_PRESET_COMPACTO,   // esquinas pequeñas, barra y Dock mas bajos
  UIP_PRESET_GRAFITO,    // tonos neutros oscuros, acento gris azulado
  UIP_PRESET_COUNT
};

typedef struct {
  int glass_alpha_pct;  // 100 = el cristal de siempre; 0 = opaco
  int blur_scale_pct;   // 100 = radio normal
  int corner_radius;    // px de las esquinas de ventana
  int dock_scale_pct;   // tamaño de los iconos del Dock
  uint32_t accent;      // 0 = acento de siempre
} uip_preset_t;

extern volatile int32_t g_uip_tz_offset_s;
extern volatile uint32_t g_uip_bar;
extern volatile int g_uip_preset;
extern volatile int g_uip_power_save;

void uiprefs_init(void);
const uip_preset_t *uiprefs_preset(void);

// Hora local (UTC del reloj del sistema + desfase). 1 = ok.
int local_read_datetime(rtc_datetime_t *out);
// Convierte segundos UNIX (ya desplazados) a fecha. Devuelve el dia de la
// semana (0 = domingo).
int uip_epoch_to_dt(int64_t t, rtc_datetime_t *out);

#endif
