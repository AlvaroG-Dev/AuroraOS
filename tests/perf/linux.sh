#!/bin/bash
# El mismo programa de run.sh arrancado como init de un Linux en el mismo QEMU:
# da la referencia con la que comparar cada medida.
#   apt-get download linux-image-...-generic; dpkg-deb -x ... x
#   LINUX=x/boot/vmlinuz-... PROG=tests/perf/app_bench.c ICOUNT=1 SMP=1 tests/perf/linux.sh
set -e
cd "$(dirname "$0")/../.."
PROG=${PROG:-tests/perf/mem_wait_bench.c}
W=${WORK:-$(mktemp -d /tmp/perf_linux.XXXXXX)}
mkdir -p "$W/root/dev" "$W/root/tmp" "$W/root/proc" "$W/root/usr/bin"
gcc -O2 -static -pthread ${BENCH:+-DBENCH_DEF="\"$BENCH\""} -o "$W/root/usr/bin/init" "$PROG"
ln -sf usr/bin/init "$W/root/init"
mknod "$W/root/dev/console" c 5 1 2>/dev/null || true
(cd "$W/root" && find . | cpio -o -H newc 2>/dev/null) > "$W/initrd.cpio"
ACC="-accel tcg"
[ -n "$ICOUNT" ] && ACC="-accel tcg,thread=single -icount shift=0,sleep=off"
timeout "${TMO:-300}" qemu-system-x86_64 -kernel "$LINUX" -initrd "$W/initrd.cpio" \
  -append "console=ttyS0 quiet mitigations=off tsc=reliable" -m "${MEM:-1536}" -smp "${SMP:-4}" \
  $ACC -machine q35 -display none -no-reboot -serial file:"$W/serial.log" &
Q=$!
trap 'kill $Q 2>/dev/null || true' EXIT
while kill -0 $Q 2>/dev/null; do
  sleep 1
  grep -aq "BENCH-FIN\|Kernel panic" "$W/serial.log" 2>/dev/null && { sleep 1; break; }
done
grep -a "BENCH\|IDLE\|panic" "$W/serial.log" | cut -c1-200
echo "log: $W/serial.log"
grep -aq "BENCH-FIN" "$W/serial.log"
