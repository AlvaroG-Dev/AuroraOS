#!/bin/bash
# Se ejecuta DENTRO de la ISO instaladora (lo lanza run_disk_test.sh): prueba aurora-disk
# sobre /dev/sdb y escribe "DT: PASS/FAIL <paso>" en la consola.
D=sdb; AD=/usr/sbin/aurora-disk
t() { echo "DT: $*" > /dev/kmsg; }
run() { local n=$1; shift; "$@" > /run/dt.out 2>&1; local rc=$?
  if [ $rc -eq 0 ]; then t "PASS $n"; else t "FAIL $n (rc=$rc) $(tail -1 /run/dt.out)"; tail -6 /run/aurora-disk.log 2>/dev/null | while read -r l; do t "  log: $l"; done; fi; return $rc; }
chk() {   # los datos de sdb1 siguen intactos
  mkdir -p /mnt/a
  mount /dev/${D}1 /mnt/a >/dev/null 2>&1 && [ "$(sha256sum /mnt/a/data | cut -d' ' -f1)" = "$SHA" ] && [ "$(cat /mnt/a/d/f2)" = hello2 ]
  local r=$?; umount /mnt/a >/dev/null 2>&1
  if [ $r -eq 0 ]; then t "PASS datos-$1"; else t "FAIL datos-$1"; fi
}
run mktable-gpt $AD mktable $D gpt
run create-A $AD create $D 2048 616447 ext4 AAA           # 300 MiB
run create-B $AD create $D 1230848 1845247 ext4 BBB       # 300 MiB a partir de 601 MiB
run create-C $AD create $D 2000896 2410495 fat32 CCC
$AD list | while read -r l; do t "L $l"; done
mkdir -p /mnt/a
run mount-A $AD mount ${D}1 /mnt/a
dd if=/dev/urandom of=/mnt/a/data bs=1M count=20 > /dev/null 2>&1
SHA=$(sha256sum /mnt/a/data | cut -d' ' -f1)
mkdir -p /mnt/a/d; for i in 1 2 3; do echo hello$i > /mnt/a/d/f$i; done
run umount-A $AD umount ${D}1
chk inicial
run busy-delete-no $AD mount ${D}1 /mnt/a
$AD delete ${D}1 > /run/dt.out 2>&1 && t "FAIL delete-montada-deberia-fallar" || t "PASS delete-montada-rechazada"
$AD umount ${D}1 > /dev/null 2>&1
run resize-grow $AD resize ${D}1 1024000                  # 500 MiB
chk grow
run resize-shrink $AD resize ${D}1 204800                 # 100 MiB
chk shrink
run move-up $AD move ${D}1 616448                         # a 301 MiB
chk move-up
run move-down $AD move ${D}1 2048
chk move-down
run check $AD check ${D}1
run label $AD label ${D}1 NUEVA
[ "$(blkid -s LABEL -o value /dev/${D}1)" = NUEVA ] && t "PASS etiqueta-leida" || t "FAIL etiqueta-leida"
run minsize $AD minsize ${D}1
run delete-B $AD delete ${D}2
run format-C $AD format ${D}3 ext2 CCC2
$AD list | while read -r l; do t "L $l"; done
run mktable-dos $AD mktable $D dos
run create-dos1 $AD create $D 2048 204799 ext4 FINAL
run create-dos2 $AD create $D 204800 409599 fat32 F32
run delete-dos2 $AD delete ${D}2
run create-dos3 $AD create $D 411648 616447 ext2 E2
run create-dos4 $AD create $D 616448 819199 ext3 E3
run create-dos5 $AD create $D 819200 1023999 ext4 E4
run resize-dos $AD resize ${D}1 307200
$AD list | while read -r l; do t "L $l"; done
sync
t DONE
