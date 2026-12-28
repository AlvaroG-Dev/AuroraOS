// kernel/acpi_hotkeys.h — teclas de funcion que llegan por ACPI.
#ifndef KERNEL_ACPI_HOTKEYS_H
#define KERNEL_ACPI_HOTKEYS_H

// Arranca el hilo que atiende los avisos y la parte de Toshiba. Idempotente;
// `acpi.hotkeys=0` en la cmdline lo desactiva.
void acpi_hotkeys_start(void);

// Ruta ACPI del controlador embebido (la da acpi_button.c al encontrarlo).
void acpi_hotkeys_set_ec(const char *path);

// El EC ha dado la consulta `q`: encola la ejecucion de su _Qxx.
void acpi_hotkeys_query(int q);

// Pulsada la tecla Fn de un Toshiba TOS1900 (scancode 0x6E). 1 si se atiende.
int acpi_hotkeys_fn_key(void);

// Avisos Notify() de un dispositivo concreto para su driver; `fn` corre en el
// hilo de teclas, puede dormir y evaluar AML. 0 si OK.
int acpi_notify_listen(const char *path, void (*fn)(void *data, unsigned value),
                       void *data);
void acpi_notify_unlisten(const char *path, void (*fn)(void *, unsigned));

#endif
