#!/bin/sh
# VS Code (Electron) en el escritorio de Aurora, en QEMU: instala /opt/vscode.deb
# con aurora-pkg, lanza code y deja logs por el serie. Captura: qemu-drive.py.
export DISPLAY=:0 WAYLAND_DISPLAY=wayland-0 XDG_RUNTIME_DIR=/run/user/0
echo "VSC: inicio"
if [ ! -S /run/user/0/wayland-0 ]; then
  mkdir -p /run/user/0
  /usr/bin/aurora-wayland > /tmp/aw.log 2>&1 &
  sleep 15
fi
ls -la /run/user/0 /tmp/.X11-unix 2>&1 | head
[ -x /usr/bin/code ] || { aurora-pkg install /opt/vscode.deb > /tmp/pkg.log 2>&1; echo "VSC: install rc=$?"; tail -5 /tmp/pkg.log; }
# Comprobacion de lectura del fichero (ext2/cache): 4 KiB por pagina muestreada.
for pg in 14360 14361 14362 14363 14364 14365 14366 14367 14368 14369 14370 14371 14372 14373 14374 14375 14376 14377 14378 14379 14380 14381 14382 14383 20000 30000 50000; do
  echo "VSC-CK $pg $(dd if=/usr/share/code/code bs=4096 skip=$pg count=1 2>/dev/null | cksum)"
done
echo "VSC: lanzando"
export ELECTRON_ENABLE_LOGGING=1
[ -n "$STRACE" ] && echo "strace=code" > /dev/kmsg
code --no-sandbox --disable-gpu --user-data-dir /tmp/vsc ${CODE_EXTRA} > /tmp/code.out 2>&1 &
sleep ${VSC_WAIT:-500}
echo tasks > /dev/kmsg
echo "VSC: SHOT1"
echo "VSC-PROF1"; cat /proc/aurora-prof | grep -E "^(0|1|16|ticks_|t1 |t16 |lk|pf|wr)"
sleep ${VSC_WAIT:-500}
echo tasks > /dev/kmsg
echo "VSC: SHOT2"
echo "VSC-PROF"; cat /proc/aurora-prof | grep -E "^(0|1|16|202|232|257|ticks_|t1 |t16 |t232|t257|lk|pf|epoll|wr)"
sleep 30
tail -40 /tmp/code.out
ps | grep -c code
echo "VSC: FIN"
