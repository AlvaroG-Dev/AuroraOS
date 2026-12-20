#!/bin/bash
# htree: busca por el índice en un directorio indexado (e2fsck -fD) de 6000
# nombres (cortos, largos y UTF-8). Todos deben resolverse; los inexistentes no.
# Si el hash no coincidiera con el del disco, el kernel lo avisa ("htree").
set -u
cd "$(dirname "$0")/../.."
W=build/ext2-htree; IMG=$W/h.img; LOG=/tmp/ext2-htree.log; mkdir -p $W/seed/big
HV=${HV:-half_md4}   # half_md4 | tea | legacy
if [ ! -f $W/seed/big/f5999 ]; then
  for i in $(seq 0 5999); do echo $i > $W/seed/big/f$i; done
  for i in $(seq 0 199); do echo $i > "$W/seed/big/nombre_largo_para_probar_el_hash_con_mas_de_treinta_y_dos_bytes_$i"; done
  for i in $(seq 0 49); do echo $i > "$W/seed/big/ñandú_$i"; done
fi
rm -f $IMG
mke2fs -q -F -t ext4 -b 4096 -O ^has_journal,^metadata_csum,dir_index -E hash_seed=0d8e4bd8-6d5b-4a36-b2c7-9f3a1c2e7b10 -d $W/seed $IMG 64M || exit 2
tune2fs -E hash_alg=$HV $IMG >/dev/null 2>&1; e2fsck -fyD $IMG >/dev/null 2>&1; e2fsck -fn $IMG >/dev/null 2>&1 || { echo "e2fsck fallo"; exit 2; }
echo "indexado: $(debugfs -R 'htree_dump /big' $IMG 2>/dev/null | grep -c 'Number of entries')"
export WITH_NVIDIA=${WITH_NVIDIA:-0} LOG QEMU_KILL_SIG=KILL
export QEMU_EXTRA="-drive file=$IMG,if=none,id=e2,format=raw -device ahci,id=ahci0 -device ide-hd,drive=e2,bus=ahci0.0"
bash scripts/qemu-boot-test.sh -t "${T:-600}" 'sleep 40' \
 'umount /data; mount -t ext4 -o ro /dev/sda /data; echo @@M rc=$?' \
 'm=0; for i in $(seq 0 7 5999); do [ -e /data/big/f$i ] || m=$((m+1)); done; echo @@MISS_SHORT $m' \
 'm=0; for i in $(seq 0 199); do [ -e /data/big/nombre_largo_para_probar_el_hash_con_mas_de_treinta_y_dos_bytes_$i ] || m=$((m+1)); done; echo @@MISS_LONG $m' \
 'm=0; for i in $(seq 0 49); do [ -e /data/big/ñandú_$i ] || m=$((m+1)); done; echo @@MISS_UTF8 $m' \
 'm=0; for i in $(seq 6000 6100); do [ -e /data/big/f$i ] && m=$((m+1)); done; echo @@FALSE_POS $m' \
 'cat /data/big/f5999 | sed "s/^/@@CAT /"; umount /data; echo @@DONE; power off' >/dev/null 2>&1
tr -d '\r' < $LOG | grep -a "@@\|htree" | grep -av "bash -c" | cut -c1-160
