#!/bin/bash
# Prueba E2E (QEMU, BIOS) de aurora-update cuando la particion de arranque va justa, y de que kernel y
# raiz vuelven siempre juntos. Equipo de partida: un unico slot con un initrd de ~245 MB (como los
# publicados hasta 2026-12-31) y el aurora-update de entonces.
#   1) ese aurora-update no puede con otro initrd igual de grande (el fallo) y si con el actual (t2);
#   2) t2 arranca, carga desde la raiz los modulos que no van en el initrd y se confirma; aplica t3;
#   3) corte antes de armar t3: al arrancar se restaura t2; vuelve a aplicar t3;
#   4) t3 con el kernel roto: 3 intentos, vuelve t2 y su raiz se restaura antes de init; aplica t3;
#   5) t3 se confirma; rollback; 6) arranca t2 con sus modulos.
# Uso: KEY=clave.pem OLD_UPDATER=f [OLD_KERNEL=f OLD_INITRD=f] DISK=instalado.img tests/installer/run_update_esp_test.sh
#   DISK: disco instalado con aurora-installer.iso construida con la publica de KEY (p. ej. la fase 1 de
#   run_update_bios_test.sh). OLD_UPDATER: git show 3779716d0:scripts/aurora-update. Modifica DISK.
set -e
cd "$(dirname "$0")/../.."
KEY=${KEY:?}; PORT=${PORT:-8768}; W=$(mktemp -d); LOGS=${LOGS:-/tmp/esp-test}; mkdir -p "$LOGS"
trap 'kill $(cat $W/pid 2>/dev/null) $(cat $W/qpid 2>/dev/null) 2>/dev/null; rm -rf $W' EXIT
export MTOOLS_SKIP_CHECK=1
sfdisk -d "$DISK" > $W/table
st() { awk -v n="$DISK$1" '$1==n{for(i=1;i<=NF;i++) if($i=="start=") print $(i+1)}' $W/table | tr -d ,; }
ESP="$DISK@@$(($(st 1) * 512))"; RIMG="$DISK?offset=$(($(st 2) * 512))"
state() { mcopy -n -i "$ESP" ::/aurora/boot.state - 2>/dev/null | tr -d '\0' | grep . | tr '\n' ' '; }
setstate() { { printf "$1"; head -c 256 /dev/zero | tr '\0' '\n'; } | head -c 256 > $W/state; mcopy -o -i "$ESP" $W/state ::/aurora/boot.state; }
fail() { echo "FAIL: $*"; exit 1; }
boot() {   # boot LOG MARCADOR SEGUNDOS
  rm -f "$LOGS/$1"
  timeout "$3" qemu-system-x86_64 -m 3G -smp 4 -machine q35 -no-reboot -display none -nic user,model=e1000e \
    -device intel-hda -drive file="$DISK",format=raw,if=none,id=d,cache=unsafe -device ide-hd,drive=d,bus=ide.0 \
    -serial file:"$LOGS/$1" -monitor none >/dev/null 2>&1 & echo $! > $W/qpid
  for i in $(seq "$3"); do grep -aq "$2" "$LOGS/$1" 2>/dev/null && break; sleep 1; done
  sleep 1; kill "$(cat $W/qpid)" 2>/dev/null || true; wait "$(cat $W/qpid)" 2>/dev/null || true
  grep -a "ESPT\|aurora-update\]\|boot-restore" "$LOGS/$1" | sed 's/^.*INFO *//' | sort -u | head -${LINES_MAX:-25}; echo "   boot.state: $(state)"
}
has() { grep -aq "$2" "$LOGS/$1" || fail "$1: falta '$2'"; }
# La bateria del kernel (automatica en maquinas virtuales) usa la red y cortaba las descargas.
mcopy -n -i "$ESP" ::/aurora/aurora.conf "$W/conf"; sed -i 's/^cmdline=/cmdline=ktest=0 /' "$W/conf"; mcopy -o -i "$ESP" "$W/conf" ::/aurora/aurora.conf
echo "== paquetes"
pkg() {   # pkg VERSION : raiz con un fichero propio y otro juego de modulos, y su initrd
  local S=$W/sys-$1; mkdir "$S"; cp -al sysroot/. "$S/"
  echo "$1" > "$S/usr/share/aurora-update/test-marker"
  openssl pkey -in "$KEY" -pubout -out "$S/pub"; mv -f "$S/pub" "$S/usr/share/aurora-update/dev.pub"   # la del sysroot puede ser la real
  cp "$S/lib/modules/hello.kur" "$S/lib/modules/linuxkpi/tests/relleno-$1.kur"; echo "$1" >> "$S/lib/modules/linuxkpi/tests/relleno-$1.kur"
  # El manifiesto instalado ya dice que aurora-update es el actual: con la marca, el paquete lo trae.
  { cat scripts/aurora-update; echo "# $1"; } > "$S/upd"; chmod 755 "$S/upd"; mv -f "$S/upd" "$S/usr/sbin/aurora-update"
  rm "$S/lib/modules/linuxkpi/id"; scripts/mk-modules-id.sh "$S"
  scripts/mk-boot-initrd.sh "$S" $W/initrd-$1.tar
  scripts/mk-update-bundle.sh --sysroot "$S" --out $W/srv/$1 --version $1 --key "$KEY" --kernel kernel/kernel.elf \
    --initrd $W/initrd-$1.tar --loader-bios bootloader/bios/stage2.bin | tail -1
}
mkdir $W/srv; pkg t2 & pkg t3 & wait
[ -n "${OLD_INITRD:-}" ] || { OLD_INITRD=$W/old.tar; mkdir $W/p; head -c 225M /dev/urandom > $W/p/relleno; cp build/boot-initrd.tar $OLD_INITRD; tar --format=ustar -rf $OLD_INITRD -C $W/p relleno; }
OLD_KERNEL=${OLD_KERNEL:-kernel/kernel.elf}
mkdir -p $W/srv/big; cp $W/srv/t2/{MANIFEST,channel.json} $W/srv/big/; mkdir $W/srv/big/boot; cp $W/srv/t2/boot/* $W/srv/big/boot/; ln -s ../t2/files $W/srv/big/files
cp "$OLD_INITRD" $W/srv/big/boot/initrd.tar; H=$(sha256sum < "$OLD_INITRD" | cut -d' ' -f1)
sed -i "s/^b\t[0-9a-f]*\(\t.*boot\/initrd.tar\)$/b\t$H\1/" $W/srv/big/MANIFEST
cat $W/srv/big/channel.json $W/srv/big/MANIFEST > $W/signed; openssl pkeyutl -sign -rawin -inkey "$KEY" -in $W/signed -out $W/srv/big/MANIFEST.sig
( cd $W/srv && exec python3 -m http.server $PORT >/dev/null 2>&1 ) & echo $! > $W/pid
echo "== equipo de partida: un slot grande, sin arranque base, aurora-update antiguo"
mdel -i "$ESP" ::/aurora/kernel.elf ::/aurora/initrd.tar; mmd -i "$ESP" ::/aurora/slots ::/aurora/slots/vieja
mcopy -i "$ESP" "$OLD_KERNEL" ::/aurora/slots/vieja/kernel.elf; mcopy -i "$ESP" "$OLD_INITRD" ::/aurora/slots/vieja/initrd.tar
setstate 'default=vieja\n'
cat > $W/t.sh <<'EOT'
say() { echo "ESPT: $*"; echo "ESPT: $*" > /dev/kmsg; }
for i in $(seq 100); do grep -q '^raiz: cargando' /proc/lkpi_boot || break; sleep 0.2; done # modulos en segundo plano
U=http://10.0.2.2:PORT
n=$(cat /data/espt 2>/dev/null || echo 1); echo $((n + 1)) > /data/espt
say "fase=$n slot=$(tr ' ' '\n' < /proc/cmdline | grep '^aur.slot=') raiz=$(cat /usr/share/aurora-update/test-marker 2>/dev/null || echo inicial) hda=$(grep -c '^lkpi_snd_hda' /proc/modules)"
mkdir -p /data/etc; echo auto=off > /data/etc/aurora-update.conf
net() { for i in $(seq 60); do curl -fs --max-time 3 $U/t2/channel.json >/dev/null && break; sleep 1; done; }
ap() { aurora-update apply --yes --url $U/$1 > /tmp/ap 2>&1; say "apply $1 rc=$? $(tail -1 /tmp/ap)"; }
ck() { AURORA_UPDATE_CONFIRM_DELAY=1 aurora-update boot-check; say "slot guardado=$(cat /data/update/backup/slot 2>&1)"; }
case $n in
  1) net; ap big; ap t2 ;;
  2) ck; net; ap t3; touch /data/update/backup/applying ;;
  3|4) net; ap t3 ;;
  5) ck; aurora-update rollback; say "rollback rc=$?" ;;
esac
sync; say "fin fase=$n"
EOT
sed -i "s/PORT/$PORT/" $W/t.sh; echo "bash /system/espt.sh" > $W/bt
for f in "$W/t.sh system/espt.sh" "$W/bt system/boot-tests" "$OLD_UPDATER usr/sbin/aurora-update"; do
  debugfs -w -R "rm ${f#* }" "$RIMG" >/dev/null 2>&1 || true; debugfs -w -R "write $f" "$RIMG" >/dev/null 2>&1; done
debugfs -w -R "sif usr/sbin/aurora-update mode 0100755" "$RIMG" >/dev/null 2>&1
T=${T:-400}
echo "== 1: el fallo, y la actualizacion con el initrd actual"; boot 1.log "fin fase=1" $T
has 1.log "apply big rc=1"; has 1.log "apply t2 rc=0"; state | grep -q "default=vieja trial=t2" || fail "t2 sin armar"
echo "== 2: t2 en prueba y confirmado"; boot 2.log "fin fase=2" $T
has 2.log "fase=2 slot=aur.slot=t2 raiz=t2 hda=1"; has 2.log "slot guardado=vieja"; has 2.log "apply t3 rc=0"
echo "== 3: corte antes de armar t3"; setstate 'default=t2\n'; boot 3.log "fin fase=3" $T
has 3.log "se corto a medias"; has 3.log "fase=3 slot=aur.slot=t2 raiz=t2 hda=1"; has 3.log "apply t3 rc=0"
echo "== 4: t3 con el kernel roto"; echo "no es un ELF" > $W/bad; mcopy -o -i "$ESP" $W/bad ::/aurora/slots/t3/kernel.elf
for i in 1 2 3; do LINES_MAX=3 boot 4-$i.log "fin fase" 12; done; boot 4.log "fin fase=4" $T
has 4.log "slot t3 no arranco"; has 4.log "fase=4 slot=aur.slot=t2 raiz=t2 hda=1"; has 4.log "apply t3 rc=0"
echo "== 5: t3 confirmado y rollback"; boot 5.log "fin fase=5" $T
has 5.log "fase=5 slot=aur.slot=t3 raiz=t3 hda=1"; has 5.log "slot guardado=t2"; has 5.log "rollback rc=0"; state | grep -q "^default=t2 *$" || fail "rollback sin kernel"
echo "== 6: t2 tras el rollback"; boot 6.log "fin fase=6" $T
has 6.log "fase=6 slot=aur.slot=t2 raiz=t2 hda=1"
grep -al "modulos de la raiz no son" $LOGS/[1-6].log && fail "modulos de otro kernel"
echo "PASS: aurora-update con la ESP justa"
