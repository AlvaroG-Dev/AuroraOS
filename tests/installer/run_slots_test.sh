#!/bin/bash
# Prueba E2E de los slots A/B de aurora-update (U1) en QEMU/UEFI, sobre el disco
# instalado por run_update_test.sh (build/upd-test.img; hay que haberlo ejecutado antes).
#   A) apply instala kernel+initrd nuevos en \aurora\slots\<v>\ y deja trial=; el
#      siguiente arranque prueba el slot (aur.trial=1) y boot-check lo confirma.
#   B) un slot con kernel roto: el cargador lo intenta 3 veces y vuelve al anterior
#      (aur.slotfailed=1); boot-check limpia el estado.
# Uso: KEY=/tmp/testkey.pem tests/installer/run_slots_test.sh
set -e
cd "$(dirname "$0")/../.."
KEY=${KEY:-/tmp/testkey.pem}; PORT=${PORT:-8766}; MEM=${QEMU_MEM:-4G}
DISK=build/upd-test.img; W=$(mktemp -d)
trap 'kill $(cat $W/pid 2>/dev/null) 2>/dev/null; rm -rf $W' EXIT
[ -f "$DISK" ] || { echo "falta $DISK: ejecuta antes tests/installer/run_update_test.sh"; exit 1; }
P1=$(sgdisk -i 1 "$DISK" | awk '/^First sector/{print $3}'); ESP="$DISK@@$((P1 * 512))"
P2=$(sgdisk -i 2 "$DISK" | awk '/^First sector/{print $3}'); RIMG="$DISK?offset=$((P2 * 512))"
COMMON="-m $MEM -smp 2 -machine q35 -no-reboot -display none -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd -drive if=pflash,format=raw,file=build/slots_vars.fd -nic user,model=e1000e -device ahci,id=ahci0 -drive if=none,id=hd,format=raw,file=$DISK -device ide-hd,drive=hd,bus=ahci0.0 -monitor none"
cp /usr/share/OVMF/OVMF_VARS_4M.fd build/slots_vars.fd
pad() { { cat; head -c 256 /dev/zero | tr '\0' '\n'; } | head -c 256; }
state() { mcopy -n -i "$ESP" ::/aurora/boot.state - 2>/dev/null | tr -d '\0' | grep . || echo "(vacio)"; }
rootput() { debugfs -w -R "rm $2" "$RIMG" >/dev/null 2>&1 || true; debugfs -w -R "write $1 $2" "$RIMG" >/dev/null; [ -z "$3" ] || debugfs -w -R "sif $2 mode $3" "$RIMG" >/dev/null; }
bootrun() {  # bootrun <script-en-/system> <log> <marcador> <timeout>
  rm -f "$2"
  echo "sh /system/$1" > $W/boot-tests; rootput $W/boot-tests system/boot-tests
  timeout -s TERM "$4" qemu-system-x86_64 $COMMON -serial file:"$2" &
  local qp=$!
  for i in $(seq 1 "$4"); do grep -aq "$3" "$2" 2>/dev/null && break; sleep 1; done
  sleep 2; kill $qp 2>/dev/null || true; wait $qp 2>/dev/null || true
}
echo "== preparar: cargador con slots + aurora-update nuevo en el disco"
mcopy -o -i "$ESP" bootloader/efi/BOOTX64.EFI ::/EFI/BOOT/BOOTX64.EFI
grep -aq AURORA-SLOTS-1 bootloader/efi/BOOTX64.EFI
rootput scripts/aurora-update usr/sbin/aurora-update 0100755
mcopy -n -i "$ESP" ::/aurora/kernel.elf $W/kernel.elf; mcopy -n -i "$ESP" ::/aurora/initrd.tar $W/initrd.tar
mdel -i "$ESP" ::/aurora/boot.state 2>/dev/null || true
echo "== servidor: version t2 con kernel+initrd (copias de los instalados)"
mkdir -p $W/sys2; cp -al sysroot/. $W/sys2/
cp scripts/aurora-update $W/sys2/usr/sbin/aurora-update.new; mv -f $W/sys2/usr/sbin/aurora-update.new $W/sys2/usr/sbin/aurora-update
scripts/mk-update-bundle.sh --sysroot $W/sys2 --out $W/out --version t2 --key "$KEY" --kernel $W/kernel.elf --initrd $W/initrd.tar | tail -1
pkill -f "http.server $PORT" 2>/dev/null || true
( cd $W/out && python3 -m http.server $PORT >/dev/null 2>&1 & echo $! > $W/pid )
rm -rf $W/sys2
cat > $W/a1.sh <<EOT
echo SLT: a1
for i in \$(seq 90); do curl -fs --max-time 3 http://10.0.2.2:$PORT/channel.json >/dev/null && break; sleep 2; done
mkdir -p /data/etc; echo url=http://10.0.2.2:$PORT > /data/etc/aurora-update.conf
aurora-update apply --yes; echo SLT_APPLY_RC=\$?
echo SLT_DONE
EOT
cat > $W/a2.sh <<'EOT'
echo "SLT: a2 cmdline=$(cat /proc/cmdline)"
AURORA_UPDATE_CONFIRM_DELAY=1 aurora-update boot-check; echo SLT_BOOTCHECK_RC=$?
echo SLT_DONE
EOT
for f in a1 a2; do rootput $W/$f.sh system/$f.sh; done
echo "== A1: apply"; bootrun a1.sh /tmp/slt-a1.log SLT_DONE 700
grep -a "SLT\|aurora-update" /tmp/slt-a1.log | sed 's/^.*\] //' | head; echo "-- boot.state:"; state
state | grep -q "trial=t2" || { echo "FAIL: A1 sin trial=t2"; exit 1; }
mdir -i "$ESP" ::/aurora/slots/t2 | grep -qi kernel || { echo "FAIL: slot t2 no copiado"; exit 1; }
echo "== A2: arranque de prueba + confirmacion"; bootrun a2.sh /tmp/slt-a2.log SLT_BOOTCHECK_RC 700
grep -a "slots:\|SLT\|CONFIRMADO" /tmp/slt-a2.log | sed 's/^.*\] //' | head; echo "-- boot.state:"; state
grep -aq "prueba del slot t2" /tmp/slt-a2.log || { echo "FAIL: el cargador no probo t2"; exit 1; }
state | grep -q "default=t2" && ! state | grep -q "trial=" || { echo "FAIL: t2 no confirmado"; exit 1; }
echo "== B: slot con kernel roto"
mmd -i "$ESP" ::/aurora/slots/bad 2>/dev/null || true
echo "esto no es un ELF" > $W/bad.elf
mcopy -o -i "$ESP" $W/bad.elf ::/aurora/slots/bad/kernel.elf; mcopy -o -i "$ESP" $W/initrd.tar ::/aurora/slots/bad/initrd.tar
printf 'default=t2\ntrial=bad\ntries=0\n' | pad > $W/state; mcopy -o -i "$ESP" $W/state ::/aurora/boot.state
cat > $W/b.sh <<'EOT'
echo "SLT: b cmdline=$(cat /proc/cmdline)"
AURORA_UPDATE_CONFIRM_DELAY=1 aurora-update boot-check; echo SLT_BOOTCHECK_RC=$?
echo SLT_DONE
EOT
rootput $W/b.sh system/b.sh
for n in 1 2 3 4 5; do
  echo "-- intento $n"; bootrun b.sh /tmp/slt-b$n.log "SLT_BOOTCHECK_RC\|Fallo al cargar kernel\|Kernel no encontrado" 60
  grep -a "slots:" /tmp/slt-b$n.log | sed 's/^.*\] //' | head -3; state | tr '\n' ' '; echo
  grep -aq SLT_BOOTCHECK_RC /tmp/slt-b$n.log && break
done
grep -aq "NO arranco bien" /tmp/slt-b$n.log || { echo "FAIL: no volvio al slot anterior"; exit 1; }
grep -a "cmdline=" /tmp/slt-b$n.log | grep -q "aur.slotfailed=1" || { echo "FAIL: sin aur.slotfailed"; exit 1; }
state | grep -q "default=t2" && ! state | grep -q "trial=\|failed=" || { echo "FAIL: estado final"; exit 1; }
echo "== C: servicio (daemon) atiende ordenes del panel"
cat > $W/c.sh <<'EOT'
echo SLT: c
for i in $(seq 90); do curl -fs --max-time 3 http://10.0.2.2:PORT/channel.json >/dev/null && break; sleep 2; done
echo url=http://10.0.2.2:PORT > /data/etc/aurora-update.conf
AURORA_UPDATE_TICK=1 AURORA_UPDATE_FIRST_DELAY=99999 AURORA_UPDATE_CONFIRM_DELAY=1 aurora-update daemon &
sleep 4
echo check > /run/aurora-update/cmd
for i in $(seq 40); do st=$(cut -d'|' -f1 /run/aurora-update/status); case $st in uptodate|available|error) break ;; esac; sleep 1; done
echo "SLT_DAEMON_STATE=$(cat /run/aurora-update/status)"
echo SLT_DONE
EOT
sed -i "s/PORT/$PORT/g" $W/c.sh; rootput $W/c.sh system/c.sh
bootrun c.sh /tmp/slt-c.log SLT_DONE 400
grep -a "SLT_DAEMON_STATE" /tmp/slt-c.log | sed 's/^.*\] //'
grep -aq "SLT_DAEMON_STATE=\(uptodate\|available\)" /tmp/slt-c.log || { echo "FAIL: daemon"; exit 1; }
START=$P2; e2fsck -fn "$RIMG" >/dev/null || { echo "FAIL: e2fsck"; exit 1; }
echo "PASS: slots A/B"
