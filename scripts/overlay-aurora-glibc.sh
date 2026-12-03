#!/bin/bash
# scripts/overlay-aurora-glibc.sh <sysroot> — OWN_LIBC=1: sustituye en el sysroot de la ISO
# las bibliotecas de glibc de libs/glibc (Ubuntu) por las construidas con el toolchain
# propio (scripts/build-aurora-glibc.sh). Solo toca ficheros que ya existen en libs/glibc.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SYS=${1:?sysroot}; NEW="$ROOT/build/aurora-glibc/root"
[ -e "$NEW/lib64/ld-linux-x86-64.so.2" ] || { echo "[own-libc] falta $NEW: make toolchain-glibc" >&2; exit 1; }
n=0
for d in lib/x86_64-linux-gnu lib64; do
    for f in "$ROOT/libs/glibc/$d"/*; do
        b=$(basename "$f"); [ -f "$f" ] || continue
        src=""
        for c in "$NEW/$d/$b" "$NEW/lib/x86_64-linux-gnu/$b" "$NEW/lib64/$b"; do [ -f "$c" ] && { src=$c; break; }; done
        [ -n "$src" ] || continue
        for dst in "$SYS/$d" "$SYS/usr/$d"; do [ -d "$dst" ] && cp -f "$src" "$dst/$b" && n=$((n+1)); done
    done
done
echo "[own-libc] $n ficheros de glibc propia copiados a $SYS"
