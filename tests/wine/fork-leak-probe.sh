#!/bin/sh
# Memoria libre tras miles de procesos cortos (como el bucle de espera de
# aurora-wine: mkdir, cat, sleep). Si baja sin parar, el kernel pierde memoria
# por proceso. Uso (boot-test): fork-leak-probe [n]
n=${1:-3000}
mem() { awk '/MemFree|MemAvailable|Slab/ {printf "%s %s ", $1, $2}' /proc/meminfo; echo; }
echo "FORKLEAK inicio $(mem)"
i=0
while [ $i -lt $n ]; do
    mkdir /tmp/fl-$i 2>/dev/null
    x=$(cat /proc/self/stat 2>/dev/null)
    sleep 0
    rmdir /tmp/fl-$i
    i=$((i + 1))
    [ $((i % 500)) = 0 ] && echo "FORKLEAK $i pid=${x%% *} $(mem)"
done
sleep 2
echo "FORKLEAK fin $(mem)"
echo "FORKLEAK-DONE"
