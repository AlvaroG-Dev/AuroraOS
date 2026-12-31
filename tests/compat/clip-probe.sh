#!/bin/sh
# Copiar y pegar en Aurora de verdad (QEMU): apps nativas, Wayland, X11 y pegar
# con el teclado en el Terminal y en xterm (las teclas las manda el anfitrión al ver
# las marcas). Con CON_FIREFOX=segundos también en Firefox. Necesita clip_native y pty_paste_test en /usr/bin.
#   scripts/qemu-drive.py --boot-test clip-probe.sh --done "CLIP: FIN" \
#     --step "CLIP: TECLA1=sendkey ctrl-shift-v" --step "CLIP: TECLA2=sendkey ctrl-shift-v" \
#     --step "CLIP: RATON=mouse_button 1;sleep 1;mouse_move 200 0;sleep 1;mouse_button 0" \
#     --step "CLIP: TECLA3=sendkey ctrl-v" --step "CLIP: FOTO=shot firefox.ppm"
# USUARIO=nombre: todo con ese usuario, como se abren las apps en el escritorio.
if [ -n "$USUARIO" ] && [ "$(id -u)" = 0 ]; then
  # Como init: el directorio de la sesión, y el compositor con el mismo usuario.
  mkdir -p "/run/user/$(id -u "$USUARIO")"; chown "$USUARIO" "/run/user/$(id -u "$USUARIO")"
  chmod 700 "/run/user/$(id -u "$USUARIO")"
  H=$(grep "^$USUARIO:" /etc/passwd | cut -d: -f6)
  mkdir -p "$H" /tmp/.config /tmp/.cache /tmp/.local/share
  chown "$USUARIO" "$H" /tmp/.config /tmp/.cache /tmp/.local /tmp/.local/share
  exec su "$USUARIO" -c "CON_FIREFOX=$CON_FIREFOX /usr/bin/clip-probe.sh"
fi
U=$(id -u); echo "CLIP: usuario $(id -un) ($U)"
export DISPLAY=:0 WAYLAND_DISPLAY=wayland-0 XDG_RUNTIME_DIR=/run/user/$U
D=/tmp/clip; mkdir -p $D /run/user/$U; cd $D || exit 1
ls -la $XDG_RUNTIME_DIR
pty_paste_test
if [ ! -S $XDG_RUNTIME_DIR/wayland-0 ]; then
  /usr/bin/aurora-wayland > /tmp/aw.log 2>&1 &
  sleep 20
fi
igual() { if cmp -s "$2" "$3"; then echo "CLIP: ok $1"; else echo "CLIP: FALLO $1 ($(wc -c < "$2") y $(wc -c < "$3"))"; fi; }
i=0; while [ $i -lt 300 ]; do echo "linea $i áñ€ 0123456789 abcdefghijklmnopqrstuvwxyz"; i=$((i+1)); done > medio  # ~16 KB
cat medio medio medio medio medio medio medio medio medio medio > a; cat a a a a a > grande # ~800 KB
n=0; while [ ! -e /tmp/.X11-unix/X0 ] && [ $n -lt 60 ]; do sleep 1; n=$((n+1)); done
timeout 60 xclip -o > /dev/null 2>&1; sleep 5 # Xwayland tarda en estar listo
for f in medio grande; do
  clip_native set < $f; sleep 1
  timeout 60 wl-paste -n > o; igual "nativa -> Wayland $f" $f o
  timeout 60 xclip -o -selection clipboard > o; igual "nativa -> X11 $f" $f o
  echo x$f | clip_native set
  wl-copy < $f; sleep 2
  clip_native get > o; igual "Wayland -> nativa $f" $f o
  timeout 60 xclip -o -selection clipboard > o; igual "Wayland -> X11 $f" $f o
  echo y$f | clip_native set; sleep 1
  xclip -i -selection clipboard < $f; sleep 2
  clip_native get > o; igual "X11 -> nativa $f" $f o
  timeout 60 wl-paste -n > o; igual "X11 -> Wayland $f" $f o
done
# Copiar en el Terminal con el ratón (el puntero arranca sobre la ventana) y leerlo fuera.
i=0; while [ $i -lt 60 ]; do echo "fila de prueba con acentos áñ€ y algo más de texto para llenar la fila"; i=$((i+1)); done > filas
/usr/bin/terminal -e "cat /tmp/clip/filas; sleep 25" > term.log 2>&1 &
sleep 12; echo "CLIP: RATON"; sleep 8; clip_native get > o
case "$(cat o)" in *"ás de texto para"*) echo "CLIP: ok copiar en el Terminal con el raton" ;; *) echo "CLIP: FALLO copiar en el Terminal con el raton: $(head -c 100 o)" ;; esac
cp o copiado
timeout 60 wl-paste -n > o; igual "Terminal -> Wayland" copiado o
timeout 60 xclip -o -selection clipboard > o; igual "Terminal -> X11" copiado o
cp copiado ff.txt
cat > pega.html <<'H'
<!doctype html><meta charset=utf-8><title>pegar</title><body style="font:20px sans-serif">
<p>Pegado en Firefox:</p><textarea id=t rows=12 cols=90 autofocus style="font:20px monospace"></textarea>
<script>t.focus(); setInterval(()=>{document.title='tiene '+t.value.length},500)</script>
H
N=$(wc -c < medio)
espera() { n=0; while [ ! -s $1 ] && [ $n -lt 60 ]; do sleep 1; n=$((n+1)); done; sleep 1; }
clip_native set < medio
/usr/bin/terminal -e "clip_native recibe $N /tmp/clip/t1" > term.log 2>&1 &
sleep 12; echo "CLIP: TECLA1"; espera t1; igual "nativa -> Terminal (Ctrl+Mayus+V)" medio t1
aurora-run --con linux /usr/bin/xterm -e clip_native recibe $N /tmp/clip/t2 > xterm.log 2>&1 &
sleep 15; echo "CLIP: TECLA2"; espera t2; igual "nativa -> xterm (Ctrl+Mayus+V)" medio t2
if [ -n "$CON_FIREFOX" ]; then
  clip_native set < ff.txt
  aurora-run --con linux /usr/bin/firefox --no-remote file:///tmp/clip/pega.html > ff.log 2>&1 &
  sleep $CON_FIREFOX; tail -5 ff.log; echo "CLIP: TECLA3"; sleep 15; echo "CLIP: FOTO"; sleep 10
fi
echo "CLIP: FIN"
