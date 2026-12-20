#!/bin/bash
# Mide escritura/lectura de disco en QEMU (secuencial grande, 1000 ficheros pequeños,
# lectura en frío y directorio grande) para ext2/ext4 sobre AHCI, NVMe o virtio.
# Uso: TAG=antes FSTYPE=ext4 IF=ahci|nvme tests/ext2/run_diskspeed_test.sh
set -u
cd "$(dirname "$0")/../.."
TAG=${TAG:-medida}; FSTYPE=${FSTYPE:-ext4}; IF=${IF:-ahci}; W=build/diskspeed; mkdir -p $W
IMG=$W/d-$FSTYPE.img; LOG=/tmp/diskspeed-$TAG.log
rm -f $IMG
case $FSTYPE in
  ext2) mke2fs -q -F -t ext2 -b 4096 -L SPEED -m 0 $IMG 768M ;;
  ext4) mke2fs -q -F -t ext4 -b 4096 -L SPEED -m 0 -O ^has_journal${JOURNAL:+,has_journal} $IMG 768M ;;
esac || exit 2
case $IF in
  ahci) DEV=/dev/sda; EXTRA="-drive file=$IMG,if=none,id=e2,format=raw -device ahci,id=ahci0 -device ide-hd,drive=e2,bus=ahci0.0" ;;
  nvme) DEV=/dev/nvme0n1; EXTRA="-drive file=$IMG,if=none,id=e2,format=raw -device nvme,serial=aurora0,drive=e2" ;;
esac
export WITH_NVIDIA=${WITH_NVIDIA:-0} LOG QEMU_KILL_SIG=KILL QEMU_EXTRA="$EXTRA" QEMU_MEM=${QEMU_MEM:-4G}
n() { echo 'date +%s%N'; }
bash scripts/qemu-boot-test.sh -t "${T:-600}" 'sleep 30' \
 "s=\$(date +%s%N); dd if=$DEV of=/dev/null bs=1M count=64 2>/dev/null; e=\$(date +%s%N); echo @@RAWREAD_MS \$(( (e-s)/1000000 )) for 64MiB" \
 "umount /data; mount -t $FSTYPE $DEV /data; echo @@M rc=\$?" \
 's=$(date +%s%N); dd if=/dev/zero of=/data/w1 bs=1M count=128 2>/dev/null; sync; e=$(date +%s%N); echo @@WSEQ_MS $(( (e-s)/1000000 )) for 128MiB' \
 's=$(date +%s%N); mkdir /data/sm; i=0; while [ $i -lt 1000 ]; do echo $i > /data/sm/f$i; i=$((i+1)); done; sync; e=$(date +%s%N); echo @@WSMALL_MS $(( (e-s)/1000000 )) for 1000 files' \
 's=$(date +%s%N); rm -rf /data/sm; sync; e=$(date +%s%N); echo @@RM_MS $(( (e-s)/1000000 ))' \
 "umount /data; mount -t $FSTYPE $DEV /data; echo @@M2 rc=\$?" \
 's=$(date +%s%N); dd if=/data/w1 of=/dev/null bs=1M 2>/dev/null; e=$(date +%s%N); echo @@RSEQ_MS $(( (e-s)/1000000 )) for 128MiB' \
 'dd if=/data/w1 of=/dev/null bs=1M 2>/dev/null; s=$(date +%s%N); dd if=/data/w1 of=/dev/null bs=1M 2>/dev/null; e=$(date +%s%N); echo @@RWARM_MS $(( (e-s)/1000000 ))' \
 'grep -a "bcache\|nvme" /proc/vmstat | sed "s/^/@@VM /"' \
 'echo @@DONE; umount /data; power off' >/dev/null 2>&1
tr -d '\r' < $LOG | grep -a "@@" | grep -av "bash -c" | cut -c1-160
[ "${FSCK:-1}" = 1 ] && e2fsck -fn $IMG | tail -2
