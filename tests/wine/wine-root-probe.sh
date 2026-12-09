#!/bin/sh
# Con la raiz en el medio (root.img ext2 de solo lectura): ¿arranca Wine por
# aurora-wine como en el PC? Uso (boot-test).
mkdir -p /tmp/rp; cd /tmp/rp
echo "ROOTP pwd=$(pwd) pwdP=$(pwd -P) cwd=$(readlink /proc/self/cwd)"
echo "ROOTP mounts:"; sed 's/^/ROOTP m: /' /proc/mounts
export WINEPREFIX=/tmp/rp/.wine AURORA_WINE_LOG=/tmp/rp/aw.log
timeout 1500 aurora-wine --setup > /tmp/rp/setup.out 2>&1
echo "ROOTP setup rc=$?"
sed 's/^/ROOTP s: /' /tmp/rp/setup.out | head -20
ls -la $WINEPREFIX $WINEPREFIX/dosdevices 2>&1 | sed 's/^/ROOTP l: /' | head -20
ls $WINEPREFIX/drive_c/windows/system32 2>/dev/null | wc -l | sed 's/^/ROOTP sys32 n=/'
WINEDEBUG=err+all,warn+module,trace+loaddll timeout 600 aurora-wine cmd /c echo HOLA-WINE > /tmp/rp/out 2>&1
echo "ROOTP cmd rc=$?"
grep -v "^trace:loaddll.*builtin" /tmp/rp/out | sed 's/^/ROOTP w: /' | head -40
sed 's/^/ROOTP a: /' /tmp/rp/aw.log | tail -40
echo "ROOTP-DONE"
