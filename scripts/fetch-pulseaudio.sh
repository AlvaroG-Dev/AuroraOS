#!/bin/bash
# scripts/fetch-pulseaudio.sh — servidor de sonido PulseAudio 16.1 y utilidades de ALSA
# (aplay, amixer, alsamixer, speaker-test) de Ubuntu 24.04 (misma glibc que la ISO).
# Hace falta porque el Firefox oficial solo saca sonido por PulseAudio: sin
# servidor es mudo aunque /dev/snd funcione. El servidor lo arranca libpulse la
# primera vez que un programa pide sonido (autospawn), con installer/pulse/.
#
# Deja el arbol en build/pulse/root. Uso: scripts/fetch-pulseaudio.sh [--force]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/pulse"; TREE="$OUT/root"; STAMP="$TREE/.aurora-pulse-1"
[ "${1:-}" = "--force" ] && rm -rf "$TREE"
[ -f "$STAMP" ] && { echo "[pulse] ya esta"; exit 0; }
mkdir -p "$OUT/debs"
# Solo estos paquetes: el cierre completo de dependencias arrastra GStreamer, FFmpeg, GTK...
OK='pulseaudio|pulseaudio-utils|alsa-utils|libpulse0|libasound2t64|libasound2-data|libatopology2t64|libasyncns0|libasound2-plugins|libltdl7|libtdb1|libsoxr0|libspeexdsp1|libsamplerate0|liborc-0.4-0t64|libfftw3-single3|libgomp1|libcap2|libwrap0|libsndfile1|libflac12t64|libogg0|libvorbis0a|libvorbisenc2|libopus0|libmpg123-0t64|libmp3lame0|libdbus-1-3|libsystemd0|libapparmor1|libx11-xcb1|libice6|libsm6|libxtst6|libncursesw6|libtinfo6'
python3 -I "$ROOT/scripts/ubuntu-fetch-debs.py" "$OUT/debs" "^(?!($OK)\$)" pulseaudio pulseaudio-utils alsa-utils libasound2-plugins
rm -rf "$TREE"; mkdir -p "$TREE"
for d in "$OUT"/debs/*.deb; do dpkg-deb -x "$d" "$TREE"; done
# Noble instala libasyncns y pocas mas en /lib (enlace a usr/lib): se unifica.
if [ -d "$TREE/lib" ] && [ ! -L "$TREE/lib" ]; then mkdir -p "$TREE/usr/lib"; cp -a "$TREE/lib/." "$TREE/usr/lib/"; rm -rf "$TREE/lib"; fi
rm -rf "$TREE"/usr/share/{doc,man,lintian,bash-completion,zsh,locale,apport} "$TREE"/usr/lib/systemd "$TREE"/etc/{init.d,X11,xdg}
# De libasound2-plugins solo el puente a PulseAudio (el resto pide FFmpeg y JACK).
find "$TREE"/usr/lib -path '*alsa-lib/*' -name '*.so' ! -name '*_pulse.so' -delete
rm -f "$TREE"/usr/lib/pulse-*/modules/module-{snap-policy,echo-cancel}.so "$TREE"/usr/lib/pulse-*/modules/libwebrtc-util.so
rm -rf "$TREE"/etc/alsa/conf.d/* "$TREE"/etc/pulse/*
[ -x "$TREE/usr/bin/pulseaudio" ] || { echo "[pulse] falta pulseaudio" >&2; exit 1; }
touch "$STAMP"
echo "[pulse] listo en $TREE ($(du -sh "$TREE" | cut -f1))"
