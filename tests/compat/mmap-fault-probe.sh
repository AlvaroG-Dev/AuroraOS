#!/bin/sh
# Mide los fallos de pagina de ficheros grandes de la raiz (USB lento). boot-test.
grep -E "MemTotal|MemFree" /proc/meminfo | sed "s/^/MFT antes /"
mmap_fault_test /usr/lib/wine/x86_64-windows/shell32.dll /usr/lib/wine/x86_64-windows/user32.dll /usr/bin/Xwayland $(ls /usr/lib/x86_64-linux-gnu/libgallium* 2>/dev/null | head -1)
grep -E "MemTotal|MemFree|MemAvail" /proc/meminfo | sed "s/^/MFT /"
grep aurora_bcache /proc/vmstat | sed 's/^/MFT /'
