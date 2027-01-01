#!/bin/bash
# Compila xdg-open y aurora-portal (selector de archivos, avisos y ajustes de Aurora para las
# apps de Linux, por D-Bus) en el host contra la GLib de la distro (misma release que
# el sysroot) y lo deja en precompiled/. Necesita: libglib2.0-dev libxcb1-dev.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/precompiled/usr/libexec"
mkdir -p "$OUT"
# El portal corre también dentro de Flatpak, con la GLib de cada runtime: nada más nuevo que la 2.66.
gcc -O2 -Wall -Wextra -DGLIB_VERSION_MIN_REQUIRED=GLIB_VERSION_2_66 -DGLIB_VERSION_MAX_ALLOWED=GLIB_VERSION_2_66 -o "$OUT/aurora-portal" "$ROOT/user/aurora-portal/aurora-portal.c" \
    $(pkg-config --cflags --libs gio-unix-2.0 xcb)
gcc -O2 -Wall -Wextra -o "$ROOT/precompiled/usr/bin/xdg-open" "$ROOT/user/aurora-portal/xdg-open.c" \
    $(pkg-config --cflags --libs gio-unix-2.0)
strip "$OUT/aurora-portal" "$ROOT/precompiled/usr/bin/xdg-open"
echo "OK: $OUT/aurora-portal y /usr/bin/xdg-open"
