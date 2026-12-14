#!/bin/sh
# Por que el primer proceso de wineboot no carga kernel32.dll (c0000135) con
# la raiz en el medio. Resume errores de Wine. Uso (boot-test): wine-k32-probe [dir]
P=${1:-/tmp/kp}; mkdir -p $P; cd $P
export WINEPREFIX=$P/.wine AURORA_WINE_LOG=$P/aw.log
export WINEDEBUG=${WD:-err+all,warn+all,+loaddll,+setupapi}
timeout 2400 aurora-wine --setup > $P/setup.out 2>&1
echo "K32P setup rc=$?"
grep -c . $P/aw.log | sed 's/^/K32P lineas=/'
grep -a "err:\|warn:" $P/aw.log | grep -v "fixme\|nodrv" | sed "s/^[0-9a-f]*:[0-9a-f]*://" | sort | uniq -c | sort -rn | head -40 | sed "s/^/K32P e: /"
grep -a "loaddll" $P/aw.log | head -15 | sed "s/^/K32P d: /"
ls $P/.wine/drive_c/windows/system32 2>/dev/null | wc -l | sed "s/^/K32P n=/"
grep -av "fixme" $P/aw.log | tail -40 | sed 's/^/K32P t: /'
ls -la $P/.wine/drive_c/windows/system32/kernel32.dll $P/.wine/drive_c/windows/system32/start.exe 2>&1 | sed 's/^/K32P l: /'
echo "K32P-DONE"
