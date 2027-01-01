#!/bin/bash
# Compila aurorafd.dll (selector de archivos de Aurora para los programas de Windows, 32 y 64
# bits) y la deja en installer/wine/lib/. Necesita: gcc-mingw-w64 g++-mingw-w64.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; SRC="$ROOT/user/aurora-wine"
for a in x86_64:aurorafd.def i386:aurorafd32.def; do
    arch=${a%%:*}; def=${a#*:}; cc=${arch/i386/i686}-w64-mingw32-g++
    out="$ROOT/installer/wine/lib/$arch-windows"; mkdir -p "$out"
    "$cc" -O2 -Wall -Wno-cast-function-type -Wno-unused-function -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-stack-protector \
        -mno-stack-arg-probe -shared -nostdlib -Wl,--file-alignment=4096,--no-insert-timestamp,--enable-stdcall-fixup -s \
        -Wl,-e,$([ "$arch" = i386 ] && echo _DllMainCRTStartup@12 || echo DllMainCRTStartup) \
        -o "$out/aurorafd.dll" "$SRC/aurorafd.cpp" "$SRC/$def" -lshell32 -lole32 -luuid -luser32 -lws2_32 -lkernel32 -lmsvcrt -lgcc
    # Marca de DLL propia de Wine (lo que hace winebuild --builtin): se carga de /usr/lib/wine.
    python3 -I - "$out/aurorafd.dll" <<'PY'
import sys
p = sys.argv[1]; b = bytearray(open(p, 'rb').read())
assert int.from_bytes(b[0x3c:0x40], 'little') >= 0x60
b[0x40:0x60] = b'Wine builtin DLL'.ljust(32, b'\0')
open(p, 'wb').write(b)
PY
    echo "OK: $out/aurorafd.dll"
done
