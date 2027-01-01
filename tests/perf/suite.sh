#!/bin/bash
# Pruebas de tests/compat (y otras) en una sola maquina QEMU, sin el initrd grande.
#   tests/perf/suite.sh mm_wine shmap futex_sync ...    nombres o rutas .c
#   DISK=1   anade un disco ext2 en /mnt (DISK=ext4: ext4 con journal), que al
#            acabar se desmonta y se repasa con e2fsck; JSIZE=8  journal de 8 MiB
#            (con el de 4 por omision no se aplazan las escrituras); DSIZE=16G; IOPS=150  como un
#            disco duro; TREE=1  con un arbol de ficheros;  SWAP=64  swap de 64 MiB
# KERNEL, SMP, MEM, TMO y WORK como en run.sh.
set -e
cd "$(dirname "$0")/../.."
W=${WORK:-$(mktemp -d /tmp/suite.XXXXXX)}
rm -rf "$W/root"; mkdir -p "$W/root/usr/bin" "$W/root/tmp" "$W/root/t" "$W/root/etc" "$W/root/mnt"
i=10
for t in "$@"; do
  f=$t; [ -f "$f" ] || f=tests/compat/${t}_test.c
  X=""; [[ "$t" == *wow64* ]] && X="-O1 -fno-stack-protector -no-pie"
  gcc -O2 $X $CFLAGS_T -w -static -pthread -o "$W/root/t/$i-$(basename "$f" .c)" "$f"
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
  if [ -n "$TREE" ]; then # 2400 ficheros en 40 directorios (hdd_bench.c)
    for d in $(seq -w 0 39); do
      mkdir -p "$W/disk/arbol/d$d"
      for f in $(seq -w 0 59); do echo "$d $f" > "$W/disk/arbol/d$d/fichero-0$f.txt"; done
    done
  fi
  rm -f "$W/ext2.img"; truncate -s "${DSIZE:-128M}" "$W/ext2.img"
  [ "$DISK" = ext4 ] && T=ext4 || T=ext2
  mke2fs -q -t $T -b 4096 ${JSIZE:+-J size=$JSIZE} -d "$W/disk" "$W/ext2.img"
  EXTRA=(-drive file="$W/ext2.img",format=raw,if=ide${IOPS:+,throttling.iops-total=$IOPS})
  if [ -n "$LOGW" ]; then # registro de escrituras (tests/ext2/crash_log_check.py)
    cp "$W/ext2.img" "$W/base.img"; : > "$W/log.img"
    EXTRA=(-blockdev "driver=blklogwrites,node-name=lw,log-sector-size=512,file.driver=raw,file.file.driver=file,file.file.filename=$W/ext2.img,log.driver=raw,log.file.driver=file,log.file.filename=$W/log.img" -device ide-hd,drive=lw,bus=ide.1)
  fi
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
if [ -n "$DISK" ]; then
  kill $Q 2>/dev/null || true; wait $Q 2>/dev/null || true
  e2fsck -fn "$W/ext2.img" > "$W/fsck.txt" 2>&1 && echo "e2fsck bien" || { tail -15 "$W/fsck.txt"; exit 1; }
fi
grep -aq "SUITE-FIN 0 " "$W/serial.log"
