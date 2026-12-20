#!/bin/sh
# aurora-wine lanzado como ROOT con la sesion grafica de un usuario (aur.session=user:aurora,
# como un sistema instalado o el live): Xwayland solo acepta a ese usuario. aurora-wine debe
# relanzarse como el. Sin el arreglo: "Authorization required" + "explorer process failed to start".
echo "WINE-ASUSER: inicio"
sleep 60
# En modo prueba init no arranca el compositor: se lanza a mano como aurora (Xwayland sera suyo).
if [ ! -S /run/user/1000/wayland-0 ]; then
  mkdir -p /run/user/1000; chown 1000:1000 /run/user/1000; chmod 700 /run/user/1000
  sudo -u aurora /usr/bin/env XDG_RUNTIME_DIR=/run/user/1000 /usr/bin/aurora-wayland > /tmp/aw.log 2>&1 &
  for i in $(seq 1 60); do [ -S /run/user/1000/wayland-0 ] && break; sleep 2; done
  sleep 15
fi
ls -ld /tmp/.X11-unix/X0 /run/user/1000/wayland-0 2>&1 | sed 's/^/WINE-ASUSER: /'
cat /run/aurora-session | sed 's/^/WINE-ASUSER: sesion=/'; echo
export AURORA_WINE_LOG=/tmp/aurora-wine.log
t0=$(date +%s)
timeout ${WAIT_APP:-1500} aurora-wine winemine </dev/null >/tmp/aw-out.log 2>&1 &
for i in $(seq 1 ${WAIT_APP:-1500}); do
  grep -qa "lanzo: wine" /tmp/aurora-wine.log 2>/dev/null && break; sleep 1; done
sleep 40
echo "WINE-ASUSER: tras $(( $(date +%s) - t0 )) s"
echo "== procesos"; ps 2>/dev/null | grep -i "wine\|explorer\|winemine" | head
echo "== aurora-wine.log"; grep -a "aurora-wine:\|err:\|Authoriz" /tmp/aurora-wine.log | tail -n 30
echo "== aw.log"; tail -n 12 /tmp/aw.log
echo "== launch.log"; cat /tmp/aurora-wine-launch.log 2>/dev/null
echo "WINE-ASUSER: fin"
