#!/bin/bash
# scripts/fetch-portal.sh — lo que hace falta para que las apps de Linux pidan cosas al
# escritorio de Aurora (selector de archivos, abrir con, avisos, claro/oscuro): el bus
# D-Bus, xdg-desktop-portal y los plugins de Qt que hablan con él. Todo de Ubuntu 24.04
# (misma glibc que la ISO). Quien contesta es aurora-portal (user/aurora-portal).
#
# Deja el arbol en build/portal/root. Uso: scripts/fetch-portal.sh [--force]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/portal"; TREE="$OUT/root"; STAMP="$TREE/.aurora-portal-2"
[ "${1:-}" = "--force" ] && rm -rf "$TREE"
[ -f "$STAMP" ] && { echo "[portal] ya esta"; exit 0; }
mkdir -p "$OUT/debs"
# Solo estos paquetes: el resto de dependencias ya va en la ISO.
OK='dbus|dbus-bin|dbus-daemon|dbus-session-bus-common|dbus-system-bus-common|libdbus-1-3|libapparmor1|libaudit1|libcap-ng0|libselinux1|libpcre2-8-0|libexpat1|libsystemd0|liblz4-1|liblzma5|libgcrypt20|libgpg-error0|libzstd1|libcap2|xdg-desktop-portal|libfuse3-3|fuse3|bubblewrap|libjson-glib-1.0-0|libjson-glib-1.0-common|libpipewire-0.3-0t64|libspa-0.2-modules|qt5-xdgdesktopportal-platformtheme|qt6-xdgdesktopportal-platformtheme|libnotify4'
python3 -I "$ROOT/scripts/ubuntu-fetch-debs.py" "$OUT/debs" "^(?!($OK)\$)" dbus libnotify4 xdg-desktop-portal \
    qt5-xdgdesktopportal-platformtheme qt6-xdgdesktopportal-platformtheme
rm -rf "$TREE"; mkdir -p "$TREE"
for d in "$OUT"/debs/*.deb; do dpkg-deb -x "$d" "$TREE"; done
for top in lib bin sbin; do # noble deja algunas en /lib y /bin: todo a /usr
  if [ -d "$TREE/$top" ] && [ ! -L "$TREE/$top" ]; then mkdir -p "$TREE/usr/$top"; cp -a "$TREE/$top/." "$TREE/usr/$top/"; rm -rf "$TREE/$top"; fi
done
rm -rf "$TREE"/usr/share/{doc,doc-base,man,lintian,bash-completion,zsh,locale,bug,initramfs-tools} "$TREE"/usr/lib/{systemd,sysusers.d,tmpfiles.d,udev} \
       "$TREE"/etc/{init.d,default,X11,xdg,apparmor.d} "$TREE"/usr/share/initramfs-tools
# Sin systemd: que la activacion por D-Bus arranque el programa directamente.
sed -i '/^SystemdService=/d' "$TREE"/usr/share/dbus-1/services/*.service
for f in usr/bin/dbus-daemon usr/bin/dbus-send usr/libexec/xdg-desktop-portal usr/share/dbus-1/session.conf usr/share/dbus-1/system.conf \
         usr/lib/x86_64-linux-gnu/qt5/plugins/platformthemes/libqxdgdesktopportal.so; do
  [ -e "$TREE/$f" ] || { echo "[portal] falta $f" >&2; exit 1; }
done
touch "$STAMP"
echo "[portal] listo en $TREE ($(du -sh "$TREE" | cut -f1))"
