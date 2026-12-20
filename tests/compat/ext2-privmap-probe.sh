#!/bin/sh
# MAP_PRIVATE de ficheros en ext2 (/data): coherencia y memoria compartida.
sleep 30
cat /proc/mounts | grep -a " /data "
/usr/bin/privro_test /tmp | tail -1
/usr/bin/privro_test /data
L=$(ls /usr/lib/x86_64-linux-gnu/libgallium-*.so 2>/dev/null | head -1)
[ -n "$L" ] || L=/usr/lib/x86_64-linux-gnu/libc.so.6
cp "$L" /data/biglib.so; sync
mf() { grep -a MemAvailable /proc/meminfo | tr -s ' ' | cut -d' ' -f2; }
a=$(mf)
for i in 1 2 3 4; do /usr/bin/privro_test --touch /data/biglib.so 25 & done
sleep 15
b=$(mf)
echo "EXT2-PRIVMAP: $(du -k /data/biglib.so | cut -f1) KiB x4 procesos -> $(( (a - b) )) KiB de memoria"
wait
rm -f /data/biglib.so
echo "EXT2-PRIVMAP: fin"
