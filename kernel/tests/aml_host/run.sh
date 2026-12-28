#!/bin/sh
# Prueba en el anfitrión del intérprete AML (campos, EC, Index, batería).
# Necesita iasl y gcc. Uso: sh kernel/tests/aml_host/run.sh
set -e
H=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d)
cp "$H/dsdt.asl" "$H/main.c" "$H/../../acpi_aml.c" "$H/../../acpi_aml.h" "$T/"
(cd "$T" && iasl -p dsdt dsdt.asl >/dev/null)
gcc -g -O0 -fsanitize=address,undefined -w -iquote "$H/stub" \
    "$T/acpi_aml.c" "$T/main.c" -o "$T/t"
(cd "$T" && ASAN_OPTIONS=detect_leaks=0 ./t)

# Recursos y propiedades de un dispositivo (amplificador I2C)
cp "$H/amp.asl" "$H/amp.c" "$H/../../acpi_crs.c" "$H/../../acpi_crs.h" "$T/"
(cd "$T" && iasl -p amp amp.asl >/dev/null)
gcc -g -O0 -fsanitize=address,undefined -w -iquote "$H/stub" \
    "$T/acpi_aml.c" "$T/acpi_crs.c" "$T/amp.c" -o "$T/a"
(cd "$T" && ASAN_OPTIONS=detect_leaks=0 ./a)
