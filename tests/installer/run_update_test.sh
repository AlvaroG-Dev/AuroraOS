#!/bin/bash
# Prueba E2E de aurora-update en QEMU (UEFI), sobre un disco instalado:
# 1) instala con aurora-installer.iso (como run_install_test.sh);
# 2) genera en el host un paquete 't1' (fichero nuevo, uno cambiado, uno borrado);
# 3) arranca SOLO el disco, con una orden de pruebas inyectada en el initrd de la
#    ESP, que hace check / apply / rollback contra http://10.0.2.2:PORT;
# 4) comprueba el resultado por el puerto serie y e2fsck -fn en el host.
# Requiere sysroot/ y aurora-installer.iso construidos con installer/update-dev.pub
# (clave de PRUEBA: scripts/mk-update-bundle.sh --genkey --key /tmp/testkey.pem).
# Uso: KEY=/tmp/testkey.pem tests/installer/run_update_test.sh
set -e
cd "$(dirname "$0")/../.."
KEY=${KEY:-/tmp/testkey.pem}; PORT=${PORT:-8765}; MEM=${QEMU_MEM:-4G}
DISK=build/upd-test.img; L1=/tmp/upd1.log; L2=/tmp/upd2.log; W=$(mktemp -d)
trap 'kill $(cat $W/pid 2>/dev/null) 2>/dev/null; rm -rf $W' EXIT
rm -f "$L1" "$L2"; [ -n "${SKIP_INSTALL:-}" ] || { rm -f "$DISK"; truncate -s ${DISK_SIZE:-3G} "$DISK"; }
cp /usr/share/OVMF/OVMF_VARS_4M.fd build/upd_vars.fd
COMMON="-m $MEM -smp 2 -machine q35 -no-reboot -display none -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd -drive if=pflash,format=raw,file=build/upd_vars.fd"
if [ -z "${SKIP_INSTALL:-}" ]; then
  echo "== fase 1: instalar"
  timeout -s TERM ${T1:-900} qemu-system-x86_64 $COMMON -device ahci,id=ahci0 \
    -drive if=none,id=cd,format=raw,file=aurora-installer.iso,snapshot=on -device ide-hd,drive=cd,bus=ahci0.0 \
    -drive if=none,id=hd,format=raw,file="$DISK" -device ide-hd,drive=hd,bus=ahci0.1 \
    -serial file:$L1 -monitor none &
  QP=$!
  for i in $(seq 1 ${T1:-900}); do grep -aq "INSTALL_RC=" $L1 2>/dev/null && break; sleep 1; done
  kill $QP 2>/dev/null || true; wait $QP 2>/dev/null || true
  grep -aq "INSTALL_RC=0" $L1 || { echo "FAIL: instalacion"; exit 1; }
fi
echo "== fase 2: paquete t1 en el host"
mkdir -p $W/sys2; cp -al sysroot/. $W/sys2/
T=$W/sys2
echo "marcador t1" > $T/usr/share/aurora-update/test-marker
cp scripts/aurora-update $T/usr/sbin/aurora-update.new; echo "# t1" >> $T/usr/sbin/aurora-update.new; mv -f $T/usr/sbin/aurora-update.new $T/usr/sbin/aurora-update
# /etc: una linea en un fichero que el usuario no toca, otra en uno que si, y un fichero nuevo
N=$T/usr/share/aurora/etc
for f in inputrc bash.bashrc; do cp $N/$f $N/$f.new; echo "# t1 $f" >> $N/$f.new; mv -f $N/$f.new $N/$f; done
echo "nuevo t1" > $N/nuevo-t1.conf
GONE=$(find $T/usr/share -maxdepth 3 -type f -size -8k ! -path '*aurora-update*' | head -1); echo "$GONE" | sed "s|$T/||" > $W/gone; rm -f "$GONE"
scripts/mk-update-bundle.sh --sysroot $T --out $W/out --version t1 --key "$KEY" | tail -1
pkill -f "http.server $PORT" 2>/dev/null || true
( cd $W/out && python3 -m http.server $PORT >/dev/null 2>&1 & echo $! > $W/pid )
echo "== fase 3: inyectar la prueba en la raiz instalada (debugfs)"
P2=$(sgdisk -i 2 "$DISK" | awk '/^First sector/{print $3}'); RIMG="$DISK?offset=$((P2 * 512))"
cat > $W/upd-test.sh <<'EOT'
echo UPD: inicio
for i in $(seq 90); do curl -fs --max-time 3 http://10.0.2.2:PORT/channel.json >/dev/null && break; sleep 2; done
curl -sv --max-time 5 http://10.0.2.2:PORT/channel.json 2>&1 | tail -5; ping -c1 -W2 10.0.2.2 2>&1 | tail -2; mkdir -p /data/etc; echo url=http://10.0.2.2:PORT > /data/etc/aurora-update.conf
aurora-update etc --yes; echo UPD_ETC_RC=$?
echo "# mio" >> /etc/bash.bashrc; echo mio > /etc/mio.conf; rm -rf /tmp/etc0; cp -a /etc /tmp/etc0
aurora-update status; aurora-update check; echo UPD_CHECK_RC=$?
aurora-update apply --yes; echo UPD_APPLY_RC=$?
grep -qx "# t1 inputrc" /etc/inputrc && grep -qx "# t1 bash.bashrc" /etc/bash.bashrc && grep -qx "# mio" /etc/bash.bashrc && \
  grep -qx mio /etc/mio.conf && grep -qx "nuevo t1" /etc/nuevo-t1.conf && echo UPD_ETC_MERGE_OK
for f in $(cd /tmp/etc0 && find . -type f); do [ -e "/etc/$f" ] || echo "UPD_ETC_PERDIDO $f"; done
echo "UPD_MARKER=$(cat /usr/share/aurora-update/test-marker 2>&1)"
aurora-update status
aurora-update check; aurora-update rollback; echo UPD_ROLLBACK_RC=$?
test -e /usr/share/aurora-update/test-marker && echo UPD_ROLLBACK_BAD || echo UPD_ROLLBACK_OK
diff -r /tmp/etc0 /etc && echo UPD_ETC_ROLLBACK_OK
# Un borrado con el fichero abierto y el apagado de golpe que viene ahora: el superbloque debe seguir valido.
echo x > /usr/huerfano.tmp; exec 9< /usr/huerfano.tmp; rm /usr/huerfano.tmp; sync
echo UPD_DONE
EOT
sed -i "s/PORT/$PORT/g" $W/upd-test.sh
echo "sh /system/upd-test.sh" > $W/boot-tests
debugfs -w -R "rm system/upd-test.sh" "$RIMG" >/dev/null 2>&1 || true
debugfs -w -R "rm system/boot-tests" "$RIMG" >/dev/null 2>&1 || true
debugfs -w -R "write $W/upd-test.sh system/upd-test.sh" "$RIMG" >/dev/null
debugfs -w -R "write $W/boot-tests system/boot-tests" "$RIMG" >/dev/null
echo "== fase 4: arrancar el disco"
cp /usr/share/OVMF/OVMF_VARS_4M.fd build/upd_vars.fd
timeout -s TERM ${T2:-900} qemu-system-x86_64 $COMMON -nic user,model=e1000e -device ahci,id=ahci0 \
  -drive if=none,id=hd,format=raw,file="$DISK" -device ide-hd,drive=hd,bus=ahci0.0 \
  -serial file:$L2 -monitor none &
QP=$!
for i in $(seq 1 ${T2:-900}); do grep -aq "UPD_DONE" $L2 2>/dev/null && break; sleep 1; done
sleep 4; kill $QP 2>/dev/null || true; wait $QP 2>/dev/null || true
grep -a "UPD\|aurora-update" $L2 | sed 's/^.*\] //' | head -40
grep -aq "UPD_APPLY_RC=0" $L2 && grep -aq "UPD_MARKER=marcador t1" $L2 && grep -aq "UPD_ROLLBACK_OK" $L2 \
  || { echo "FAIL: aurora-update"; exit 1; }
grep -aq "UPD_ETC_MERGE_OK" $L2 && grep -aq "UPD_ETC_ROLLBACK_OK" $L2 && ! grep -aq "UPD_ETC_PERDIDO" $L2 \
  || { echo "FAIL: aurora-update /etc"; exit 1; }
START=$(sgdisk -i 2 "$DISK" | awk '/^First sector/{print $3}')
# Como aurora-boot tras un corte de luz. En un fichero aparte: e2fsck reabre el disco al reproducir el
# journal y pierde el "?offset=".
FS=$W/root.img; r=0; END=$(sgdisk -i 2 "$DISK" | awk '/^Last sector/{print $3}')
dd if="$DISK" of="$FS" bs=1M iflag=skip_bytes,count_bytes skip=$((START * 512)) count=$(((END - START + 1) * 512)) conv=sparse status=none
e2fsck -fp "$FS" || r=$?
[ $r -le 1 ] && e2fsck -fn "$FS" >/dev/null || { echo "FAIL: e2fsck ($r)"; exit 1; }
echo "PASS: aurora-update E2E"
