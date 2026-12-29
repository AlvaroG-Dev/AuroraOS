#!/bin/bash
# Arranca en QEMU un initrd minimo cuyo /usr/bin/init es un programa estatico de
# pruebas y espera su marca de fin. Requiere kernel/kernel.elf y BOOTX64.EFI
# (make -C kernel; make bootloader-efi).
#   tests/perf/run.sh                        rendimiento de memoria y esperas
#   PROG=tests/perf/x.c DONE=MARCA run.sh    otro programa
#   ICOUNT=1 SMP=1 run.sh    el reloj cuenta instrucciones: repetible, sin ruido
#   BENCH=mwip               partes: memoria, esperas, ociosas, /proc/aurora-prof
#   DISK=1 PROG=tests/perf/disk_bench.c      con un disco ext4 en /dev/sdb;
#                            BENCH=tpme: tarfs, /proc, tmpfs, ext4
set -e
cd "$(dirname "$0")/../.."
PROG=${PROG:-tests/perf/mem_wait_bench.c}
DONE=${DONE:-BENCH-FIN}
SMP=${SMP:-4}
KERNEL=${KERNEL:-kernel/kernel.elf}
W=${WORK:-$(mktemp -d /tmp/perf_run.XXXXXX)}
mkdir -p "$W/root/usr/bin" "$W/root/tmp"
gcc -O2 -static -pthread ${BENCH:+-DBENCH_DEF="\"$BENCH\""} -o "$W/root/usr/bin/init" "$PROG"
[ -n "$DISK" ] && { mkdir -p "$W/root/d" "$W/root/mnt" "$W/root/proc"; for i in $(seq 1000); do echo $i > "$W/root/d/f$i"; done; }
tar --format=ustar --owner=0 --group=0 -cf "$W/initrd.tar" -C "$W/root" .
IMG="$W/efi.img"
dd if=/dev/zero of="$IMG" bs=1M count=64 status=none
mkfs.fat -F 16 -n EFIBOOT "$IMG" >/dev/null
mmd -i "$IMG" ::/EFI ::/EFI/BOOT ::/aurora
mcopy -i "$IMG" bootloader/efi/BOOTX64.EFI ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$IMG" "$KERNEL" ::/aurora/kernel.elf
mcopy -i "$IMG" "$W/initrd.tar" ::/aurora/initrd.tar
printf 'kernel=\\kernel.elf\ncmdline=%s\n' "${CMDLINE:-lkpi.auto=off}" > "$W/aurora.conf"
mcopy -i "$IMG" "$W/aurora.conf" ::/aurora/aurora.conf
cp /usr/share/OVMF/OVMF_VARS_4M.fd "$W/vars.fd"
EXTRA=()
if [ -n "$DISK" ]; then
  rm -f "$W/ext4.img"; truncate -s 512M "$W/ext4.img"
  mke2fs -q -t ext4 -b 4096 "$W/ext4.img"
  EXTRA=(-drive file="$W/ext4.img",format=raw,if=ide)
fi
ACC="-accel tcg"
[ -n "$ICOUNT" ] && ACC="-accel tcg,thread=single -icount shift=0,sleep=off"
timeout "${TMO:-300}" qemu-system-x86_64 \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
  -drive if=pflash,format=raw,file="$W/vars.fd" \
  -m "${MEM:-1536}" -smp "$SMP" $ACC -machine q35 -display none -no-reboot \
  -drive file="$IMG",format=raw,if=ide "${EXTRA[@]}" -serial file:"$W/serial.log" &
Q=$!
trap 'kill $Q 2>/dev/null || true' EXIT
while kill -0 $Q 2>/dev/null; do
  sleep 1
  grep -aq "$DONE\|KERNEL PANIC" "$W/serial.log" 2>/dev/null && { sleep 1; break; }
done
grep -a "${SHOW:-BENCH\|IDLE\|PANIC\|MUTEX-STALL\|shootdown atas\|\[PF\]}" "$W/serial.log" | cut -c1-200
echo "log: $W/serial.log"
grep -aq "$DONE" "$W/serial.log"
