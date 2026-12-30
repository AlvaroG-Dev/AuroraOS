// kernel/audio_ctl.h — volumen maestro del sistema para el panel y las apps.
//
// Los drivers de sonido (ALSA de LinuxKPI en linuxkpi.kur, drivers .aur nativos)
// registran un "mezclador" con operaciones de volumen en porcentaje; la barra de
// menus y el Centro de control usan solo esta interfaz. El audio de las apps va
// por /dev/snd (ALSA) o PipeWire/Pulse, no por aqui.
#ifndef KERNEL_AUDIO_CTL_H
#define KERNEL_AUDIO_CTL_H

#include <stdint.h>

typedef struct ksnd_mixer_ops {
  int (*get_volume)(void *ctx);          // 0..100, o <0 si no hay control de volumen
  int (*set_volume)(void *ctx, int pct); // 0 si OK
  int (*get_mute)(void *ctx);            // 1 silenciado, 0 no, <0 sin control
  int (*set_mute)(void *ctx, int mute);
} ksnd_mixer_ops_t;

// Registra un mezclador (una tarjeta de sonido). Devuelve id >= 0 o -errno.
int ksnd_register(const char *name, const ksnd_mixer_ops_t *ops, void *ctx);
void ksnd_unregister(int id);

int ksnd_present(void);       // hay algun mezclador
int ksnd_get_volume(void);    // 0..100 (ultimo valor conocido), -1 si no hay
int ksnd_set_volume(int pct); // no bloquea: lo aplica un hilo
int ksnd_get_mute(void);      // 0/1, -1 si no hay
int ksnd_set_mute(int mute);
const char *ksnd_name(void); // nombre del dispositivo activo, "" si no hay
// Valores elegidos por el usuario (-1 = ninguno todavia) y su restauracion al
// arrancar: valen tambien para las tarjetas que se registren despues.
void ksnd_wanted(int *vol, int *mute);
void ksnd_restore(int vol, int mute);
uint32_t ksnd_generation(void); // sube con cada cambio visible

#endif
