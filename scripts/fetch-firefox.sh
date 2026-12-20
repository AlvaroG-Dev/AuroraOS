#!/bin/bash
# scripts/fetch-firefox.sh — Firefox (navegador web) para AuroraOS.
# Baja el tarball oficial de Mozilla (binario enlazado contra glibc >= 2.17 y
# GTK3: corre con la glibc 2.39 y el GTK3 de la ISO) y verifica su SHA-256 con
# el SHA256SUMS de Mozilla. Le anade libasound de Ubuntu 24.04 (la unica
# libreria que libxul necesita y la ISO no trae).
#
# Deja el arbol en build/firefox/root/usr/lib/firefox (+ libasound en
# usr/lib/x86_64-linux-gnu). El Makefile lo copia a la ISO con WITH_FIREFOX=1
# (por defecto) y aplica installer/firefox (envoltorio, politicas, prefs).
#
# Uso: scripts/fetch-firefox.sh [--force]     FF_VER=162.0.1 FF_LANG=es-ES
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/firefox"; TREE="$OUT/root"
FF_LANG="${FF_LANG:-es-ES}"
BASE="${FF_MIRROR:-https://ftp.mozilla.org/pub/firefox/releases}"
[ "${1:-}" = "--force" ] && rm -rf "$TREE"
mkdir -p "$OUT/dl" "$OUT/debs"
if [ -z "${FF_VER:-}" ]; then
    FF_VER=$(curl -fsSL --retry 3 "https://product-details.mozilla.org/1.0/firefox_versions.json" |
        python3 -I -c 'import json,sys; print(json.load(sys.stdin)["LATEST_FIREFOX_VERSION"])') ||
        FF_VER=$(ls "$OUT/dl" 2>/dev/null | sed -n 's/^firefox-\(.*\)\.tar\.xz$/\1/p' | tail -1)
    [ -n "$FF_VER" ] || { echo "[firefox] no se pudo saber la version (FF_VER=...)" >&2; exit 1; }
fi
STAMP="$TREE/.aurora-firefox-$FF_VER-$FF_LANG"
if [ -x "$TREE/usr/lib/firefox/firefox" ] && [ -f "$STAMP" ]; then
    echo "[firefox] ya esta ($FF_VER)"; exit 0
fi
TAR="$OUT/dl/firefox-$FF_VER-$FF_LANG.tar.xz"
if [ ! -s "$TAR" ]; then
    echo "[firefox] bajando Firefox $FF_VER ($FF_LANG, ~95 MB)..."
    curl -fL --retry 4 -o "$TAR.part" "$BASE/$FF_VER/linux-x86_64/$FF_LANG/firefox-$FF_VER.tar.xz"
    mv "$TAR.part" "$TAR"
fi
SUMS="$OUT/dl/SHA256SUMS-$FF_VER"
[ -s "$SUMS" ] || curl -fsSL --retry 4 -o "$SUMS" "$BASE/$FF_VER/SHA256SUMS"
want=$(awk -v f="linux-x86_64/$FF_LANG/firefox-$FF_VER.tar.xz" '$2==f {print $1}' "$SUMS")
got=$(sha256sum "$TAR" | cut -d' ' -f1)
[ -n "$want" ] && [ "$want" = "$got" ] || { echo "[firefox] SHA-256 no coincide ($got)" >&2; rm -f "$TAR"; exit 1; }
rm -rf "$TREE"; mkdir -p "$TREE/usr/lib"
tar -xJf "$TAR" -C "$TREE/usr/lib"   # -> usr/lib/firefox
rm -f "$TREE"/usr/lib/firefox/{crashreporter,pingsender,*.sig} "$TREE"/usr/lib/firefox/crashreporter.ini
# libasound (Ubuntu 24.04, misma glibc que la ISO)
python3 -I "$ROOT/scripts/ubuntu-fetch-debs.py" "$OUT/debs" '^(libc6|libgcc-s1|libstdc\+\+6)$' libasound2t64 libasound2-data
for d in "$OUT"/debs/libasound2*.deb; do dpkg-deb -x "$d" "$TREE"; done
rm -rf "$TREE/usr/share/doc" "$TREE/usr/share/lintian"
touch "$STAMP"
echo "[firefox] listo: Firefox $FF_VER en $TREE ($(du -sh "$TREE" | cut -f1))"
