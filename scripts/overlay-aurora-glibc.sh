#!/bin/bash
# scripts/overlay-aurora-glibc.sh <sysroot> — OWN_LIBC=1: sustituye en el sysroot de la ISO
# las bibliotecas de glibc de libs/glibc (Ubuntu) por las construidas con el toolchain
# propio (scripts/build-aurora-glibc.sh). Solo toca ficheros que ya existen en libs/glibc.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SYS=${1:?sysroot}; NEW="$ROOT/build/aurora-glibc/root"
if [ ! -e "$NEW/lib64/ld-linux-x86-64.so.2" ]; then
    echo "[own-libc] primera vez: construyendo cross + glibc propios (~40 min; OWN_LIBC=0 para omitirlo)" >&2
    [ -x "$ROOT/build/aurora-toolchain/bin/x86_64-pc-aurora-gnu-gcc" ] || bash "$ROOT/scripts/build-aurora-toolchain.sh" >&2
    bash "$ROOT/scripts/build-aurora-glibc.sh" >&2
fi
n=0
for d in lib/x86_64-linux-gnu lib64; do
    for f in "$ROOT/libs/glibc/$d"/*; do
        b=$(basename "$f"); [ -f "$f" ] || continue
        src=""
        for c in "$NEW/$d/$b" "$NEW/lib/x86_64-linux-gnu/$b" "$NEW/lib64/$b"; do [ -f "$c" ] && { src=$c; break; }; done
        [ -n "$src" ] || continue
        for dst in "$SYS/$d" "$SYS/usr/$d"; do
            [ -d "$dst" ] || continue
            cp -f "$src" "$dst/$b" && n=$((n+1))
            # Sin simbolos de depuracion: la libc sin strip pesa 5x (11 MB vs 2 MB) y llena RAM/heap del kernel.
            case "$b" in *.so|*.so.*) "${STRIP:-strip}" --strip-unneeded "$dst/$b" 2>/dev/null || true ;; esac
        done
    done
done
echo "[own-libc] $n ficheros de glibc propia copiados a $SYS"
