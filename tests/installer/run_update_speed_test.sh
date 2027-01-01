#!/bin/bash
# Cuanto tarda aurora-update (QEMU, BIOS) con un disco lento simulado, y que una actualizacion sin kernel
# no toca el arranque. Paquetes en modo archive servidos con HTTP Range, como GitHub Releases:
#   s1  unos 30 ficheros (apps, un modulo grande, el codigo) + kernel nuevo
#   s2  sobre s1, lo mismo sin kernel; preparado antes (segundo plano) y luego instalado; y rollback
# Uso: KEY=clave.pem DISK=instalado.img [OLD_UPDATER=f OLD_MK=f] tests/installer/run_update_speed_test.sh
#   DISK: KEEP_INSTALLED de run_update_bios_test.sh (con la publica de KEY). No se modifica.
#   OLD_UPDATER/OLD_MK: aurora-update y mk-update-bundle.sh anteriores; mide s1 con ellos y con el codigo
#   fuente en un solo fichero, como se publicaba hasta 2027-01-01.
#   IOPS=150 (disco duro de portatil), 0 = sin limite.
set -e
cd "$(dirname "$0")/../.."
KEY=${KEY:?}; DISK=${DISK:?}; PORT=${PORT:-8772}; IOPS=${IOPS:-150}; W=$(mktemp -d -p build); LOG=${LOG:-/tmp/upd-speed.log}
trap 'kill $(cat $W/pid $W/qpid 2>/dev/null) 2>/dev/null; rm -rf "$W"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
export XZ_LEVEL=1 MTOOLS_SKIP_CHECK=1
cambia() {   # cambia DIR MARCA FICHERO... : sin tocar el original (enlace duro)
  local d=$1 m=$2 f; shift 2
  for f in "$@"; do cp -p "$d/$f" "$W/tmp"; echo "$m" >> "$W/tmp"; mv -f "$W/tmp" "$d/$f"; done
}
version() {   # version NOMBRE KERNEL [previa]
  local S=$W/$1; mkdir "$S"; local de=sysroot; [ -z "${3:-}" ] || de=$W/$3; cp -al "$de/." "$S/"
  # shellcheck disable=SC2046
  cambia "$S" "$1" $(cd "$S" && ls usr/bin/aurora-* usr/bin/tienda usr/bin/init | head -24) lib/modules/linuxkpi/lkpi_iwlwifi.kur \
    $([ -n "${OLD_UPDATER:-}" ] || echo usr/src/auroraos.tar.gz)
  echo "$1" > "$S/usr/share/aurora-update/test-marker"
  openssl pkey -in "$KEY" -pubout -out "$W/tmp"; mv -f "$W/tmp" "$S/usr/share/aurora-update/dev.pub"   # la del sysroot puede ser la real
  cp kernel/kernel.elf "$W/k"; echo "$2" >> "$W/k"
  if [ -n "${OLD_UPDATER:-}" ]; then
    cp "$OLD_UPDATER" "$W/tmp"; chmod 755 "$W/tmp"; mv -f "$W/tmp" "$S/usr/sbin/aurora-update"
    mkdir -p "$S/usr/src"; cat "$S"/usr/src/auroraos.d/*.gz > "$S/usr/src/blob"
  fi
  bash "${OLD_MK:-scripts/mk-update-bundle.sh}" --archive --sysroot "$S" --out "$W/srv/$1" --version "$1" --key "$KEY" \
    --kernel "$W/k" --initrd build/boot-initrd.tar --loader-bios bootloader/bios/stage2.bin --prev-manifest "$W/man0" --prev-version base | tail -1
}
mkdir "$W/srv"
cp "$DISK" "$W/d.img" --sparse=always
sfdisk -d "$W/d.img" > "$W/table"
st() { awk -v n="$W/d.img$1" '$1==n{for(i=1;i<=NF;i++) if($i=="start=") print $(i+1)}' "$W/table" | tr -d ,; }
RIMG="$W/d.img?offset=$(($(st 2) * 512))"; ESP="$W/d.img@@$(($(st 1) * 512))"
debugfs -R "dump usr/share/aurora-update/installed.manifest $W/man0" "$RIMG" 2>/dev/null
debugfs -R "cat usr/share/aurora-update/version" "$RIMG" 2>/dev/null > "$W/ver0"
cp "$OLD_MK" scripts/.mk-viejo.sh 2>/dev/null && OLD_MK=scripts/.mk-viejo.sh && trap 'kill $(cat $W/pid $W/qpid 2>/dev/null) 2>/dev/null; rm -rf "$W" scripts/.mk-viejo.sh' EXIT
# La bateria del kernel (automatica en maquinas virtuales) usa la red y cortaba las descargas.
mcopy -n -i "$ESP" ::/aurora/aurora.conf "$W/conf"; sed -i 's/^cmdline=/cmdline=ktest=0 /' "$W/conf"; mcopy -o -i "$ESP" "$W/conf" ::/aurora/aurora.conf
echo "== paquetes"
version s1 k1
[ -n "${OLD_UPDATER:-}" ] || version s2 k1 s1
sed -i "s/\"delta_from\":\"base\"/\"delta_from\":\"$(cat "$W/ver0")\"/" "$W"/srv/*/channel.json
for v in "$W"/srv/*; do cat "$v/channel.json" "$v/MANIFEST" > "$W/signed"; openssl pkeyutl -sign -rawin -inkey "$KEY" -in "$W/signed" -out "$v/MANIFEST.sig"; done
python3 tests/installer/range_server.py "$W/srv" "$PORT" "$W/req" & echo $! > "$W/pid"
cat > "$W/t.sh" <<'EOT'
say() { echo "SPD: $*"; echo "SPD: $*" > /dev/kmsg; }
U=http://10.0.2.2:PORT; S=$(date +%s)
mkdir -p /data/etc; echo auto=off > /data/etc/aurora-update.conf
for i in $(seq 90); do curl -fs --max-time 3 $U/s1/channel.json >/dev/null && break; sleep 1; done
mide() {   # y los pasos que mas tardan
  local t=$(date +%s%N) r   # bash como root no toma PS4 del entorno
  bash -c 'PS4="+ \$EPOCHREALTIME "; set -x; . "$0"' /usr/sbin/"$@" > /tmp/o 2> /tmp/x; r=$?
  say "$* rc=$r $(( ($(date +%s%N) - t) / 1000000 )) ms"; tail -4 /tmp/o | while read -r l; do say "  $l"; done
  grep -a '^+* [0-9]*[.,][0-9]* ' /tmp/x | awk '{sub(",", ".", $2); if (p) printf "%.2f s: %s\n", $2 - p, l; p = $2; $1 = $2 = ""; l = substr($0, 1, 100)}' |
    sort -rn | head -7 | while read -r l; do say "     $l"; done
}
ls -l /usr/bin/tienda > /tmp/a
mide aurora-update apply --yes --url $U/s1
say "marcador=$(cat /usr/share/aurora-update/test-marker)"
if [ -z "VIEJO" ]; then
  mide aurora-update prepare --url $U/s2
  mide aurora-update apply --yes --url $U/s2
  say "marcador=$(cat /usr/share/aurora-update/test-marker)"
  mide aurora-update rollback
  say "marcador=$(cat /usr/share/aurora-update/test-marker 2>/dev/null || echo ninguno)"
fi
df -k / | tail -1 | while read -r l; do say "df $l"; done
sync; say fin
EOT
sed -i "s/PORT/$PORT/; s/VIEJO/${OLD_UPDATER:+1}/" "$W/t.sh"; echo "bash /system/spd.sh" > "$W/bt"
for f in "$W/t.sh system/spd.sh" "$W/bt system/boot-tests"; do
  debugfs -w -R "rm ${f#* }" "$RIMG" >/dev/null 2>&1 || true; debugfs -w -R "write $f" "$RIMG" >/dev/null 2>&1; done
if [ -n "${OLD_UPDATER:-}" ]; then
  debugfs -w -R "rm usr/sbin/aurora-update" "$RIMG" >/dev/null 2>&1; debugfs -w -R "write $OLD_UPDATER usr/sbin/aurora-update" "$RIMG" >/dev/null 2>&1
  debugfs -w -R "sif usr/sbin/aurora-update mode 0100755" "$RIMG" >/dev/null 2>&1
fi
echo "== arrancar (IOPS=$IOPS)"; : > "$LOG"
T=,throttling.iops-total=$IOPS,throttling.bps-total=100000000; [ "$IOPS" != 0 ] || T=
qemu-system-x86_64 -m 4G -smp 4 -machine q35 -no-reboot -display none -nic user,model=e1000e \
  -drive file="$W/d.img",format=raw,if=none,id=d,cache=unsafe"$T" -device ide-hd,drive=d,bus=ide.0 -serial file:"$LOG" -monitor none & echo $! > "$W/qpid"
for i in $(seq "${TMAX:-1500}"); do grep -aq "SPD: fin" "$LOG" && break; sleep 1; done
sleep 1; kill "$(cat "$W/qpid")"; wait "$(cat "$W/qpid")" 2>/dev/null || true
grep -a "SPD:" "$LOG" | sed 's/^.*SPD: //' | awk '!v[$0]++'
echo "-- bytes bajados por ruta:"; awk '{n[$1] += $2} END{for (k in n) if (n[k] > 100000) print "  ", n[k], k}' "$W/req" | sort -rn | head -12
echo "-- boot.state: $(mcopy -n -i "$ESP" ::/aurora/boot.state - 2>/dev/null | tr -d '\0' | grep . | tr '\n' ' ')"
grep -aq "SPD: fin" "$LOG" || fail "no termino"
grep -aq "SPD: aurora-update.* rc=[1-9]" "$LOG" && fail "alguna orden fallo"
echo PASS
