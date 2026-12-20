#!/bin/bash
# Prueba aurora-disk (gestor de discos) en QEMU: arranca la ISO instaladora con un disco
# virtual vacio, ejecuta tests/installer/disktest-guest.sh y comprueba el resultado en el host.
# Uso: tests/installer/run_disk_test.sh   (SKIP_BUILD=1 reutiliza la ISO)
set -e
cd "$(dirname "$0")/../.."
L=/tmp/disk1.log; DISK=build/disk-test.img
if [ -z "${SKIP_BUILD:-}" ]; then
  cp tests/installer/disktest-guest.sh sysroot/system/disktest-guest.sh
  echo 'bash /system/disktest-guest.sh' > sysroot/system/boot-tests
  trap 'rm -f sysroot/system/boot-tests sysroot/system/disktest-guest.sh' EXIT
  SKIP_ENV=1 make installer-iso > /tmp/disk-build.log 2>&1 || { tail -20 /tmp/disk-build.log; exit 1; }
  rm -f sysroot/system/boot-tests sysroot/system/disktest-guest.sh; trap - EXIT
fi
rm -f "$DISK" "$L"; truncate -s 2G "$DISK"
cp /usr/share/OVMF/OVMF_VARS_4M.fd build/inst_vars.fd
timeout -s TERM ${T1:-1200} qemu-system-x86_64 -m ${QEMU_MEM:-4G} -smp 2 -machine q35 -no-reboot -display none \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd -drive if=pflash,format=raw,file=build/inst_vars.fd \
  -device ahci,id=ahci0 -drive if=none,id=cd,format=raw,file=aurora-installer.iso,snapshot=on -device ide-hd,drive=cd,bus=ahci0.0 \
  -drive if=none,id=hd,format=raw,file="$DISK" -device ide-hd,drive=hd,bus=ahci0.1 -serial file:$L -monitor none &
QP=$!
for i in $(seq 1 ${T1:-1200}); do grep -aq "DT: DONE" $L 2>/dev/null && break; sleep 1; done
kill $QP 2>/dev/null || true; wait $QP 2>/dev/null || true
grep -a "DT: " $L | sed 's/^.*DT: /DT: /'
grep -aq "DT: DONE" $L || { echo "FAIL: no termino"; exit 1; }
if grep -aq "DT: FAIL" $L; then echo "FAIL: hay pasos fallidos"; exit 1; fi
echo "== host: tabla final y e2fsck"
fdisk -l "$DISK" | tail -8
START=$(fdisk -l -o Start "$DISK" | awk '/^[0-9]/{print $1; exit}'); [ -n "$START" ] || START=$(fdisk -l -o Start "$DISK" | tail -5 | awk '/^[0-9]+$/{print; exit}')
e2fsck -fn "$DISK?offset=$((2048 * 512))" || { echo "FAIL: e2fsck sdb1"; exit 1; }
echo "PASS: gestor de discos"
