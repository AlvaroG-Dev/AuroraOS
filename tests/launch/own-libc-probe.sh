#!/bin/sh
# Prueba de la libc propia (OWN_LIBC=1): intérpretes, apt/dpkg y apps GTK/Qt de Ubuntu.
sleep ${WAIT_DESKTOP:-90}
echo OWN-PROBE-start
python3 -c 'import ssl,sqlite3;print("py ok")'
perl -e 'print "perl ok\n"'
git --version
dpkg --version | head -1
ls /run/user/0
export XDG_RUNTIME_DIR=/run/user/0 WAYLAND_DISPLAY=wayland-0 DISPLAY=:0
[ -S /run/user/0/wayland-0 ] || sleep 60
ls -la /run/user/0
timeout 60 gtk3-widget-factory >/tmp/g.log 2>&1; echo "gtk rc=$?"
timeout 40 qt5-gallery >/tmp/q.log 2>&1; echo "qt rc=$?"
head -c 600 /tmp/g.log; head -c 600 /tmp/q.log
ls /run/user/0
WAIT=1
echo OWN-PROBE-end
