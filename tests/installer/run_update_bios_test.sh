#!/bin/bash
# Prueba E2E de aurora-update en QEMU con BIOS (SeaBIOS), sobre un disco MBR instalado:
#  1) instala con aurora-installer.iso arrancada por BIOS;
#  2) paquete t2 en el host (kernel+initrd copiados de la ESP + stage2 NUEVO con slots);
#  3) `aurora-update apply` en el disco: instala el stage2 nuevo (el de la ISO puede ser antiguo),
#     copia el slot t2 y deja trial=$VER;
#  4) siguiente arranque: el cargador BIOS prueba el slot (aur.trial=1) y boot-check lo confirma;
#  5) slot con kernel roto: 3 intentos y vuelve al anterior (aur.slotfailed=1).
# Requiere aurora-installer.iso y bootloader/bios/stage2.bin (make -C bootloader/bios).
# Uso: KEY=/tmp/testkey2.pem tests/installer/run_update_bios_test.sh
set -e
cd "$(dirname "$0")/../.."
KEY=${KEY:-/tmp/testkey2.pem}; VER=${VER:-t2}; PORT=${PORT:-8767}; MEM=${QEMU_MEM:-4G}
DISK=build/upd-bios-test.img; W=$(mktemp -d)
trap 'kill $(cat $W/pid 2>/dev/null) 2>/dev/null; rm -rf $W' EXIT
make -C bootloader/bios >/dev/null 2>&1 || true
grep -aq AURORA-SLOTS-1 bootloader/bios/stage2.bin || { echo "FAIL: stage2.bin sin slots"; exit 1; }
if [ -z "${SKIP_BUILD:-}" ] && [ -z "${SKIP_INSTALL:-}" ]; then
  echo "== construir la ISO del instalador con auto-instalacion y la clave de PRUEBA"
  cp installer/update-dev.pub $W/pub.bak 2>/dev/null || true
  trap 'cp $W/pub.bak installer/update-dev.pub 2>/dev/null || git checkout installer/update-dev.pub 2>/dev/null; rm -f sysroot/system/boot-tests; kill $(cat $W/pid 2>/dev/null) 2>/dev/null; rm -rf $W' EXIT
  openssl pkey -in "$KEY" -pubout -out installer/update-dev.pub
  cat > sysroot/system/boot-tests <<'EOT'
echo '$6$aurorasalt$0000000000000000000000000000000000000000000000000000000000000000000000000000000000000' > /run/h.txt
cat /proc/cmdline > /dev/kmsg
aurora-install --disk /dev/sdb --yes --no-reboot --user prueba --hash-file /run/h.txt --hostname equipo-prueba --no-autologin > /dev/kmsg 2>&1; echo INSTALL_RC=$? > /dev/kmsg
EOT
  WITH_NVIDIA=0 WITH_WINE=0 SKIP_ENV=1 make installer-iso > /tmp/inst-build.log 2>&1 || { tail -20 /tmp/inst-build.log; exit 1; }
  rm -f sysroot/system/boot-tests
fi
if [ -z "${SKIP_INSTALL:-}" ]; then
  echo "== fase 1: instalar (ISO por BIOS)"
  rm -f "$DISK" /tmp/ub1.log; truncate -s ${DISK_SIZE:-8G} "$DISK"
  timeout -s TERM ${T1:-1200} qemu-system-x86_64 -m $MEM -smp 2 -machine q35 -no-reboot -display none \
    -device ahci,id=ahci0 \
    -drive if=none,id=cd,format=raw,file=aurora-installer.iso,snapshot=on -device ide-hd,drive=cd,bus=ahci0.0,bootindex=0 \
    -drive if=none,id=hd,format=raw,file="$DISK" -device ide-hd,drive=hd,bus=ahci0.1 \
    -serial file:/tmp/ub1.log -monitor none &
  QP=$!
  for i in $(seq 1 ${T1:-1200}); do grep -aq "INSTALL_RC=" /tmp/ub1.log 2>/dev/null && break; sleep 1; done
  kill $QP 2>/dev/null || true; wait $QP 2>/dev/null || true
  grep -aq "aur.fw=bios" /tmp/ub1.log || { echo "FAIL: la ISO no arranco por BIOS"; exit 1; }
  grep -aq "INSTALL_RC=0" /tmp/ub1.log || { echo "FAIL: instalacion"; exit 1; }
fi
[ -z "${KEEP_INSTALLED:-}" ] || cp --sparse=always "$DISK" "$KEEP_INSTALLED"   # recien instalado, para otras pruebas
sfdisk -d "$DISK" | tee $W/table >/dev/null
st() { awk -v n="$DISK$1" '$1==n{for(i=1;i<=NF;i++) if($i=="start=") print $(i+1)}' $W/table | tr -d ,; }
P1=$(st 1); P2=$(st 2); [ -n "$P1" ] && [ -n "$P2" ] || { cat $W/table; echo "FAIL: tabla"; exit 1; }
ESP="$DISK@@$((P1 * 512))"; RIMG="$DISK?offset=$((P2 * 512))"
export MTOOLS_SKIP_CHECK=1
state() { mcopy -n -i "$ESP" ::/aurora/boot.state - 2>/dev/null | tr -d '\0' | grep . || echo "(vacio)"; }
rootput() { debugfs -w -R "rm $2" "$RIMG" >/dev/null 2>&1 || true; debugfs -w -R "write $1 $2" "$RIMG" >/dev/null; [ -z "$3" ] || debugfs -w -R "sif $2 mode $3" "$RIMG" >/dev/null; }
bootrun() {  # bootrun <script> <log> <marcador> <timeout>
  rm -f "$2"
  echo "sh /system/$1" > $W/boot-tests; rootput $W/boot-tests system/boot-tests
  timeout -s TERM "$4" qemu-system-x86_64 -m $MEM -smp 2 -machine q35 -no-reboot -display none -nic user,model=e1000e \
    -drive file="$DISK",format=raw,if=none,id=d -device ide-hd,drive=d,bus=ide.0 -serial file:"$2" -monitor none &
  local qp=$!
  for i in $(seq 1 "$4"); do grep -aq "$3" "$2" 2>/dev/null && break; sleep 1; done
  sleep 2; kill $qp 2>/dev/null || true; wait $qp 2>/dev/null || true
}
# La bateria del kernel (automatica en maquinas virtuales) usa la red y cortaba las descargas.
mcopy -n -i "$ESP" ::/aurora/aurora.conf "$W/conf"; sed -i 's/^cmdline=/cmdline=ktest=0 /' "$W/conf"; mcopy -o -i "$ESP" "$W/conf" ::/aurora/aurora.conf
echo "== preparar: aurora-update nuevo en la raiz; stage2 viejo (sin slots) en la ESP: $(dd if=$DISK bs=512 skip=$((P1+16)) count=120 2>/dev/null | grep -ac AURORA-SLOTS-1) marcadores"
rootput scripts/aurora-update usr/sbin/aurora-update 0100755
mcopy -n -i "$ESP" ::/aurora/kernel.elf $W/kernel.elf; mcopy -n -i "$ESP" ::/aurora/initrd.tar $W/initrd.tar
mdel -i "$ESP" ::/aurora/boot.state 2>/dev/null || true
[ "$VER" = t2 ] || echo "relleno $VER" >> $W/kernel.elf   # kernel distinto del instalado
if [ -n "${OLD_S2:-}" ]; then   # simula una instalacion con un stage2 antiguo (sin slots)
  echo "== poniendo el stage2 antiguo $OLD_S2 en la ESP"
  dd if="$OLD_S2" of="$DISK" bs=512 seek=$((P1 + 16)) conv=notrunc status=none
  NS=$(( ($(wc -c < "$OLD_S2") + 511) / 512 ))
  printf "$(printf '\\x%02x\\x%02x' $((NS & 255)) $((NS >> 8)))" | dd of="$DISK" bs=1 seek=$((0x1A8)) conv=notrunc status=none
  [ "$(dd if=$DISK bs=512 skip=$((P1+16)) count=120 2>/dev/null | grep -ac AURORA-SLOTS-1)" = 0 ] || { echo "FAIL: el stage2 antiguo ya tiene slots"; exit 1; }
fi
echo "== servidor: version $VER"
mkdir -p $W/sys2; cp -al sysroot/. $W/sys2/
cp scripts/aurora-update $W/sys2/usr/sbin/aurora-update.new; mv -f $W/sys2/usr/sbin/aurora-update.new $W/sys2/usr/sbin/aurora-update
scripts/mk-update-bundle.sh --sysroot $W/sys2 --out $W/out --version $VER --key "$KEY" --kernel $W/kernel.elf --initrd $W/initrd.tar \
  --loader-bios bootloader/bios/stage2.bin | tail -1
pkill -f "http.server $PORT" 2>/dev/null || true
( cd $W/out && python3 -m http.server $PORT >/dev/null 2>&1 & echo $! > $W/pid )
rm -rf $W/sys2
cat > $W/a1.sh <<EOT
echo UBT: a1 cmdline=\$(cat /proc/cmdline)
for i in \$(seq 90); do curl -fs --max-time 3 http://10.0.2.2:$PORT/channel.json >/dev/null && break; sleep 2; done
mkdir -p /data/etc; echo url=http://10.0.2.2:$PORT > /data/etc/aurora-update.conf
aurora-update apply --yes; echo UBT_APPLY_RC=\$?
echo UBT_DONE
EOT
cat > $W/a2.sh <<'EOT'
echo "UBT: a2 cmdline=$(cat /proc/cmdline)"
AURORA_UPDATE_CONFIRM_DELAY=1 aurora-update boot-check; r=$?
# El slot roto de la parte B no viene de una actualizacion: sin copia, al fallar solo se vuelve a este.
mv /data/update/backup /data/update/backup-t2; sync; echo UBT_BOOTCHECK_RC=$r
echo UBT_DONE
EOT
for f in a1 a2; do rootput $W/$f.sh system/$f.sh; done
echo "== A1: apply (instala stage2 nuevo + slot t2)"; bootrun a1.sh /tmp/ub-a1.log UBT_DONE 900
grep -a "UBT\|aurora-update\|cargador" /tmp/ub-a1.log | sed 's/^.*\] //' | head -20; echo "-- boot.state:"; state
grep -aq "UBT: a1 cmdline=.*aur.fw=bios" /tmp/ub-a1.log || { echo "FAIL: no arranco por BIOS"; exit 1; }
[ "$(dd if=$DISK bs=512 skip=$((P1+16)) count=120 2>/dev/null | grep -ac AURORA-SLOTS-1)" -ge 1 ] || { echo "FAIL: stage2 sin actualizar"; exit 1; }
state | grep -q "trial=$VER" || { echo "FAIL: A1 sin trial=$VER"; exit 1; }
echo "== A2: arranque de prueba + confirmacion"; bootrun a2.sh /tmp/ub-a2.log UBT_BOOTCHECK_RC 900
grep -a "slots:\|UBT" /tmp/ub-a2.log | sed 's/^.*\] //' | head; echo "-- boot.state:"; state
grep -a "UBT: a2" /tmp/ub-a2.log | grep -q "aur.slot=$VER aur.trial=1" || { echo "FAIL: el cargador BIOS no probo t2"; exit 1; }
state | grep -q "default=$VER" && ! state | grep -q "trial=" || { echo "FAIL: t2 no confirmado"; exit 1; }
echo "== B: slot con kernel roto"
mmd -i "$ESP" ::/aurora/slots/bad 2>/dev/null || true
echo "esto no es un ELF" > $W/bad.elf
mcopy -o -i "$ESP" $W/bad.elf ::/aurora/slots/bad/kernel.elf; mcopy -o -i "$ESP" $W/initrd.tar ::/aurora/slots/bad/initrd.tar
{ printf "default=$VER\ntrial=bad\ntries=0\n"; head -c 256 /dev/zero | tr '\0' '\n'; } | head -c 256 > $W/state; mcopy -o -i "$ESP" $W/state ::/aurora/boot.state
cat > $W/b.sh <<'EOT'
echo "UBT: b cmdline=$(cat /proc/cmdline)"
AURORA_UPDATE_CONFIRM_DELAY=1 aurora-update boot-check; echo UBT_BOOTCHECK_RC=$?
echo UBT_DONE
EOT
rootput $W/b.sh system/b.sh
for n in 1 2 3 4 5; do
  echo "-- intento $n"; bootrun b.sh /tmp/ub-b$n.log "UBT_BOOTCHECK_RC" 90
  state | tr '\n' ' '; echo
  grep -aq UBT_BOOTCHECK_RC /tmp/ub-b$n.log && break
done
grep -a "UBT: b" /tmp/ub-b$n.log | grep -q "aur.slotfailed=1" || { echo "FAIL: sin aur.slotfailed (intento $n)"; exit 1; }
state | grep -q "default=$VER" && ! state | grep -q "trial=\|failed=" || { echo "FAIL: estado final"; exit 1; }
e2fsck -fn "$RIMG" >/dev/null || { echo "FAIL: e2fsck"; exit 1; }
echo "PASS: aurora-update con BIOS (stage2 nuevo, slots, fallback)"
