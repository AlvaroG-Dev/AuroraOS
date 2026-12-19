#!/bin/bash
# Prueba del menu del cargador UEFI y del arranque en cadena de otro .efi (OVMF, sin ISO).
# Disco GPT con una ESP FAT32: BOOTX64.EFI (nuestro) + kernel + initrd + aurora.conf con
# entry=... + un "otro sistema" EFI falso que escribe un marcador por COM1.
set -e
cd "$(dirname "$0")/../.."
IMG=build/uefi-menu-test.img; L=/tmp/uefi-l; MON=/tmp/uefi-mon.sock
make -C bootloader/efi >/dev/null 2>&1 || make -C bootloader/efi 2>&1 | tail -5
clang -target x86_64-pc-windows-msvc -ffreestanding -fno-stack-protector -fshort-wchar -mno-red-zone \
  -mno-stack-arg-probe -O2 -c tests/bios/fake-os.c -o /tmp/fake-os.o
lld-link -subsystem:efi_application -entry:efi_main -nodefaultlib -dll -filealign:512 /tmp/fake-os.o -out:/tmp/FAKEOS.EFI
rm -f "$IMG"; truncate -s 1G "$IMG"
sgdisk -o -n 1:2048:+600M -t 1:ef00 "$IMG" >/dev/null
P=$((2048*512)); export MTOOLS_SKIP_CHECK=1
mkfs.fat -F 32 -n AURORAESP --offset 2048 "$IMG" 614400 >/dev/null
E="$IMG@@$P"
mmd -i "$E" ::/EFI ::/EFI/BOOT ::/EFI/fake ::/aurora
mcopy -i "$E" bootloader/efi/BOOTX64.EFI ::/EFI/BOOT/BOOTX64.EFI
mcopy -i "$E" /tmp/FAKEOS.EFI ::/EFI/fake/fake.efi
mcopy -i "$E" kernel/kernel.elf ::/aurora/kernel.elf
mcopy -i "$E" build/boot-initrd.tar ::/aurora/initrd.tar
cat > /tmp/aurora-uefi.conf <<'EOC'
kernel=\aurora\kernel.elf
cmdline=aur.skip=*:*
timeout=10
entry=Linux (GRUB)|mbr:/aurora/oldmbr.bin
entry=Fake OS|efi:\EFI\fake\fake.efi
EOC
mcopy -i "$E" /tmp/aurora-uefi.conf ::/aurora/aurora.conf
run() {
  local log=$1; shift
  rm -f "$log" $MON; cp /usr/share/OVMF/OVMF_VARS_4M.fd /tmp/uefi-vars.fd
  qemu-system-x86_64 -m 2G -machine q35 -no-reboot -display none -serial file:$log \
    -monitor unix:$MON,server,nowait \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd -drive if=pflash,format=raw,file=/tmp/uefi-vars.fd \
    -drive file="$IMG",format=raw,if=none,id=d -device ide-hd,drive=d,bus=ide.0 &
  QP=$!
  for a in "$@"; do
    case $a in
      sleep:*) sleep ${a#sleep:} ;;
      key:*) echo "sendkey ${a#key:}" | nc -U -q1 $MON >/dev/null 2>&1 || true ;;
    esac
  done
  kill $QP 2>/dev/null || true; wait $QP 2>/dev/null || true
}
echo "== 1: cuenta atras -> AuroraOS"
sed -i 's/^timeout=10/timeout=4/' /tmp/aurora-uefi.conf; mcopy -o -i "$E" /tmp/aurora-uefi.conf ::/aurora/aurora.conf
run $L.1 sleep:45
grep -aq "\[BOOT\] Kernel:" $L.1 || { echo "FAIL: no cargo el kernel"; tail -15 $L.1; exit 1; }
grep -aq "EFI-FAKE" $L.1 && { echo "FAIL: arranco el otro sistema solo"; exit 1; }
echo "== 2: elegir la entrada EFI (2 veces abajo: la 1a es del BIOS y se ignora)"
sed -i 's/^timeout=4/timeout=20/' /tmp/aurora-uefi.conf; mcopy -o -i "$E" /tmp/aurora-uefi.conf ::/aurora/aurora.conf
run $L.2 sleep:12 key:down sleep:1 key:ret sleep:8
grep -aq "EFI-FAKE: OTRO-SISTEMA-ARRANCADO" $L.2 || { echo "FAIL: no arranco el otro sistema EFI"; tail -15 $L.2; exit 1; }
echo "PASS: menu UEFI + arranque en cadena"
