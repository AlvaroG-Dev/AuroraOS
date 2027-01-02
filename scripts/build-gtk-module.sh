#!/bin/bash
# Compila el modulo GTK3 y GTK2 de Aurora (cambio de tema en vivo y
# selector de archivos de Aurora) en el host contra la
# GTK3 de la distro (misma release que el sysroot) y lo deja en precompiled/.
# Necesita: libgtk-3-dev libgtk2.0-dev.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/precompiled/usr/lib/aurora-gtk/modules"
mkdir -p "$OUT"
gcc -O2 -fPIC -shared -Wall -DGLIB_VERSION_MIN_REQUIRED=GLIB_VERSION_2_66 -DGLIB_VERSION_MAX_ALLOWED=GLIB_VERSION_2_66 -o "$OUT/libaurora-theme.so" \
    "$ROOT/user/aurora-gtk-module/aurora-theme-module.c" \
    "$ROOT/user/aurora-gtk-module/aurora-filechooser.c" \
    $(pkg-config --cflags --libs gtk+-3.0)
# GTK2 mira antes en la carpeta de su version; sin esto cargaria el de GTK3.
mkdir -p "$OUT/../2.10.0/modules"
gcc -O2 -fPIC -shared -Wall -Wno-deprecated-declarations -o "$OUT/../2.10.0/modules/libaurora-theme.so" \
    "$ROOT/user/aurora-gtk-module/aurora-theme-module.c" \
    "$ROOT/user/aurora-gtk-module/aurora-filechooser.c" \
    $(pkg-config --cflags --libs gtk+-2.0 gio-2.0)
echo "OK: $OUT/libaurora-theme.so"
