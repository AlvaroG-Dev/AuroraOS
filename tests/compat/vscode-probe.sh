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
echo "VSC: lanzando"
export ELECTRON_ENABLE_LOGGING=1
[ -n "$STRACE" ] && echo "strace=code" > /dev/kmsg
code --no-sandbox --disable-gpu --user-data-dir /tmp/vsc ${CODE_EXTRA} > /tmp/code.out 2>&1 &
sleep ${VSC_WAIT:-500}
echo "VSC: SHOT1"
sleep ${VSC_WAIT:-500}
echo "VSC: SHOT2"
sleep 30
tail -40 /tmp/code.out
ps | grep -c code
echo "VSC: FIN"
