#!/bin/bash
# Prueba de aurora-etc (user/glibc/apps/aurora-etc) en el host (sin QEMU): /etc comparado y sin perdidas.
set -u
cd "$(dirname "$0")/../.."
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
gcc -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover -o "$T/aurora-etc" user/glibc/apps/aurora-etc/main.c || exit 1
export ASAN_OPTIONS=detect_leaks=0
export AURORA_UPDATE_ROOT=$T AURORA_UPDATE_STATE=$T/state
E=$T/etc; N=$T/usr/share/aurora/etc; F=0
ok() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; F=$((F+1)); fi; }
run() { "$T/aurora-etc" "$1" > "$T/log" 2>&1; echo $? > "$T/rc"; }
mkdir -p "$E" "$N/pulse"
# --- primera vez: sin referencia
printf 'root:x:0:\nvideo:x:44:ana\nana:x:1001:\n' > $E/group
printf 'root:x:0:\nvideo:x:44:aurora\naudio:x:29:aurora\naurora:x:1000:\n' > $N/group
printf 'a=1\nb=2\nc=3\n' | tee $E/app.conf > $N/app.conf
echo mio > $E/propio.conf; echo mio2 > $E/raro.conf; echo sistema > $N/raro.conf
echo x > $E/borrame; cp $E/borrame $N/borrame; echo secreto > $E/shadow; echo otro > $N/shadow; echo 1 > $N/aurora-installer
echo nuevo > $N/pulse/client.conf
cp -a $E $T/antes; run status; ok "status no escribe" "diff -r $E $T/antes >/dev/null && [ ! -d $T/state/etc-base ]"
run apply
ok "fichero nuevo creado" "[ \"\$(cat $E/pulse/client.conf)\" = nuevo ]"
ok "grupo audio con el usuario real" "grep -qx 'audio:x:29:ana' $E/group"
ok "no entra la cuenta de la ISO" "! grep -q aurora $E/group && grep -qx 'ana:x:1001:' $E/group"
ok "distinto sin referencia: intacto" "[ \"\$(cat $E/raro.conf)\" = mio2 ]"
ok "propuesta guardada" "[ \"\$(cat $T/state/etc-new/raro.conf)\" = sistema ]"
ok "shadow nunca" "[ \"\$(cat $E/shadow)\" = secreto ]"
ok "marcador del instalador nunca" "[ ! -e $E/aurora-installer ]"
ok "fichero del usuario intacto" "[ \"\$(cat $E/propio.conf)\" = mio ]"
cp -a $E $T/e1; run apply; ok "repetir no cambia nada" "diff -r $E $T/e1 >/dev/null && [ ! -s $T/log ]"
# --- segunda version, con cambios del usuario
printf 'a=1\nb=99\nc=3\n# mio\n' > $E/app.conf; chmod 600 $E/app.conf; rm $E/borrame
printf 'a=10\nb=20\nnuevo=5\nc=3\n' > $N/app.conf; echo y > $N/borrame; echo nuevo2 > $N/pulse/client.conf
cp -a $E $T/e2; run apply; cat $T/log
ok "tu linea gana; las demas entran" "[ \"\$(tr '\n' ' ' < $E/app.conf)\" = 'a=10 b=99 nuevo=5 c=3 # mio ' ]"
ok "tu comentario sigue" "grep -qx '# mio' $E/app.conf"
ok "permisos conservados" "[ \$(stat -c %a $E/app.conf) = 600 ]"
ok "sin tocar: actualizado" "[ \"\$(cat $E/pulse/client.conf)\" = nuevo2 ]"
ok "borrado por ti: no vuelve" "[ ! -e $E/borrame ]"
run rollback; ok "rollback exacto" "diff -r $E $T/e2 >/dev/null"
run apply; echo despues >> $E/pulse/client.conf; run rollback
ok "rollback respeta lo editado despues" "grep -q despues $E/pulse/client.conf"
# --- el sistema quita y anade; el usuario ya tenia esa clave
run apply; printf 'k1=1\nk2=2\nk3=3\n' | tee $E/z.conf > $N/z.conf; run apply
printf 'k1=1\nk2=2\nk3=3\nk4=mio\n' > $E/z.conf; printf 'k1=1\nk3=3\nk4=sistema\n' > $N/z.conf; run apply
ok "no borra ni duplica claves" "[ \"\$(tr '\n' ' ' < $E/z.conf)\" = 'k1=1 k2=2 k3=3 k4=mio ' ]"
printf '# 1\n# 2\n# 3\n# 4\n' | tee $E/w > $N/w; run apply
printf '# 1\n# 2\n# 3\n# 4\nmia\n' > $E/w; printf '# 1\n# dos\n# 3\n# X\n# 4\n' > $N/w; run apply
ok "fusion limpia de lineas no tocadas" "[ \"\$(tr '\n' ' ' < $E/w)\" = '# 1 # dos # 3 # X # 4 mia ' ]"
rm $N/w; run apply; ok "si el sistema deja de traerlo, se queda" "[ -f $E/w ]"
echo "fallos: $F"; exit $F
