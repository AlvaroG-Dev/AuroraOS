#!/bin/sh
# Rasteriza los iconos de la interfaz (Adwaita/Aurora) a PNG en
# assets/system/icons/ui/, que acaban en el initrd (/system/icons/ui/).
# Las apps nativas (glibc, sin librsvg) los cargan con user/lib/aurora_icons.h.
#   color/*.png : iconos a todo color (128 px)
#   sim/*.png   : simbolicos; solo se usa el canal alfa y la app los tine (64 px)
# Uso: tools/gen_ui_icons.sh   (necesita rsvg-convert y sysroot/usr/share/icons)
set -e
cd "$(dirname "$0")/.."
I=sysroot/usr/share/icons
OUT=assets/system/icons/ui
mkdir -p "$OUT"
conv() { # tamaño origen salida
  rsvg-convert -w "$1" -h "$1" "$2" -o "$OUT/$3.png"
}
S=$I/Adwaita/symbolic
conv 128 $I/Aurora/scalable/places/folder.svg folder
# La hoja casi blanca no se veía sobre fondo claro: papel azulado con filete.
sed 's/fill="#F2F2F7"/fill="#EDF2F7" stroke="#9DB0C3" stroke-width="1.6"/;s/#C7C7CC/#B3C2D1/;s/#8E8E93/#7F93A8/' \
  $I/Aurora/scalable/mimetypes/text-x-generic.svg > /tmp/aurora-file.svg
conv 128 /tmp/aurora-file.svg file
conv 128 $I/Adwaita/scalable/mimetypes/package-x-generic.svg package
conv 128 $I/Adwaita/scalable/mimetypes/video-x-generic.svg video
conv 128 $I/Adwaita/scalable/mimetypes/image-x-generic.svg image
conv 128 $I/Adwaita/scalable/mimetypes/audio-x-generic.svg audio
conv 128 $I/Aurora/scalable/apps/application-x-executable.svg exec
conv 128 $I/Aurora/scalable/apps/application-default-icon.svg app
for p in places/user-home places/folder places/user-trash places/folder-download \
         devices/drive-harddisk devices/drive-harddisk-system devices/computer \
         devices/drive-removable-media devices/media-optical \
         emblems/emblem-system categories/applications-system \
         actions/document-new actions/document-open actions/document-save \
         actions/document-save-as actions/folder-new actions/document-edit \
         actions/edit-delete actions/go-previous actions/go-next actions/go-up \
         actions/view-refresh actions/edit-find actions/view-list actions/view-grid \
         actions/object-select ui/pan-end ui/pan-up ui/pan-down \
         status/dialog-error status/dialog-warning status/dialog-information \
         status/dialog-question status/power-profile-performance mimetypes/application-x-executable ui/window-close actions/process-stop actions/help-about; do
  n=$(basename $p)
  conv 64 $S/$p-symbolic.svg "sim-$n"
done
# Extra: se busca el simbólico por nombre en cualquier carpeta del tema.
for n in preferences-desktop-appearance preferences-desktop-wallpaper video-display \
         preferences-desktop-display network-wired network-wireless-signal-excellent \
         bluetooth-active network-workgroup image-x-generic list-add list-remove \
         zoom-in zoom-out zoom-fit-best go-previous go-next avatar-default system-users \
         object-rotate-right object-rotate-left format-text-bold format-justify-left \
         edit-undo edit-redo edit-copy edit-cut edit-paste media-eject edit-clear open-menu view-more \
         media-playback-start media-playback-pause view-fullscreen applications-games \
         applications-graphics applications-multimedia applications-engineering \
         applications-utilities x-office-document emoji-objects dialog-password \
         audio-volume-high display-brightness battery-full preferences-system-time \
         input-keyboard system-lock-screen system-shutdown system-reboot weather-clear-night \
         weather-clear audio-input-microphone utilities-terminal web-browser software-update-available \
         tab-new user-info security-high focus-top-bar edit-select-all focus-windows drive-multidisk; do
  f=$(ls $S/*/$n-symbolic.svg 2>/dev/null | head -1)
  [ -n "$f" ] && conv 64 "$f" "sim-$n"
done
# El focus-top-bar de Adwaita es una ventana cortada por abajo: parecía un icono roto.
conv 64 tools/ui-icon-barra-superior.svg sim-top-bar
cp assets/brand/aurora-emblem-128.png "$OUT/aurora.png"
ls "$OUT" | wc -l
