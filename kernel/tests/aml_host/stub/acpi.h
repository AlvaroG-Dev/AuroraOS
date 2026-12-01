#pragma once
#include <stdint.h>
const uint8_t *acpi_get_dsdt(void);
int acpi_get_ssdt_count(void);
const uint8_t *acpi_get_ssdt(int i);
