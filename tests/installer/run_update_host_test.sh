#!/bin/bash
# aurora-update en el host (sin QEMU, unos segundos): paquete con tramos (INDEX.xz), preparar y luego
# instalar sin red, rollback exacto, y una actualizacion encima de otra cuyo kernel aun no se ha probado.
# Uso: tests/installer/run_update_host_test.sh
set -e
cd "$(dirname "$0")/../.."
W=$(mktemp -d); PORT=${PORT:-8771}; PIDS=
trap 'kill $PIDS 2>/dev/null; rm -rf "$W"' EXIT
fail() { echo "FAIL: $*"; tail -20 "$W/log"; exit 1; }
openssl genpkey -algorithm ed25519 -out "$W/k.pem" 2>/dev/null; openssl pkey -in "$W/k.pem" -pubout -out "$W/k.pub"
gcc -Wall -O1 -o "$W/upd" user/glibc/apps/aurora-upd/main.c
foto() { (cd "$1" && find . -path ./usr/share/aurora-update -prune -o ! -name . -printf '%p|%y|%m|%l\n' | sort
  find . -path ./usr/share/aurora-update -prune -o -type f -print0 | sort -z | xargs -0 sha256sum); }
fuente() {   # fuente DIR VERSION
  local S=$1 i; mkdir -p "$S"/usr/{bin,lib/mods,share/"con espacios"/sub}
  head -c 9500000 /dev/zero | openssl enc -aes-128-ctr -K 01 -iv 01 > "$S/usr/lib/grande" 2>/dev/null   # mas de un flujo
  head -c 12000000 /dev/zero | openssl enc -aes-128-ctr -K 03 -iv 03 > "$S/usr/lib/fijo" 2>/dev/null
  for i in $(seq 950); do echo "fichero $i $(printf '%0200d' "$i")" > "$S/usr/share/f$i"; done
  cp "$W/upd" "$S/usr/bin/aurora-upd"; echo raro > "$S/usr/share/con espacios/a b#%?.txt"; echo barra > "$S/usr/share/x\\x2d.service"
  echo suid > "$S/usr/bin/sudo"; chmod 4755 "$S/usr/bin/sudo"; ln -s f1 "$S/usr/share/enlace"; chmod 755 "$S/usr/bin/aurora-upd"
  [ "$2" -ge 2 ] || return 0
  head -c 9000000 /dev/zero | openssl enc -aes-128-ctr -K 02 -iv 02 > "$S/usr/lib/grande" 2>/dev/null
  for i in 7 8 900; do echo "v2 $i" > "$S/usr/share/f$i"; done
  rm "$S/usr/share/f20"; echo nuevo > "$S/usr/share/con espacios/sub/nuevo"; echo v2 > "$S/usr/share/x\\x2d.service"
  rm "$S/usr/share/enlace"; ln -s f2 "$S/usr/share/enlace"; chmod 700 "$S/usr/share/f30"; chmod 750 "$S/usr/lib/mods"
  rm "$S/usr/share/f40"; mkdir "$S/usr/share/f40"; echo dentro > "$S/usr/share/f40/x"    # fichero -> directorio
  rm -r "$S/usr/share/con espacios/sub"; echo fichero > "$S/usr/share/con espacios/sub"  # directorio -> fichero
  [ "$2" -ge 3 ] || return 0
  echo "v3 7" > "$S/usr/share/f7"; echo "v3 50" > "$S/usr/share/f50"; rm "$S/usr/share/f900"; echo solo3 > "$S/usr/share/solo3"
}
mkdir "$W/srv" "$W/b"
echo "AURORA-SLOTS-1 cargador" > "$W/b/efi"; head -c 300000 /dev/urandom > "$W/b/initrd"
pub() {   # pub DIR VERSION KERNEL [previo]
  echo "$3" > "$W/b/k-$2"
  scripts/mk-update-bundle.sh --archive --sysroot "$1" --out "$W/srv/$2" --version "$2" --key "$W/k.pem" --kernel "$W/b/k-$2" \
    --initrd "$W/b/initrd" --loader "$W/b/efi" ${4:+--prev-manifest "$W/srv/$4/MANIFEST" --prev-version "$4"} >> "$W/log" 2>&1 || fail "paquete $2"
}
for v in 1 2 3; do fuente "$W/s$v" $v; done
pub "$W/s1" v1 k1; pub "$W/s2" v2 k2 v1; pub "$W/s3" v3 k2 v2; pub "$W/s3" v3k k3 v2
# Un full-NN entero sigue siendo un tar.xz normal (clientes antiguos).
for v in v2 v3; do mkdir "$W/x$v"; tar -C "$W/x$v" -xJf "$W/srv/$v/full-00.tar.xz" || fail "full de $v"
  [ "$(cd "$W/x$v" && find . -type f | wc -l)" = "$(grep -c '^f' "$W/srv/$v/MANIFEST")" ] || fail "full de $v incompleto"; done
[ "$(tar -tJf "$W/srv/v3/delta.tar.xz" | wc -l)" = 3 ] || fail "delta v2->v3"
python3 tests/installer/range_server.py "$W/srv" "$PORT" "$W/req" & PIDS=$!
NORANGE=1 python3 tests/installer/range_server.py "$W/srv" $((PORT + 1)) & PIDS="$PIDS $!"
sleep 1

equipo() {   # equipo NOMBRE : instala s1 con su manifiesto y una ESP
  R=$W/$1; mkdir -p "$R/usr/share/aurora-update" "$W/esp-$1/EFI/BOOT" "$W/esp-$1/aurora"; cp -a "$W/s1/." "$R/"
  grep -v '^b' "$W/srv/v1/MANIFEST" > "$R/usr/share/aurora-update/installed.manifest"; grep '^b' "$W/srv/v1/MANIFEST" > "$R/usr/share/aurora-update/boot.installed"
  echo v1 > "$R/usr/share/aurora-update/version"; cp "$W/b/efi" "$W/esp-$1/EFI/BOOT/BOOTX64.EFI"
  export AURORA_UPDATE_ROOT=$R AURORA_UPDATE_STATE=$W/st-$1 AURORA_UPDATE_PUB=$W/k.pub AURORA_UPDATE_ESP=$W/esp-$1 \
    AURORA_UPDATE_LOCK=$W/lock AURORA_UPDATE_CMDLINE=$W/cmdline AURORA_UPDATE_CONF=$W/noconf; echo > "$W/cmdline"
}
au() { bash "${AU:-scripts/aurora-update}" "$@" >> "$W/log" 2>&1; }
es() { diff <(foto "$R") <(foto "$W/$1") > "$W/dif" || { head -10 "$W/dif"; fail "$2"; }; }
estado() { tr -d '\0' < "$AURORA_UPDATE_ESP/aurora/boot.state" 2>/dev/null | grep . | tr '\n' ' '; }
U=http://127.0.0.1:$PORT

echo "== salto de v1 a v3: solo baja lo que falta"
equipo a; : > "$W/req"; au apply --yes --url "$U/v3" || fail "apply v3"; es s3 "v3 no es exacto"
B=$(awk '/full/{n += $2} END{print n}' "$W/req"); T=$(stat -c %s "$W/srv/v3/full-00.tar.xz")
echo "   $B bytes de full-00 (entero: $T)"; [ "$B" -lt $((9000000 + 2000000)) ] || fail "baja de mas"
estado | grep -q "trial=v3" || fail "sin slot de prueba"
au rollback || fail rollback; es s1 "rollback no es exacto"; estado | grep -q trial && fail "la prueba sigue tras rollback"
[ ! -e "$R/usr/share/aurora-update/old" ] && [ ! -e "$R/usr/share/aurora-update/stage" ] || fail "restos"

echo "== preparar, y despues instalar sin red"
au prepare --url "$U/v2" || fail prepare; es s1 "prepare ha cambiado algo"
au apply --yes --url http://127.0.0.1:1 || fail "apply sin red"; es s2 "v2 no es exacto"

echo "== v3 encima de v2 sin haber reiniciado: la copia sigue siendo v1"
au apply --yes --url "$U/v3" || fail "apply v3 sobre v2"; es s3 "v3 sobre v2"
estado | grep -q "trial=v2" || fail "el kernel de v2 deberia seguir en prueba: $(estado)"
au apply --yes --url "$U/v3k" || fail "apply v3k"; estado | grep -q "trial=v3k" || fail "v3k sin armar"
cp -a "$R" "$W/a2"; cp -a "$AURORA_UPDATE_STATE" "$W/st-a2"; cp -a "$AURORA_UPDATE_ESP" "$W/esp-a2"
au rollback || fail "rollback doble"; es s1 "rollback no vuelve a v1"

echo "== lo mismo, confirmado: despues, una actualizacion sin kernel no toca el arranque"
R=$W/a2; export AURORA_UPDATE_ROOT=$R AURORA_UPDATE_STATE=$W/st-a2 AURORA_UPDATE_ESP=$W/esp-a2
printf 'default=v3k\n' > "$AURORA_UPDATE_ESP/aurora/boot.state"; rm "$AURORA_UPDATE_STATE/backup/trial"
mkdir "$W/s4"; cp -a "$W/s3/." "$W/s4/"; echo v4 > "$W/s4/usr/share/f1"; pub "$W/s4" v4 k3 v3k
au apply --yes --url "$U/v4" || fail "apply v4"; es s4 v4; grep -q "resultado: instalado, no hace falta reiniciar" "$W/log" || fail "pide reiniciar"
[ "$(estado)" = "default=v3k " ] || fail "ha tocado el arranque"
au rollback || fail "rollback v4"; es s3 "rollback de v4"; [ "$(estado)" = "default=v3k " ] || fail "rollback ha tocado el arranque"
[ -s "$R/usr/share/aurora-update/boot.installed" ] || fail "rollback sin kernel olvida el kernel instalado"

echo "== corte a medias"
equipo c
# El servicio esta comprobando o descargando: la orden espera en vez de fallar.
sleep 3 & mkdir "$W/lock"; echo $! > "$W/lock/pid"; echo check > "$W/lock/what"
au prepare --url "$U/v2" || fail "prepare con una comprobacion en curso"
sed 's/^    mkdir -p "$SHARE"; cp "$STAGE\/MANIFEST.root".*/    exit 9/' scripts/aurora-update > "$W/cortado"
AU=$W/cortado au apply --yes --url "$U/v2" && fail "no se corto"; [ -f "$AURORA_UPDATE_STATE/backup/applying" ] || fail "sin marca"
au boot-restore || fail boot-restore; es s1 "tras el corte"

echo "== servidor sin Range, primera vez sin manifiesto, y canal LAN"
equipo d; rm "$R/usr/share/aurora-update/installed.manifest"; rm "$R/usr/share/f20"
au apply --yes --url "http://127.0.0.1:$((PORT + 1))/v2" || fail "sin Range"; es s2 "sin Range"
scripts/mk-update-bundle.sh --sysroot "$W/s3" --out "$W/srv/lan" --version lan --key "$W/k.pem" >> "$W/log" 2>&1
equipo e; au apply --yes --url "$U/lan" || fail LAN; es s3 LAN

echo "== datos alterados en el servidor"
equipo f; mkdir "$W/srv/mal"; cp "$W/srv/v2/"* "$W/srv/mal/"
python3 -I - "$W/srv/mal" <<'EOF'
import glob, sys
for f in glob.glob(sys.argv[1] + "/*.tar.xz"):
    b = bytearray(open(f, "rb").read())
    for i in range(5000, len(b), 50000): b[i] ^= 0xFF
    open(f, "wb").write(b)
EOF
au apply --yes --url "$U/mal" && fail "acepta datos alterados"; es s1 "ha cambiado algo con datos alterados"
echo "PASS: aurora-update en el host"
