#!/bin/bash
# Arranca aurora.iso en QEMU sin pantalla con /system/boot-tests = "$@" (una orden
# por argumento) y deja la salida serie en $LOG (por defecto /tmp/boot-test.log).
#
# Uso: [QMON="sendkey a;mouse_move 20 10"] [QMON_AT=14] \
#        scripts/qemu-boot-test.sh [-t segundos] orden1 orden2 ...
#
# QMON: ordenes del monitor de QEMU (separadas por ';') que se envian cuando
# aparece QMON_WAIT en el log (o QMON_AT segundos despues de arrancar si no
# se da); sirve para inyectar teclado/raton.
#
# Varias a la vez sin rehacer la ISO: `scripts/qemu-boot-test.sh --iso f.iso` crea
# una vez una ISO que toma las ordenes de un disco NVMe, y con ISO_PRUEBAS=f.iso cada
# llamada le pasa las suyas en ese disco (sin tocar sysroot ni aurora.iso).
set -e
cd "$(dirname "$0")/.."
if [ "${1:-}" = --iso ]; then
  LOG=/dev/null; O=$2; mkdir -p build
  trap 'rm -f sysroot/system/boot-tests' EXIT
  echo "tr -d '\\0' < /dev/nvme0n1 > /tmp/ordenes; while read -r l; do bash -c \"\$l\" < /dev/null; done < /tmp/ordenes" > sysroot/system/boot-tests
  sed 's/^cmdline=.*/& automount=all/' bootloader/aurora.conf > build/aurora-test.conf
  AURORA_CONF=build/aurora-test.conf make iso >/tmp/boot-test-build.log 2>&1 || { tail -30 /tmp/boot-test-build.log; exit 1; }
  cp --reflink=auto aurora.iso "$O"
  exit 0
fi
T=90
if [ "$1" = "-t" ]; then T=$2; shift 2; fi
LOG=${LOG:-/tmp/boot-test.log}
ISO=aurora.iso; VARS=OVMF_VARS.fd
if [ -n "${ISO_PRUEBAS:-}" ]; then
  SKIP_BUILD=1; ISO=$ISO_PRUEBAS; TW=$(mktemp -d /tmp/boot-test.XXXXXX); VARS=$TW/vars.fd
  export QMON_SOCK=${QMON_SOCK:-$TW/qmon.sock}
  printf '%s\n' "$@" > "$TW/ordenes.img"; truncate -s 1M "$TW/ordenes.img"
  QEMU_EXTRA="${QEMU_EXTRA:-} -drive file=$TW/ordenes.img,if=none,id=ord,format=raw -device nvme,drive=ord,serial=ordenes"
fi
rm -f "$LOG"   # sin restos de una ejecucion anterior (QMON_WAIT los confundiria)
if [ -z "${ISO_PRUEBAS:-}" ]; then
  printf '%s\n' "$@" > sysroot/system/boot-tests
  trap 'rm -f sysroot/system/boot-tests' EXIT
fi
# Los tests montan a mano el disco de pruebas (AHCI, no USB): automount=all
# devuelve el montaje automatico de cualquier disco al arrancar.
mkdir -p build && sed 's/^cmdline=.*/& automount=all/' bootloader/aurora.conf > build/aurora-test.conf
export AURORA_CONF=build/aurora-test.conf
[ -n "${SKIP_BUILD:-}" ] || make iso >/tmp/boot-test-build.log 2>&1 || { tail -30 /tmp/boot-test-build.log; exit 1; }
if [ -z "${ISO_PRUEBAS:-}" ]; then
  rm -f sysroot/system/boot-tests
  trap - EXIT
else
  trap 'rm -rf "$TW"' EXIT
fi
cp /usr/share/OVMF/OVMF_VARS_4M.fd $VARS
rm -f "$LOG" ${QMON_SOCK:-/tmp/qmon.sock}

if [ -n "${QMON:-}" ]; then
  (
    if [ -n "${QMON_WAIT:-}" ]; then
      # esperar a que el test imprima el marcador (hasta ~120 s)
      for _ in $(seq 1 240); do
        grep -aq "$QMON_WAIT" "$LOG" 2>/dev/null && break
        sleep 0.5
      done
      sleep 1
    else
      sleep "${QMON_AT:-14}"
    fi
    python3 - "$QMON" <<'PY'
import socket, sys, time
s = socket.socket(socket.AF_UNIX)
for _ in range(20):
    try:
        s.connect(__import__('os').environ.get('QMON_SOCK', '/tmp/qmon.sock'))
        break
    except Exception:
        time.sleep(0.5)
for c in sys.argv[1].split(';'):
    s.send((c.strip() + '\n').encode())
    time.sleep(0.4)
time.sleep(1)
PY
  ) &
fi

timeout -s "${QEMU_KILL_SIG:-TERM}" "$T" qemu-system-x86_64 \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
  -drive if=pflash,format=raw,file=$VARS \
  -m "${QEMU_MEM:-2G}" -no-reboot -smp "${QEMU_SMP:-2}" -cdrom $ISO -display none \
  -monitor unix:${QMON_SOCK:-/tmp/qmon.sock},server,nowait \
  ${QEMU_EXTRA:-} -serial file:"$LOG" || true
