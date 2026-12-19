#!/bin/bash
# Prueba E2E del instalador junto a otro sistema, arrancando por BIOS (SeaBIOS):
#  - disco DOS con 4 particiones: "Linux" falso (ext4 con datos), swap, una particion vacia
#    (la que Alvaro reserva para AuroraOS) y otro sistema FAT con datos; el MBR lleva un
#    cargador falso que escribe un marcador por COM1 (hace de GRUB de Kali).
#  - 1) la ISO (arrancada por BIOS) instala con --region + --replace (tabla casi llena =>
#       extendida + 3 logicas); 2) el disco solo: sale el menu y arranca AuroraOS;
#       3) el disco solo con "abajo + Intro": arranca el otro sistema.
#  - Se comprueba que las otras particiones quedan intactas (hash) y e2fsck de la raiz nueva.
# Uso: tests/bios/run_install_bios_test.sh   (SKIP_BUILD=1 reutiliza la ISO; reconstruir si cambian los sectores)
set -e
cd "$(dirname "$0")/../.."
IMG=build/bios-install-test.img; L1=/tmp/bi1.log; L2=/tmp/bi2.log; L3=/tmp/bi3.log; MON=/tmp/bi-mon.sock
P3S=2623488; P3Z=16777216; P3E=$((P3S + P3Z - 1))
nasm -f bin tests/bios/fake-os-mbr.asm -o /tmp/fake-os-mbr.bin
rm -f "$IMG"; truncate -s 12G "$IMG"
# p2 = extendida (como la de Kali) con una logica "swap" dentro; p3 = vacia justo despues
printf 'label: dos\nstart=2048, size=2097152, type=83\nstart=2099200, size=524288, type=5\nstart=%s, size=%s, type=83\nstart=%s, size=262144, type=b\nstart=2101248, size=520192, type=82\n' \
  $P3S $P3Z $((P3S + P3Z)) | sfdisk -q "$IMG"
dd if=/tmp/fake-os-mbr.bin of="$IMG" bs=446 count=1 conv=notrunc status=none
# datos de los "otros sistemas"
head -c 200M /dev/urandom > /tmp/bi-p1.dat
mke2fs -q -F -t ext4 -L FAKEKALI -E offset=$((2048*512)) "$IMG" 1000000 >/dev/null 2>&1 || mke2fs -q -F -t ext4 -L FAKEKALI -E offset=$((2048*512)) "$IMG" 1000M
e2cp=$(command -v e2cp || true)
dd if=/dev/urandom of="$IMG" bs=512 seek=2101248 count=2048 conv=notrunc status=none          # swap: basura
mkfs.fat -F 32 -n FAKEWIN --offset $((P3S + P3Z)) "$IMG" 130000 >/dev/null 2>&1
export MTOOLS_SKIP_CHECK=1
echo "datos-windows-falsos" > /tmp/bi-w.txt; mcopy -i "$IMG@@$(( (P3S + P3Z) * 512 ))" /tmp/bi-w.txt ::/W.TXT
sum_part() { dd if="$IMG" bs=512 skip=$1 count=$2 status=none | sha1sum | cut -d' ' -f1; }
H1=$(sum_part 2048 2097152); H2=$(sum_part 2101248 520192); H4=$(sum_part $((P3S + P3Z)) 262144)
if [ -z "${SKIP_BUILD:-}" ]; then
  cat > sysroot/system/boot-tests <<EOT
echo '\$6\$aurorasalt\$0000000000000000000000000000000000000000000000000000000000000000000000000000000000000' > /run/h.txt
cat /proc/cmdline > /dev/kmsg
aurora-install --plan --disk /dev/sdb --region $P3S:$P3E > /dev/kmsg 2>&1
aurora-install --probe --disk /dev/sdb > /dev/kmsg 2>&1
aurora-install --disk /dev/sdb --region $P3S:$P3E --replace /dev/sdb3 --yes --no-reboot --user prueba --hash-file /run/h.txt --hostname equipo-prueba --no-autologin > /dev/kmsg 2>&1; echo INSTALL_RC=\$? > /dev/kmsg
aurora-disk list > /dev/kmsg 2>&1
fdisk -l /dev/sdb > /dev/kmsg 2>&1
cat /run/aurora-install.log > /dev/kmsg 2>&1
echo END_OF_TEST > /dev/kmsg
EOT
  trap 'rm -f sysroot/system/boot-tests' EXIT
  SKIP_ENV=1 make installer-iso > /tmp/inst-build.log 2>&1 || { tail -20 /tmp/inst-build.log; exit 1; }
  rm -f sysroot/system/boot-tests; trap - EXIT
fi
echo "== fase 1: instalar (ISO arrancada por BIOS)"
rm -f $L1
timeout -s TERM ${T1:-1200} qemu-system-x86_64 -m ${QEMU_MEM:-4G} -smp 2 -machine q35 -no-reboot -display none \
  -device ahci,id=ahci0 \
  -drive if=none,id=cd,format=raw,file=aurora-installer.iso,snapshot=on -device ide-hd,drive=cd,bus=ahci0.0,bootindex=0 \
  -drive if=none,id=hd,format=raw,file="$IMG" -device ide-hd,drive=hd,bus=ahci0.1 \
  -serial file:$L1 -monitor none &
QP=$!
for i in $(seq 1 ${T1:-1200}); do grep -aq "END_OF_TEST" $L1 2>/dev/null && break; sleep 1; done
grep -a "aurora-install\|INSTALL_RC\|ok=1\|aurora=\|aur.fw" $L1 | tail -25
kill $QP 2>/dev/null || true; wait $QP 2>/dev/null || true
grep -aq "aur.fw=bios" $L1 || { echo "FAIL: el instalador no arranco por BIOS"; exit 1; }
grep -aq "INSTALL_RC=0" $L1 || { echo "FAIL: instalacion"; grep -a "ERROR" $L1 | tail; exit 1; }
grep -aq "MBR: stage2 en LBA" $L1 || { echo "FAIL: no instalo el cargador BIOS"; exit 1; }
grep -aq "entradas del menu: entry=Linux (GRUB)|mbr:/aurora/oldmbr.bin" $L1 || { echo "FAIL: sin entrada del otro sistema"; exit 1; }
echo "== fase 1b: las otras particiones siguen intactas"
[ "$(sum_part 2048 2097152)" = "$H1" ] || { echo "FAIL: p1 (Linux) modificada"; exit 1; }
[ "$(sum_part 2101248 520192)" = "$H2" ] || { echo "FAIL: p2 (swap) modificada"; exit 1; }
[ "$(sum_part $((P3S + P3Z)) 262144)" = "$H4" ] || { echo "FAIL: p4 (otro SO) modificada"; exit 1; }
sfdisk -d "$IMG" | tee /tmp/bi-table.txt
R=$(awk '/bios-install-test.img7/{for(i=1;i<=NF;i++) if($i=="start=") print $(i+1)}' /tmp/bi-table.txt | tr -d ,)
e2fsck -fn "$IMG?offset=$((R * 512))" || { echo "FAIL: e2fsck raiz"; exit 1; }
run() {
  local log=$1; shift
  rm -f "$log" $MON
  qemu-system-x86_64 -m 4G -smp 2 -machine q35 -no-reboot -display none -serial file:$log \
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
echo "== fase 2: solo el disco: menu y cuenta atras -> AuroraOS"
run $L2 sleep:${T2:-150}
grep -aq "aurora-boot\] raiz .* montada" $L2 && grep -aq "EXECVE.*aurora-wayland" $L2 || { echo "FAIL: AuroraOS no arranco desde el disco"; grep -a "aurora-boot\|BIOS\|BOOT\]" $L2 | head -20; exit 1; }
grep -aq "GRUB-FAKE" $L2 && { echo "FAIL: arranco el otro sistema solo"; exit 1; }
echo "== fase 3: abajo + Intro -> el otro sistema (GRUB falso)"
run $L3 sleep:3 key:down sleep:1 key:ret sleep:8
grep -aq "GRUB-FAKE: OTRO-SISTEMA-ARRANCADO" $L3 || { echo "FAIL: no arranco el otro sistema"; tail -15 $L3; exit 1; }
echo "PASS: instalador BIOS junto a otro sistema"
