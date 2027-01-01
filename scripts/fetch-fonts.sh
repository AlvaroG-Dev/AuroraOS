#!/bin/bash
# Fuentes, fontconfig y locale C.UTF-8 para las apps Wayland (foot, GTK...).
# /etc es un tmpfs en Aurora, asi que el fonts.conf vive en /usr/share/fontconfig
# e init lo enlaza en /etc/fonts/fonts.conf (ver user/glibc/apps/init).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEBS="$ROOT/build/wayland_stage/debs"
TMP="$ROOT/build/wayland_stage/fonts"
DST="$ROOT/precompiled/usr/share/fonts/truetype/dejavu"
mkdir -p "$DEBS" "$TMP" "$DST" "$ROOT/precompiled/usr/share/fontconfig"
cd "$DEBS"
ls fonts-dejavu-mono_*.deb >/dev/null 2>&1 || apt-get download fonts-dejavu-mono >/dev/null
dpkg -x fonts-dejavu-mono_*.deb "$TMP"
cp -f "$TMP"/usr/share/fonts/truetype/dejavu/*.ttf "$DST/"

# Tipografia de Aurora: Inter para la interfaz y JetBrains Mono para el texto
# monoespaciado (las mismas familias que usa el compositor). DejaVu queda como
# respaldo de glifos. Ambas son OFL.
cd "$DEBS"
ls fonts-inter_*.deb >/dev/null 2>&1 || apt-get download fonts-inter >/dev/null
ls fonts-jetbrains-mono_*.deb >/dev/null 2>&1 || apt-get download fonts-jetbrains-mono >/dev/null
rm -rf "$TMP/inter" "$TMP/jbm" && mkdir -p "$TMP/inter" "$TMP/jbm"
dpkg -x fonts-inter_*.deb "$TMP/inter"
dpkg -x fonts-jetbrains-mono_*.deb "$TMP/jbm"
INT="$ROOT/precompiled/usr/share/fonts/opentype/inter"
JBM="$ROOT/precompiled/usr/share/fonts/truetype/jetbrains-mono"
mkdir -p "$INT" "$JBM"
for w in Regular Medium SemiBold Bold Italic BoldItalic; do
    cp -f "$TMP/inter/usr/share/fonts/opentype/inter/Inter-$w.otf" "$INT/"
done
for w in Regular Bold Italic BoldItalic; do
    cp -f "$TMP/jbm/usr/share/fonts/truetype/jetbrains-mono/JetBrainsMono-$w.ttf" "$JBM/"
done
cp -f "$TMP/inter/usr/share/doc/fonts-inter/copyright" "$INT/COPYRIGHT" 2>/dev/null || true
cp -f "$TMP/jbm/usr/share/doc/fonts-jetbrains-mono/copyright" "$JBM/COPYRIGHT" 2>/dev/null || true

cat > "$ROOT/precompiled/usr/share/fontconfig/fonts.conf" <<'XML'
<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "fonts.dtd">
<fontconfig>
  <dir>/usr/share/fonts</dir>
  <!-- La primera en la que se pueda escribir; las demas solo se leen. Con solo /tmp se
       volvian a examinar todas las fuentes en cada arranque, y en cada programa si la
       carpeta la habia creado otro usuario. -->
  <cachedir>/var/cache/fontconfig</cachedir>
  <cachedir prefix="xdg">fontconfig</cachedir>
  <cachedir>/tmp/fontconfig-cache</cachedir>
  <alias><family>sans-serif</family><prefer><family>Inter</family><family>DejaVu Sans</family></prefer></alias>
  <alias><family>system-ui</family><prefer><family>Inter</family><family>DejaVu Sans</family></prefer></alias>
  <alias><family>monospace</family><prefer><family>JetBrains Mono</family><family>DejaVu Sans Mono</family></prefer></alias>
  <alias><family>serif</family><prefer><family>DejaVu Serif</family></prefer></alias>
</fontconfig>
XML
echo "OK: fuentes Inter + JetBrains Mono + DejaVu (respaldo) + fonts.conf"

# Locale C.UTF-8 (foot y otras apps exigen un locale UTF-8; en Ubuntu son ficheros
# de libc-bin bajo /usr/lib/locale/C.utf8).
cd "$DEBS"
ls libc-bin_*.deb >/dev/null 2>&1 || apt-get download libc-bin >/dev/null
rm -rf "$TMP/libc-bin" && mkdir -p "$TMP/libc-bin"
dpkg -x libc-bin_*.deb "$TMP/libc-bin"
mkdir -p "$ROOT/precompiled/usr/lib/locale"
rm -rf "$ROOT/precompiled/usr/lib/locale/C.utf8"
cp -r "$TMP/libc-bin/usr/lib/locale/C.utf8" "$ROOT/precompiled/usr/lib/locale/C.utf8"
echo "OK: locale C.utf8"

# Locales UTF-8 de los idiomas habituales (de locales-all, mismo glibc 2.39). Sin
# ellos, setlocale("en_GB.UTF-8") falla y hay programas que no arrancan (Bambu Studio
# pide en_GB). El resto de idiomas: `sudo apt install locales-all` (233 MB).
AURORA_LOCALES="en_US en_GB es_ES es_MX es_AR ca_ES eu_ES gl_ES fr_FR de_DE it_IT
  pt_PT pt_BR nl_NL sv_SE cs_CZ pl_PL hu_HU ru_RU uk_UA tr_TR ja_JP ko_KR zh_CN zh_TW"
ls locales-all_*.deb >/dev/null 2>&1 || apt-get download locales-all >/dev/null
rm -rf "$TMP/locales-all" && mkdir -p "$TMP/locales-all"
dpkg -x locales-all_*.deb "$TMP/locales-all"
# C.utf8 no viene en el paquete y muchos enlaces apuntan a él.
cp -r "$ROOT/precompiled/usr/lib/locale/C.utf8" "$TMP/locales-all/usr/lib/locale/"
# En el paquete casi todo son enlaces a otros idiomas (también a los que no se
# incluyen): se copia el contenido y los ficheros repetidos vuelven a enlazarse.
for l in $AURORA_LOCALES; do
  rm -rf "$ROOT/precompiled/usr/lib/locale/$l.utf8"
  cp -rL "$TMP/locales-all/usr/lib/locale/$l.utf8" "$ROOT/precompiled/usr/lib/locale/"
done
(
  cd "$ROOT/precompiled/usr/lib/locale"
  declare -A visto
  while IFS= read -r f; do
    h=$(md5sum < "$f")
    if [ -z "${visto[$h]:-}" ]; then visto[$h]=$f
    elif [[ $f != C.utf8/* ]]; then ln -sfr "${visto[$h]}" "$f"; fi
  done < <(find C.utf8 -type f | sort; find *_*.utf8 -type f | sort)
)
echo "OK: locales UTF-8 ($(echo $AURORA_LOCALES | wc -w) idiomas)"
