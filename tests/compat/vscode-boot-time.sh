#!/bin/sh
# Mide el arranque de VS Code: cada INTERVALO s imprime uptime, procesos code,
# RSS total, ticks y las syscalls/fallos mas caros de /proc/aurora-prof.
# Un solo comando para el PC real:  aurora-vscode-boot
export DISPLAY=:0 WAYLAND_DISPLAY=wayland-0 XDG_RUNTIME_DIR=/run/user/0
INT=${INTERVALO:-20}; N=${MUESTRAS:-30}
up() { cut -d' ' -f1 /proc/uptime; }
if [ ! -S /run/user/0/wayland-0 ]; then
  mkdir -p /run/user/0; /usr/bin/aurora-wayland > /tmp/aw.log 2>&1 & sleep 15
fi
[ -x /usr/bin/code ] || { aurora-pkg install /opt/vscode.deb > /tmp/pkg.log 2>&1; echo "VSB: install rc=$?"; }
sync; echo "VSB: t_lanza=$(up)"
cat /proc/aurora-prof > /tmp/prof0
code --no-sandbox --disable-gpu --user-data-dir /tmp/vsc > /tmp/code.out 2>&1 &
i=0
while [ $i -lt $N ]; do
  sleep $INT; i=$((i+1))
  np=0; rss=0
  for p in $(ls /proc | grep -E '^[0-9]+$'); do
    [ "$(cat /proc/$p/comm 2>/dev/null)" = code ] || continue
    np=$((np+1)); r=$(grep -E '^VmRSS' /proc/$p/status 2>/dev/null | tr -s '\t ' ' ' | cut -d' ' -f2); rss=$((rss+${r:-0}))
  done
  echo "VSB: t=$(up) code_procs=$np rss_kb=$rss"
  grep -E "^(ticks_|pf)" /proc/aurora-prof | tr '\n' ';'; echo
done
echo "VSB-PROF"; cat /proc/aurora-prof
echo "VSB-VMSTAT"; grep aurora_bcache /proc/vmstat
echo "VSB: FIN"
