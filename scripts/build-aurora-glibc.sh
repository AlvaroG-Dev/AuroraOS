#!/bin/bash
# scripts/build-aurora-glibc.sh — T2 de docs/Plan_Toolchain_glibc.md: construye glibc 2.39
# DESDE FUENTES con el cross propio (build/aurora-toolchain), con la misma disposicion que
# la glibc de Ubuntu 24.04 (/lib/x86_64-linux-gnu, /lib64/ld-linux-x86-64.so.2,
# /etc/ld.so.cache), para que los binarios de Ubuntu sigan funcionando sin recompilar.
# Resultado en build/aurora-glibc/root (DESTDIR). Despues compara los simbolos versionados
# de libc.so.6 con la de libs/glibc: si falta alguno, sale con error (ABI roto).
# Uso: scripts/build-aurora-glibc.sh [-jN]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
JOBS=${1:--j$(nproc)}
V=2.39
W="$ROOT/build/aurora-glibc"; DEST="$W/root"
TC="$ROOT/build/aurora-toolchain"; SYS="$ROOT/build/aurora-sysroot"
CC="$TC/bin/x86_64-pc-aurora-gnu-gcc"
[ -x "$CC" ] || { echo "falta el cross: scripts/build-aurora-toolchain.sh" >&2; exit 1; }
mkdir -p "$W/src" "$W/build"; cd "$W/src"
[ -f glibc-$V.tar.xz ] || curl -fsSLO https://ftp.gnu.org/gnu/glibc/glibc-$V.tar.xz
[ -d glibc-$V ] || tar xf glibc-$V.tar.xz
cd "$W/build"
if [ ! -f Makefile ]; then
    # Cabeceras de Linux: las del sysroot (linux-libc-dev de Ubuntu noble).
    CC="$CC" "$W/src/glibc-$V/configure" --prefix=/usr --host=x86_64-linux-gnu --build=x86_64-linux-gnu \
        --libdir=/usr/lib/x86_64-linux-gnu --libexecdir=/usr/lib/x86_64-linux-gnu \
        --with-headers="$SYS/usr/include" --enable-kernel=4.4 --enable-multi-arch \
        --enable-stack-protector=strong --enable-cet --enable-bind-now --disable-werror \
        --disable-crypt --disable-systemtap --disable-nscd --without-selinux --without-gd \
        --with-pkgversion="AuroraOS"
fi
make $JOBS
rm -rf "$DEST"; make install DESTDIR="$DEST" install_root="$DEST"
# Comprobacion de ABI: todo simbolo versionado exportado por la libc de la ISO debe existir.
ref="$ROOT/libs/glibc/lib/x86_64-linux-gnu/libc.so.6"
new=$(find "$DEST" -name 'libc.so.6' | head -1)
syms() { readelf --dyn-syms -W "$1" | awk '$7!="UND" && $8 ~ /@/ {print $8}' | sort -u; }
syms "$ref" > "$W/abi-ref.txt"; syms "$new" > "$W/abi-new.txt"
missing=$(comm -23 "$W/abi-ref.txt" "$W/abi-new.txt" | wc -l)
echo "[glibc] simbolos versionados que faltan respecto a libs/glibc: $missing (ver $W/abi-*.txt)"
[ "$missing" -eq 0 ] || exit 1
echo "[glibc] listo: $DEST"
