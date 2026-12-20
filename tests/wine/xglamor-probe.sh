#!/bin/sh
# Decision glamor/-shm de aurora-wayland y que Xwayland sigue vivo. Uso (boot-test).
mkdir -p /run/user/0
if [ ! -S /run/user/0/wayland-0 ]; then
  XDG_RUNTIME_DIR=/run/user/0 /usr/bin/aurora-wayland > /tmp/aw.log 2>&1 &
fi
sleep 40
grep -a "Xwayland\|glamor\|gpuimp" /tmp/aw.log | sed 's/^/XGP aw: /'
for p in /proc/[0-9]*; do [ "$(cat $p/comm 2>/dev/null)" = Xwayland ] && echo "XGP cmd: $(tr '\0' ' ' < $p/cmdline)"; done
echo "XGP-DONE"
