#!/bin/bash
# Compila aurora-portal (selector de archivos, avisos y ajustes de Aurora para las
# apps de Linux, por D-Bus) en el host contra la GLib de la distro (misma release que
# el sysroot) y lo deja en precompiled/. Necesita: libglib2.0-dev libxcb1-dev.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/precompiled/usr/libexec"
mkdir -p "$OUT"
gcc -O2 -Wall -Wextra -o "$OUT/aurora-portal" "$ROOT/user/aurora-portal/aurora-portal.c" \
    $(pkg-config --cflags --libs gio-unix-2.0 xcb)
strip "$OUT/aurora-portal"
echo "OK: $OUT/aurora-portal"
