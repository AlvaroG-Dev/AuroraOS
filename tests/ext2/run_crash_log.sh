#!/bin/bash
# Cortes de luz: una carga con journal, hilos, fsync y rename sobre un disco del que
# QEMU anota cada escritura y cada vaciado; luego se reconstruye el disco en N
# instantes al azar (con parte de lo posterior al ultimo vaciado) y se comprueba.
#   [N=200] [SEED=1] [DISK=ext4] [KERNEL=...] tests/ext2/run_crash_log.sh
#   TODOS=0:200  ademas, un corte en cada una de esas escrituras (el primer guardado)
#   BURST=1  volcados de miles de bloques de metadatos (journal de 8 MiB)
set -e
if [ -n "$BURST" ]; then
  export CFLAGS_T=-DBURST JSIZE=${JSIZE:-8} CMDLINE="${CMDLINE:-lkpi.auto=off ext2.burst=1}"
fi
cd "$(dirname "$0")/../.."
export WORK=${WORK:-$(mktemp -d /tmp/corte.XXXXXX)} DISK=${DISK:-ext4} LOGW=1 SMP=${SMP:-2} TMO=${TMO:-100}
SHOW='SUITE \|CRASH-LOAD F\|PANIC\|EXT2.*WARN\|EXT2.*ERR' tests/perf/suite.sh tests/ext2/crash_log_load.c
FSTYPE=$DISK python3 -I tests/ext2/crash_log_check.py "$WORK/base.img" "$WORK/log.img" "${N:-200}" "${SEED:-1}"
