#!/bin/sh
# Firefox en el escritorio de Aurora (QEMU): abre una pagina local y otra remota,
# deja el log por el serie. Captura: scripts/qemu-drive.py (--step "FFX: SHOT1=shot a.ppm").
export DISPLAY=:0 WAYLAND_DISPLAY=wayland-0 XDG_RUNTIME_DIR=/run/user/0
echo "FFX: inicio"
if [ ! -S /run/user/0/wayland-0 ]; then
  mkdir -p /run/user/0
  /usr/bin/aurora-wayland > /tmp/aw.log 2>&1 &
  sleep 15
fi
cat > /tmp/prueba.html <<'H'
<!doctype html><meta charset=utf-8><title>Prueba AuroraOS</title>
<body style="font:24px sans-serif;background:#102;color:#3EE89B;padding:40px">
<h1>Firefox en AuroraOS</h1><p>HTML, CSS y JavaScript: <span id=js>sin JS</span></p>
<script>document.getElementById('js').textContent='JS ok '+(2**10)</script>
H
echo "FFX: fecha $(date -u)"; echo "FFX: curl $(curl -sS -m 40 -o /dev/null -w '%{http_code} %{ssl_verify_result}' https://example.org 2>&1)"
echo "FFX: ip"; ip addr 2>/dev/null | grep inet | head -3
mkdir -p /tmp/ffp
[ -n "$STRACE" ] && echo "strace=firefox-bin" > /dev/kmsg
[ -n "$MOZLOG" ] && export MOZ_LOG="$MOZLOG" MOZ_LOG_FILE=/tmp/moz.log
echo "FFX: lanzando"
aurora-run --con linux /usr/bin/firefox --no-remote ${FFX_URL:-file:///tmp/prueba.html} > /tmp/ff.out 2>&1 &
sleep ${FFX_WAIT:-240}
echo "FFX: SHOT1"; sleep 15
echo "FFX: procs $(grep -l firefox /proc/[0-9]*/comm 2>/dev/null | wc -l)"
tail -30 /tmp/ff.out
[ -n "$MOZLOG" ] && { echo "FFX: moz.log"; cat /tmp/moz.log* 2>/dev/null | grep -i -E "error|fail|expired|untrusted|issuer|verify" | tail -40; }
echo "FFX: FIN"
