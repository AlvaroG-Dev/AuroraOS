#!/bin/bash
# Prepara la prueba de Flatpak de portal_host.py: la caja de Aurora en /opt/aurora/caja, el
# ajuste global que escribe aurora-dbus y una app GTK3 real (gtk-raro.c). Como root, en un
# equipo de pruebas. Necesita de Flathub org.gnome.Platform//46 y org.gnome.Sdk//46.
set -eu
R="$(cd "$(dirname "$0")/../.." && pwd)"; C=/opt/aurora/caja; T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
install -D "$R"/precompiled/usr/lib/aurora-gtk/modules/libaurora-theme.so $C/gtk/modules/libaurora-theme.so
install -D "$R"/precompiled/usr/libexec/aurora-portal $C/bin/aurora-portal
install -Dm644 "$R"/installer/tk/tk.tcl $C/tk/tk.tcl
[ -e /var/lib/flatpak/overrides/global ] || { mkdir -p /var/lib/flatpak/overrides
  sed -n "/<<CAJA$/,/^CAJA$/p" "$R"/installer/dbus/aurora-dbus | sed "1d;\$d;s|\$caja|$C|" > /var/lib/flatpak/overrides/global; }
cp "$R"/tests/portal/gtk-raro.c "$T"; cd "$T"
flatpak build-init app org.aurora.Prueba org.gnome.Sdk org.gnome.Platform 46
flatpak build --filesystem="$T" app sh -c "mkdir -p /app/bin; gcc -w $T/gtk-raro.c -o /app/bin/gtk-raro \$(pkg-config --cflags --libs gtk+-3.0)"
flatpak build-finish app --socket=wayland --socket=fallback-x11 --share=ipc --command=gtk-raro
flatpak build-export repo app
flatpak install --system -y --noninteractive --reinstall ./repo org.aurora.Prueba
