#!/bin/bash
# Prueba el arranque del sistema vivo con POCA RAM: aurora.iso con la raiz en el
# propio medio (ROOT_ON_MEDIA=1). Arranca en QEMU las cuatro combinaciones
# UEFI/BIOS x CD/USB (con otro USB distractor en las de USB) y comprueba en el
# log serie que: el initrd es el minimo, se identifica el disco de arranque, no
# se monta el otro USB como /data y aurora-boot monta la raiz y ejecuta init.
#
# Uso: scripts/qemu-live-test.sh [MEM=2G] [segundos=90]     (no recompila: make iso antes)
cd "$(dirname "$0")/.."
M=${1:-2G}; T=${2:-90}
D=$(mktemp -d); trap 'rm -rf "$D"' EXIT
truncate -s 200M "$D/otro.img"; mkfs.fat -F 32 -n OTRO "$D/otro.img" >/dev/null
OVMF="-drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd -drive if=pflash,format=raw,file=$D/vars.fd"
USB="-drive file=$D/otro.img,if=none,id=o,format=raw,snapshot=on -drive file=aurora.iso,if=none,id=u,format=raw,snapshot=on -device qemu-xhci -device usb-storage,drive=o -device usb-storage,drive=u,bootindex=0"
fail=0
run() { # nombre args...
  local n=$1; shift
  cp /usr/share/OVMF/OVMF_VARS_4M.fd "$D/vars.fd"
  timeout "$T" qemu-system-x86_64 -m "$M" -smp 2 -display none -serial "file:$D/$n.log" -no-reboot "$@" >/dev/null 2>&1
  local l="$D/$n.log" ok=1 why=""
  chk() { grep -aq "$1" "$l" || { ok=0; why="$why [$2]"; }; }
  chk 'initrd en phys=.*([1-6][0-9][0-9][0-9][0-9] KB)' "initrd minimo"
  chk 'BOOTDEV\] arranque desde' "disco de arranque"
  chk 'aurora-boot\] raiz /dev/.* montada' "raiz montada"
  chk 'EXECVE\] .*aurora-wayland' "escritorio"
  case $n in *usb*) grep -aq 'no es el disco de arranque' "$l" || { ok=0; why="$why [otro USB no ignorado]"; };; esac
  if [ $ok = 1 ]; then echo "OK    $n"; else echo "FALLO $n:$why  (log: $l)"; fail=1; cp "$l" "/tmp/live-$n.log"; fi
}
run uefi-cd  $OVMF -cdrom aurora.iso
run uefi-usb $OVMF $USB
run bios-cd  -cdrom aurora.iso
run bios-usb $USB
exit $fail
