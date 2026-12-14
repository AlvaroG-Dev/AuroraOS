#!/bin/sh
# Directorio grande en el ext2 de /data (system32 de Wine: ~1000 ficheros) y
# creacion del prefijo de Wine en /data. Uso (boot-test).
echo "E2B mounts: $(grep ' /data' /proc/mounts | tr '\n' ' ')"
D=/data/bigdir; mkdir -p $D
i=0; while [ $i -lt 1200 ]; do echo "f$i" > $D/fichero-largo-de-prueba-$i.dll; i=$((i+1)); done
n=$(ls $D | wc -l); echo "E2B ls=$n (esperado 1200)"
falta=0; i=0; while [ $i -lt 1200 ]; do [ -f $D/fichero-largo-de-prueba-$i.dll ] || falta=$((falta+1)); i=$((i+1)); done
echo "E2B stat faltan=$falta"
for k in 0 1 500 1199; do echo "E2B cat $k: $(cat $D/fichero-largo-de-prueba-$k.dll 2>&1)"; done
export WINEPREFIX=/data/.wine AURORA_WINE_LOG=/data/aw.log
timeout 2400 aurora-wine --setup > /data/setup.out 2>&1
echo "E2B setup rc=$?"
ls /data/.wine/drive_c/windows/system32 2>/dev/null | wc -l | sed 's/^/E2B sys32 n=/'
for f in kernel32.dll user32.dll ucrtbase.dll start.exe; do [ -f /data/.wine/drive_c/windows/system32/$f ] && echo "E2B ok $f" || echo "E2B FALTA $f"; done
grep -v "fixme\|nodrv" /data/aw.log | tail -25 | sed 's/^/E2B a: /'
grep -a "EXT2" /proc/kmsg 2>/dev/null | tail -5
echo "E2B-DONE"
