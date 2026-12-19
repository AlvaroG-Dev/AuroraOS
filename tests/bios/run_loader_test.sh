#!/bin/bash
# Prueba del cargador BIOS (stage1 parcheado + stage2 en el area reservada FAT16 +
# menu + arranque en cadena de un "otro sistema" con codigo de MBR propio). No necesita
# la ISO: monta el disco a mano igual que aurora-install. Requiere nasm, sfdisk, mtools.
# Uso: tests/bios/run_loader_test.sh   (compila bootloader/bios; usa kernel/kernel.elf)
set -e
cd "$(dirname "$0")/../.."
IMG=build/bios-loader-test.img; L=/tmp/bios-l; MON=/tmp/bios-mon.sock
make -C bootloader/bios >/dev/null 2>&1 || make -C bootloader/bios 2>&1 | tail -5
nasm -f bin tests/bios/fake-os-mbr.asm -o /tmp/fake-os-mbr.bin
rm -f "$IMG"; truncate -s 1G "$IMG"
# p1 = "otro sistema" (Linux, 256 MiB); p2 = particion de arranque de Aurora (FAT16, 300 MiB)
printf 'label: dos\nstart=2048, size=262144, type=83\nstart=264192, size=614400, type=ef\n' | sfdisk -q "$IMG"
dd if=/tmp/fake-os-mbr.bin of="$IMG" bs=446 count=1 conv=notrunc status=none   # codigo del otro sistema
PSTART=264192
cp "$IMG" /tmp/bios-mbr-before.img
dd if="$IMG" bs=512 count=1 of=/tmp/bios-mbr-cur.bin status=none
# --- instalar como aurora-install: FAT16 con area reservada, stage2 en +16, conf y MBR parcheado
mkfs.fat -F 16 -s 32 -R 160 -n AURORAESP --offset $PSTART "$IMG" 307200 >/dev/null
S2=bootloader/bios/stage2.bin; SZ=$(stat -c%s $S2); NS=$(( (SZ + 511) / 512 ))
dd if=$S2 of="$IMG" bs=512 seek=$((PSTART + 16)) conv=notrunc status=none
export MTOOLS_SKIP_CHECK=1
mmd -i "$IMG@@$((PSTART*512))" ::/aurora
mcopy -i "$IMG@@$((PSTART*512))" kernel/kernel.elf ::/aurora/kernel.elf
mcopy -i "$IMG@@$((PSTART*512))" build/boot-initrd.tar ::/aurora/initrd.tar
head -c 446 /tmp/fake-os-mbr.bin > /tmp/oldmbr.bin
mcopy -i "$IMG@@$((PSTART*512))" /tmp/oldmbr.bin ::/aurora/oldmbr.bin
cat > /tmp/aurora.conf <<'EOC'
kernel=\aurora\kernel.elf
cmdline=aur.skip=*:*
timeout=10
entry=Linux (GRUB)|mbr:/aurora/oldmbr.bin
EOC
mcopy -i "$IMG@@$((PSTART*512))" /tmp/aurora.conf ::/aurora/aurora.conf
python3 - "$IMG" $((PSTART + 16)) $NS $PSTART 614400 <<'EOP'
import sys, struct
img, s2lba, ns, pstart, psz = sys.argv[1], *map(int, sys.argv[2:])
mbr = bytearray(open('bootloader/bios/stage1_mbr.bin','rb').read())
cur = open('/tmp/bios-mbr-cur.bin','rb').read()
mbr[440:512] = cur[440:512]
mbr[0x1A4:0x1A8] = struct.pack('<I', s2lba)
mbr[0x1A8:0x1AA] = struct.pack('<H', ns)
mbr[0x1AA:0x1AE] = struct.pack('<I', pstart)
mbr[0x1AE:0x1B2] = struct.pack('<I', psz)
mbr[0x1B2] = 2
assert mbr[0x1A0:0x1A4] == b'AURB' and mbr[510:512] == b'\x55\xaa'
with open(img,'r+b') as f:
    f.seek(0); f.write(mbr)
EOP
run() {  # $1 = log; resto = acciones por monitor tras N s ("sleep:ARG" o "key:ARG")
  local log=$1; shift
  rm -f "$log" $MON
  qemu-system-x86_64 -m 1G -machine q35 -no-reboot -display none -serial file:$log \
    -monitor unix:$MON,server,nowait -drive file="$IMG",format=raw,if=none,id=d -device ide-hd,drive=d,bus=ide.0 &
  QP=$!
  for a in "$@"; do
    case $a in
      sleep:*) sleep ${a#sleep:} ;;
      key:*) echo "sendkey ${a#key:}" | nc -U -q1 $MON >/dev/null 2>&1 || true ;;
    esac
  done
  kill $QP 2>/dev/null || true; wait $QP 2>/dev/null || true
}
echo "== 1: sin tocar nada arranca AuroraOS tras la cuenta atras"
run $L.1 sleep:40
grep -aq "saltando al kernel" $L.1 || { echo "FAIL: no salto al kernel"; tail -20 $L.1; exit 1; }
grep -aq "GRUB-FAKE" $L.1 && { echo "FAIL: arranco el otro sistema solo"; exit 1; }
echo "== 2: bajar + Intro arranca el otro sistema"
run $L.2 sleep:3 key:down sleep:1 key:ret sleep:6
grep -aq "GRUB-FAKE: OTRO-SISTEMA-ARRANCADO" $L.2 || { echo "FAIL: no arranco el otro sistema"; tail -20 $L.2; exit 1; }
grep -aq "saltando al kernel" $L.2 && { echo "FAIL: arranco Aurora"; exit 1; }
echo "PASS: cargador BIOS (menu + cadena)"
