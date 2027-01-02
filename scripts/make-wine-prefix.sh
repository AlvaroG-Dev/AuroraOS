#!/bin/bash
# Plantilla del prefijo de Wine (/usr/share/aurora/wine/prefix).
#
# Crear el prefijo en el equipo (wineboot -i) tarda unos 3 minutos desde un
# pendrive, y cada imagen nueva borra /data. Aqui se crea una vez en el host con
# el mismo Wine del sysroot (ya parcheado por patch-wine.py) y aurora-wine solo
# lo copia. Las DLL de system32/syswow64 que son copia exacta de las de
# /usr/lib/wine se guardan como enlaces simbolicos (322 de 336 MiB).
#
# Uso: scripts/make-wine-prefix.sh <sysroot>. Si el host no puede ejecutar Wine
# no falla: sin plantilla, aurora-wine crea el prefijo como antes.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SYS="$(cd "${1:-$ROOT/sysroot}" && pwd)"
OUT="$SYS/usr/share/aurora/wine/prefix"
CACHE="$ROOT/build/wine-prefix"
WINE="$SYS/usr/bin/wine"
[ -x "$WINE" ] || exit 0

stamp="$("$WINE" --version 2>/dev/null) $(md5sum "$SYS/usr/share/wine/wine.inf" \
    "$SYS/usr/lib/wine/x86_64-unix/ntdll.so" "$SYS/usr/lib/wine/x86_64-windows/user32.dll" \
    "$SYS/usr/lib/wine/x86_64-windows/"{comdlg32,shell32,aurorafd}.dll \
    "$ROOT/scripts/make-wine-prefix.sh" 2>/dev/null | cut -c1-32 | tr '\n' ' ')"

completo() {
    ls -d "$1"/drive_c/windows/winsxs/amd64_microsoft.windows.common-controls_*/comctl32.dll >/dev/null 2>&1 &&
        [ -e "$1/drive_c/windows/system32/comdlg32.dll" ] && [ -f "$1/system.reg" ]
}

if [ "$(cat "$CACHE/.aurora-stamp" 2>/dev/null)" != "$stamp" ] || ! completo "$CACHE"; then
    echo "[wine-prefix] creando la plantilla del prefijo (wineboot -i en el host)..."
    tmp="$CACHE.tmp"
    rm -rf "$tmp"
    mkdir -p "$tmp"
    export WINEPREFIX="$tmp" WINEDEBUG=-all USER=root LOGNAME=root HOME="$ROOT/build" \
        DISPLAY= WAYLAND_DISPLAY= WINEDLLOVERRIDES="mscoree,mshtml="
    if ! timeout 900 "$SYS/usr/bin/wineboot" -i >"$ROOT/build/wine-prefix.log" 2>&1; then
        echo "[wine-prefix] wineboot fallo (ver build/wine-prefix.log); sin plantilla"
        "$SYS/usr/bin/wineserver" -k 2>/dev/null
        rm -rf "$tmp"
        rm -rf "$OUT"
        exit 0
    fi
    timeout 120 "$SYS/usr/bin/wineserver" -w 2>/dev/null || "$SYS/usr/bin/wineserver" -k 2>/dev/null
    if ! completo "$tmp"; then
        echo "[wine-prefix] prefijo incompleto; sin plantilla"
        rm -rf "$tmp" "$OUT"
        exit 0
    fi
    # Copias exactas de las DLL de Wine -> enlaces a /usr/lib/wine.
    python3 -I - "$tmp" "$SYS" <<'EOF'
import filecmp, os, sys
pfx, sysroot = sys.argv[1], sys.argv[2]
n = saved = 0
for sub, arch in (("system32", "x86_64-windows"), ("syswow64", "i386-windows")):
    base = os.path.join(pfx, "drive_c/windows", sub)
    for root, _, files in os.walk(base):
        if root != base:
            continue  # solo el primer nivel (drivers/, wbem/... se copian tal cual)
        for f in files:
            p = os.path.join(root, f)
            if os.path.islink(p):
                continue
            src = os.path.join(sysroot, "usr/lib/wine", arch, f)
            if os.path.isfile(src) and filecmp.cmp(p, src, shallow=False):
                saved += os.path.getsize(p)
                os.unlink(p)
                os.symlink("/usr/lib/wine/%s/%s" % (arch, f), p)
                n += 1
print("[wine-prefix] %d DLL enlazadas (%d MiB menos)" % (n, saved >> 20))
EOF
    # Fechas y nombre de la maquina que compila fuera: el mismo Wine da siempre la misma plantilla y
    # aurora-update no la reenvia en cada version.
    h=$(hostname | tr 'a-z' 'A-Z' | cut -c1-15)
    sed -i -E -e 's/^(\[.*\]) [0-9]+$/\1 1767225600/' -e 's/^#time=[0-9a-f]+$/#time=1dc7ab2f2b20000/' \
        -e 's/^("MachineGuid"=).*/\1"a0707a05-0000-4000-8000-000000000001"/' \
        -e 's/^("InstallDate"=dword:).*/\16955b900/' -e "s/=\"$h\"\$/=\"AURORA\"/I" \
        "$tmp"/system.reg "$tmp"/user.reg "$tmp"/userdef.reg
    # aurora-wine lo cambia por la fecha de wine.inf del equipo al copiar la plantilla.
    echo 1767225600 >"$tmp/.update-timestamp"
    echo "$stamp" >"$tmp/.aurora-stamp"
    rm -rf "$CACHE"
    mv "$tmp" "$CACHE"
fi
rm -rf "$OUT"
mkdir -p "$(dirname "$OUT")"
cp -a "$CACHE" "$OUT"
rm -f "$OUT/.aurora-stamp"
echo "[wine-prefix] plantilla en /usr/share/aurora/wine/prefix ($(du -sh "$OUT" | cut -f1))"
