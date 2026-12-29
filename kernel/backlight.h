// kernel/backlight.h — control de brillo del panel.
//
// Registro unico de "proveedores" de brillo. Los proveedores son:
//   - la clase backlight de LinuxKPI (intel_backlight de i915, amdgpu_bl, nvidia_wmi_ec...),
//     que se registra desde linuxkpi.kur (kbl_register / kbl_unregister);
//   - ACPI video (_BCL/_BCM/_BQC) leido por el interprete AML, que Aurora registra sola
//     si el firmware lo declara y no aparece uno nativo;
//   - los de otros drivers (EC de fabricante...) con la misma interfaz.
// La interfaz hacia la interfaz grafica y las apps es un porcentaje 0..100.
// Linux-compat: cada proveedor aparece en /sys/class/backlight/<nombre>/ (los de LinuxKPI los
// publica la propia capa; los demas, este modulo).
#ifndef KERNEL_BACKLIGHT_H
#define KERNEL_BACKLIGHT_H

#include <stdint.h>

#define KBL_RAW 1      // control directo del panel (intel_backlight)
#define KBL_PLATFORM 2 // WMI/vendor
#define KBL_FIRMWARE 3 // ACPI video

typedef struct kbl_ops {
  int (*get)(void *ctx);          // valor actual 0..max, o <0 si error
  int (*set)(void *ctx, int val); // 0 si OK
} kbl_ops_t;

// Registra un proveedor. Devuelve un id >= 0 o -errno. `published`=1 si el
// llamante ya expone /sys/class/backlight/<name> (LinuxKPI).
int kbl_register(const char *name, int type, int max, const kbl_ops_t *ops,
                 void *ctx, int published);
void kbl_unregister(int id);

// El proveedor `id` cambio a `val` por su cuenta (escritura en sysfs, el propio driver).
void kbl_note(int id, int val);

// Proveedor activo (el de mayor prioridad: raw > firmware > platform, como Linux).
int kbl_present(void);
int kbl_get_percent(void); // -1 si no hay
int kbl_set_percent(int pct); // limita a 5..100; 0 si OK. No bloquea: lo aplica un hilo.
int kbl_step(int dir); // teclas de brillo: +1 sube un paso, -1 lo baja
// Porcentaje elegido por el usuario (-1 = ninguno todavia) y su restauracion al
// arrancar: vale tambien para el proveedor nativo, que se registra tarde.
int kbl_wanted(void);
void kbl_restore(int pct);
// Sube cada vez que cambia el conjunto de proveedores o el brillo.
uint32_t kbl_generation(void);

// Descubre ACPI video y arranca el hilo que aplica los cambios. Idempotente.
void backlight_start(void);

#endif
