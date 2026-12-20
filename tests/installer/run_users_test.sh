#!/bin/bash
# Prueba E2E de cuentas en un sistema INSTALADO (QEMU, UEFI): instala con el usuario
# "prueba" y arranca el disco con una orden que comprueba setuid, sudo y sudo su
# como ese usuario, y que la cuenta "aurora" (solo ISO) ya no existe.
# Uso: tests/installer/run_users_test.sh   (SKIP_BUILD=1 reutiliza la ISO instaladora)
set -e
cd "$(dirname "$0")/../.."
MEM=${QEMU_MEM:-4G}; DISK=build/users-test.img; L1=/tmp/usr1.log; L2=/tmp/usr2.log; W=$(mktemp -d)
trap 'rm -rf $W' EXIT
if [ -z "${SKIP_BUILD:-}" ]; then
  cat > sysroot/system/boot-tests <<'EOT'
echo '$6$aurorasalt$0000000000000000000000000000000000000000000000000000000000000000000000000000000000000' > /run/h.txt
aurora-install --disk /dev/sdb --yes --no-reboot --user prueba --hash-file /run/h.txt --hostname equipo-prueba --no-autologin > /dev/kmsg 2>&1; echo INSTALL_RC=$? > /dev/kmsg
EOT
  trap 'rm -f sysroot/system/boot-tests; rm -rf $W' EXIT
  SKIP_ENV=1 WITH_WINE=0 WITH_NVIDIA=0 make installer-iso > /tmp/usr-build.log 2>&1 || { tail -20 /tmp/usr-build.log; exit 1; }
  rm -f sysroot/system/boot-tests
fi
rm -f "$DISK" "$L1" "$L2"; truncate -s ${DISK_SIZE:-8G} "$DISK"
cp /usr/share/OVMF/OVMF_VARS_4M.fd build/usr_vars.fd
COMMON="-m $MEM -smp 2 -machine q35 -no-reboot -display none -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd -drive if=pflash,format=raw,file=build/usr_vars.fd"
timeout -s TERM ${T1:-1200} qemu-system-x86_64 $COMMON -device ahci,id=ahci0 \
  -drive if=none,id=cd,format=raw,file=aurora-installer.iso,snapshot=on -device ide-hd,drive=cd,bus=ahci0.0 \
  -drive if=none,id=hd,format=raw,file="$DISK" -device ide-hd,drive=hd,bus=ahci0.1 \
  -serial file:$L1 -monitor none &
QP=$!
for i in $(seq 1 ${T1:-1200}); do grep -aq "INSTALL_RC=" $L1 2>/dev/null && break; sleep 1; done
kill $QP 2>/dev/null || true; wait $QP 2>/dev/null || true
grep -aq "INSTALL_RC=0" $L1 || { echo "FAIL: instalacion"; exit 1; }
P2=$(sgdisk -i 2 "$DISK" | awk '/^First sector/{print $3}'); RIMG="$DISK?offset=$((P2 * 512))"
cat > $W/t.sh <<'EOT'
sleep 5; echo USRT: inicio
ls -l /usr/bin/sudo /usr/bin/su /usr/bin/login | sed 's/^/USRT: /'
grep -E "^(aurora|alvaro|prueba)" /etc/passwd | sed 's/^/USRT: passwd: /'
grep "^wheel" /etc/group | sed 's/^/USRT: /'
grep -E " / | /usr " /proc/mounts | sed 's/^/USRT: mount: /'
su prueba -c 'id; sudo id; echo rc=$?; sudo su -c id; echo rc=$?; sudo -u root /bin/sh -c "id; echo en-root"; echo rc=$?' 2>&1 | sed 's/^/USRT: /'
echo "USRT: nopasswd=$(ls /etc/sudo-nopasswd 2>&1)"
stat -c 'USRT: home %n %U:%G %a' /home/prueba /data/home/prueba 2>&1
grep prueba /etc/passwd | sed 's/^/USRT: passwd: /'
grep -E ' /home ' /proc/mounts | sed 's/^/USRT: mount: /'
echo USRT_DONE
EOT
echo "sh /system/t.sh" > $W/boot-tests
debugfs -w -R "rm system/t.sh" "$RIMG" >/dev/null 2>&1 || true
debugfs -w -R "rm system/boot-tests" "$RIMG" >/dev/null 2>&1 || true
debugfs -w -R "write $W/t.sh system/t.sh" "$RIMG" >/dev/null
debugfs -w -R "write $W/boot-tests system/boot-tests" "$RIMG" >/dev/null
cp /usr/share/OVMF/OVMF_VARS_4M.fd build/usr_vars.fd
timeout -s TERM ${T2:-900} qemu-system-x86_64 $COMMON -nic user,model=e1000e -device ahci,id=ahci0 \
  -drive if=none,id=hd,format=raw,file="$DISK" -device ide-hd,drive=hd,bus=ahci0.0 \
  -serial file:$L2 -monitor none &
QP=$!
for i in $(seq 1 ${T2:-900}); do grep -aq "USRT_DONE" $L2 2>/dev/null && break; sleep 1; done
sleep 2; kill $QP 2>/dev/null || true; wait $QP 2>/dev/null || true
grep -a "USRT" $L2 | sed 's/^.*USRT/USRT/' | head -40
