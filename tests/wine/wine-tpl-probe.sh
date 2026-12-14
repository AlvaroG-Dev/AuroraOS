#!/bin/sh
# Plantilla del prefijo copiada a /data (ext2 en el USB, como en el Portege).
PROBE_HOME=${PROBE_HOME:-/data} WINE_FRESH=1 WAIT_DESKTOP=60 WAIT_APP=${WAIT_APP:-600} sh /usr/bin/wine-dock-probe.sh
echo "== BCACHE"; dmesg 2>/dev/null | grep -a "BCACHE\|EXT2" | tail -20
ls -la /data/.wine/drive_c/windows/system32/notepad.exe; du -sh /data/.wine
