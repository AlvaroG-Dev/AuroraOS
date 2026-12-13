#!/bin/sh
# Cierre de VS Code lanzado con aurora-run: abre, mata el proceso principal y
# comprueba que aurora-run limpia los hijos; mide RSS por proceso.
export DISPLAY=:0 WAYLAND_DISPLAY=wayland-0 XDG_RUNTIME_DIR=/run/user/0
echo "VSC: inicio"
if [ ! -S /run/user/0/wayland-0 ]; then
  mkdir -p /run/user/0
  /usr/bin/aurora-wayland > /tmp/aw.log 2>&1 &
  sleep 15
fi
mem() { echo "MEM $1: $(grep -E '^(MemFree)' /proc/meminfo | tr -s ' ' | tr '\n' ' ') $(grep -E 'aurora_bcache_bufs' /proc/vmstat | tr '\n' ' ')"; }
procs() {
  tot=0
  for p in $(ls /proc | grep -E '^[0-9]+$'); do
    c=$(cat /proc/$p/comm 2>/dev/null)
    case "$c" in code|aurora-run)
      rss=$(grep -E '^VmRSS' /proc/$p/status 2>/dev/null | tr -s '\t ' ' ' | cut -d' ' -f2)
      echo "PROC $1 $p $c pp=$(grep -E '^PPid' /proc/$p/status | cut -f2) rss_kb=$rss $(tr '\0' ' ' < /proc/$p/cmdline | cut -c1-70)"
      tot=$((tot + ${rss:-0}));; esac
  done
  echo "RSSTOTAL $1 $((tot / 1024)) MiB"
}
mem base
aurora-run /usr/share/code/code --user-data-dir /tmp/vsc1 < /dev/null > /tmp/code1.out 2>&1 &
P1=$!
sleep ${VSC_WAIT:-420}
mem abierto; procs abierto
echo tasks > /dev/kmsg
for p in $(ls /proc | grep -E '^[0-9]+$'); do
  [ "$(grep -E '^PPid' /proc/$p/status 2>/dev/null | cut -f2)" = "$P1" ] && MAIN=$p
done
echo "MAIN=$MAIN supervisor=$P1"
kill -9 $MAIN
sleep 12
mem cerrado-12s; procs cerrado-12s
sleep 20
mem cerrado-32s; procs cerrado-32s
for w in base; do :; done
echo "DU cerrado: $(du -sk /tmp /dev/shm /run 2>/dev/null | tr '\n' ' ')"
grep -E '^(Slab|Shmem|Mapped|AnonPages|KernelStack|PageTables|VmallocUsed)' /proc/meminfo | tr -s ' ' | tr '\n' ' '; echo
head -c 1500 /proc/slabinfo 2>/dev/null | tr '\n' '|'; echo
for p in $(ls /proc | grep -E '^[0-9]+$'); do [ "$(cat /proc/$p/comm 2>/dev/null)" = code ] && kill -9 $p; done
sleep 8
mem tras-kill-restos; procs tras-kill-restos
echo "VSC: FINAL"
