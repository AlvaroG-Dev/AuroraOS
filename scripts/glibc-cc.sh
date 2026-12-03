#!/bin/bash
# scripts/glibc-cc.sh — Imprime el compilador C con el que se construye el userland
# de AuroraOS (user/glibc, tests, nvctl_test...): SIEMPRE contra la glibc 2.39 de la
# ISO (la de libs/glibc), nunca contra musl. Orden de preferencia:
#   1. $GLIBC_CC                       (a mano: "gcc --sysroot=/otro/sitio", etc.)
#   2. build/aurora-toolchain/bin/x86_64-pc-aurora-gnu-gcc
#                                       (cross propio, scripts/build-aurora-toolchain.sh)
#   3. gcc del host + --sysroot=build/aurora-sysroot
#                                       (puente: cabeceras y libc.a de glibc 2.39 de los
#                                        .deb de Ubuntu noble; funciona con el gcc de
#                                        Ubuntu/Debian/Kali, sea cual sea su glibc)
#   4. gcc nativo (dentro de AuroraOS, o host con glibc de desarrollo instalada)
# El sysroot del paso 3 se crea solo la primera vez (scripts/fetch-devtools.sh +
# scripts/mk-aurora-sysroot.sh, necesitan red). GLIBC_CC_NOFETCH=1 no baja nada.
# Uso:  CC=$(scripts/glibc-cc.sh) ;  scripts/glibc-cc.sh --info  explica la eleccion.
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SYS="$ROOT/build/aurora-sysroot"
TC="$ROOT/build/aurora-toolchain/bin/x86_64-pc-aurora-gnu-gcc"
info=0; [ "$1" = "--info" ] && info=1
say() { [ $info = 1 ] && echo "[glibc-cc] $*" >&2; return 0; }

if [ -n "$GLIBC_CC" ]; then say "GLIBC_CC=$GLIBC_CC"; echo "$GLIBC_CC"; exit 0; fi
if [ -x "$TC" ]; then say "toolchain propio $TC"; echo "$TC"; exit 0; fi
# El sysroot del puente se rehace si cambia libs/glibc (misma libc.so.6 que la ISO).
if [ ! -f "$SYS/usr/lib/x86_64-linux-gnu/libc.a" ] && [ "${GLIBC_CC_NOFETCH:-0}" != 1 ]; then
    {
        [ -f "$ROOT/build/devtools/root/usr/lib/x86_64-linux-gnu/libc.so" ] || bash "$ROOT/scripts/fetch-devtools.sh"
        bash "$ROOT/scripts/mk-aurora-sysroot.sh" "$SYS"
    } >&2 || say "no se pudo preparar el sysroot"
fi
if [ -f "$SYS/usr/lib/x86_64-linux-gnu/libc.a" ] && command -v gcc >/dev/null; then
    say "gcc del host con --sysroot=$SYS"
    echo "gcc --sysroot=$SYS"; exit 0
fi
say "sin sysroot de glibc 2.39: gcc nativo (usa la glibc de este sistema)"
echo "gcc"
