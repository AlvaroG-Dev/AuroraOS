// kernel/acpi_crs.h
// Recursos ACPI (_CRS) y propiedades de un dispositivo, ya descifrados: buses
// I2C/SPI, GPIO, memoria e IRQ. Lo usan los drivers que cuelgan de esos buses.
#ifndef KERNEL_ACPI_CRS_H
#define KERNEL_ACPI_CRS_H

#ifdef _LKPI_LINUX_TYPES_H // desde LinuxKPI: los tipos ya estan
#else
#include <stddef.h>
#include <stdint.h>
#endif

enum acpi_crs_type {
  ACPI_CRS_MEM = 1, // addr, len
  ACPI_CRS_IRQ,     // pin
  ACPI_CRS_I2C,     // addr, speed, path del controlador
  ACPI_CRS_SPI,     // addr (chip select), speed, spi_mode, cs_high, bits, path
  ACPI_CRS_GPIO,    // pin, gpio_int, pull, out, path del controlador
};

struct acpi_crs_item {
  int type;
  uint64_t addr, len;
  uint32_t speed;   // Hz
  uint32_t pin;
  uint32_t gpio_no; // indice de la conexion GPIO dentro del _CRS (como Linux)
  uint32_t pin_no;  // y del pin dentro de esa conexion
  uint8_t spi_mode; // CPOL<<1 | CPHA
  uint8_t cs_high, bits, wire3;
  uint8_t gpio_int; // 1 GpioInt, 0 GpioIo
  uint8_t active_low, edge, pull, io_restrict;
  char path[96];    // ruta del controlador, absoluta si existe
};

// Descifra una lista de recursos en bruto. Devuelve cuantos hay (puede pasar de
// `max`; solo se guardan `max`), o -1 si esta mal formada. `scope` es la ruta
// del dispositivo, para resolver los nombres relativos de los controladores.
int acpi_crs_parse(const uint8_t *buf, uint32_t len, const char *scope,
                   struct acpi_crs_item *out, int max);

// Los de `dev` (evalua su _CRS). -1 si no tiene.
int acpi_dev_crs(const char *dev, struct acpi_crs_item *out, int max);

// El `nth` dispositivo presente (_STA) con ese _HID. 0 si existe.
int acpi_dev_find(const char *hid, int nth, char *path, size_t cap);
// Objeto de texto (_SUB, _HID...) o entero (_ADR, _UID...) del dispositivo. 0 si OK.
int acpi_dev_string(const char *dev, const char *name, char *out, size_t cap);
int acpi_dev_integer(const char *dev, const char *name, uint64_t *out);
// Paquete de enteros (p. ej. FMCN, los tiempos de un bus I2C): cuantos hay, o -1.
int acpi_dev_ints(const char *dev, const char *name, uint64_t *vals, int max);
// Propiedad de _DSD: ver aml_dsd_prop().
int acpi_dev_prop(const char *dev, const char *prop, uint64_t *vals, int max);
// _DSM sin datos. Un entero sale en *val; un buffer, sus 8 primeros bytes (el
// orden de la mascara de funciones). Devuelve 1 si entero, 2 si buffer, -1 si no.
int acpi_dev_dsm(const char *dev, const uint8_t uuid[16], uint64_t rev,
                 uint64_t func, uint64_t *val);
// _PS0/_PS3 del dispositivo, si los tiene.
void acpi_dev_power(const char *dev, int on);

#endif
