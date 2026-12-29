#!/bin/bash
# Pruebas de tests/compat (y otras) en una sola maquina QEMU, sin el initrd grande.
#   tests/perf/suite.sh mm_wine shmap futex_sync ...    nombres o rutas .c
#   DISK=1   anade un disco ext2 en /mnt;  SWAP=64  con 64 MiB de swap
# KERNEL, SMP, MEM, TMO y WORK como en run.sh.
set -e
cd "$(dirname "$0")/../.."
W=${WORK:-$(mktemp -d /tmp/suite.XXXXXX)}
rm -rf "$W/root"; mkdir -p "$W/root/usr/bin" "$W/root/tmp" "$W/root/t" "$W/root/etc" "$W/root/mnt"
i=10
for t in "$@"; do
  f=$t; [ -f "$f" ] || f=tests/compat/${t}_test.c
  X=""; [[ "$t" == *wow64* ]] && X="-O1 -fno-stack-protector -no-pie"
  gcc -O2 $X -w -static -pthread -o "$W/root/t/$i-$(basename "$f" .c)" "$f"
  i=$((i+1))
done
gcc -O2 -w -static -o "$W/root/usr/bin/init" tests/perf/suite_init.c
tar --format=ustar --owner=0 --group=0 -cf "$W/initrd.tar" -C "$W/root" .
IMG="$W/efi.img"
truncate -s 64M "$IMG"
mkfs.fat -F 16 -n EFIBOOT "$IMG" >/dev/null
mmd -i "$IMG" ::/EFI ::/EFI/BOOT ::/aurora
mcopy -i "$IMG" bootloader/efi/BOOTX64.EFI ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$IMG" "${KERNEL:-kernel/kernel.elf}" ::/aurora/kernel.elf
mcopy -i "$IMG" "$W/initrd.tar" ::/aurora/initrd.tar
printf 'kernel=\\kernel.elf\ncmdline=%s\n' "${CMDLINE:-lkpi.auto=off}" > "$W/aurora.conf"
mcopy -i "$IMG" "$W/aurora.conf" ::/aurora/aurora.conf
cp /usr/share/OVMF/OVMF_VARS_4M.fd "$W/vars.fd"
EXTRA=()
if [ -n "$SWAP" ]; then # un disco entero de swap
  rm -f "$W/swap.img"; truncate -s "${SWAP}M" "$W/swap.img"
  /sbin/mkswap "$W/swap.img" >/dev/null 2>&1
fi
if [ -n "$DISK" ]; then
  mkdir -p "$W/disk"; head -c 6000000 /dev/urandom > "$W/disk/datos.bin"
  rm -f "$W/ext2.img"; truncate -s 128M "$W/ext2.img"
  mke2fs -q -t ext2 -b 4096 -d "$W/disk" "$W/ext2.img"
  EXTRA=(-drive file="$W/ext2.img",format=raw,if=ide)
fi
[ -n "$SWAP" ] && EXTRA+=(-drive file="$W/swap.img",format=raw,if=ide)
rm -f "$W/serial.log"
timeout "${TMO:-560}" qemu-system-x86_64 \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
  -drive if=pflash,format=raw,file="$W/vars.fd" \
  -m "${MEM:-1536}" -smp "${SMP:-4}" -accel tcg -machine q35 -display none -no-reboot \
  -drive file="$IMG",format=raw,if=ide "${EXTRA[@]}" -serial file:"$W/serial.log" &
Q=$!
trap 'kill $Q 2>/dev/null || true' EXIT
while kill -0 $Q 2>/dev/null; do
  sleep 1
  grep -aq "SUITE-FIN\|KERNEL PANIC" "$W/serial.log" 2>/dev/null && { sleep 1; break; }
done
grep -a "${SHOW:-SUITE\|FALL\|FAIL\|PANIC\|MUTEX-STALL\|shootdown atas\|Fault\|SIG 11}" "$W/serial.log" | grep -av '\[TEST\] FAIL' | cut -c1-200 || true
echo "log: $W/serial.log"
grep -aq "SUITE-FIN 0 " "$W/serial.log"
