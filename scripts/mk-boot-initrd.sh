#!/bin/bash
# Genera el initrd MINIMO del sistema instalado (va en la ESP del disco):
#   /usr/bin/init = aurora-boot (monta root=, pivot_root, exec del init real),
#   /etc (semillas del tmpfs de /etc, las lee el kernel antes del pivot),
#   drivers .aur/.kur que el kernel necesita ANTES de montar la raiz (almacenamiento y pantalla),
#   /system (config, iconos, fondo por defecto).
# El resto de modulos y TODO el firmware de red, Bluetooth, sonido y NVIDIA se quedan en la raiz: el
# kernel los carga cuando aurora-boot la ha montado (/proc/lkpi_boot). En la ESP tienen que caber varias
# copias de kernel+initrd (la que funciona y la que se prueba al actualizar).
# Uso: scripts/mk-boot-initrd.sh <sysroot> <salida.tar>
set -e
SYS=${1:?sysroot}; OUT=${2:?salida}
BOOT=$(dirname "$0")/../user/glibc/aurora-boot
[ -x "$BOOT" ] || { echo "falta $BOOT"; exit 1; }
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mkdir -p "$T/usr/bin" "$T/usr/lib" "$T/lib" "$T/system"
mkdir -p "$T"/{proc,dev,sys,run,tmp,newroot,oldroot,data,root,bin,sbin}
cp "$BOOT" "$T/usr/bin/init"
# e2fsck estatico: reparar la raiz tras un apagado brusco, antes de montarla.
mkdir -p "$T/usr/sbin"
for f in "$SYS/usr/sbin/e2fsck" "$(dirname "$0")/../precompiled/usr/sbin/e2fsck"; do [ -x "$f" ] && { cp "$f" "$T/usr/sbin/e2fsck"; break; }; done
# Los drivers .aur (ahci, xhci, ps2...) son ELF dinamicos: necesitan ld.so + libc.
mkdir -p "$T/lib64" "$T/lib/x86_64-linux-gnu" "$T/usr/lib/x86_64-linux-gnu"
cp -aL "$SYS/lib64/ld-linux-x86-64.so.2" "$T/lib64/"
for l in ld-linux-x86-64.so.2 libc.so.6 libm.so.6 libgcc_s.so.1 libtinfo.so.6; do
  for d in lib/x86_64-linux-gnu usr/lib/x86_64-linux-gnu; do
    [ -e "$SYS/$d/$l" ] && cp -aL "$SYS/$d/$l" "$T/$d/"
  done
done
[ -d "$SYS/etc" ] && cp -a "$SYS/etc" "$T/"
[ -d "$SYS/usr/lib/aur" ] && cp -a "$SYS/usr/lib/aur" "$T/usr/lib/"
# Modulos previos a la raiz. Uno de la lista no puede depender de otro que no este en ella.
EARLY="linuxkpi lkpi_drm lkpi_ttm lkpi_drm_display lkpi_i915 lkpi_bochs lkpi_simpledrm
       lkpi_virtio lkpi_virtio_gpu lkpi_mmc lkpi_sdhci lkpi_rtsx_pci lkpi_rtsx_sdmmc"
if [ -d "$SYS/lib/modules" ]; then
  (cd "$SYS" && tar --exclude='lib/modules/linuxkpi/*' -cf - lib/modules) | tar -xf - -C "$T"
  for m in $EARLY; do
    [ -f "$SYS/lib/modules/linuxkpi/$m.kur" ] || { echo "[boot-initrd] falta $m.kur" >&2; exit 1; }
    cp -a "$SYS/lib/modules/linuxkpi/$m.kur" "$T/lib/modules/linuxkpi/"
  done
  # Pruebas del kernel (suite en maquina virtual): corren mientras se monta la raiz.
  [ -d "$SYS/lib/modules/linuxkpi/tests" ] && cp -a "$SYS/lib/modules/linuxkpi/tests" "$T/lib/modules/linuxkpi/"
  cp "$SYS/lib/modules/linuxkpi/id" "$T/lib/modules/linuxkpi/id"   # scripts/mk-modules-id.sh
fi
# Firmware: solo el de los modulos de arriba (i915) y el de la prueba del kernel.
mkdir -p "$T/lib/firmware"
for d in i915 aurora; do [ -d "$SYS/lib/firmware/$d" ] && cp -a "$SYS/lib/firmware/$d" "$T/lib/firmware/"; done
# /system sin el catalogo completo de fondos (solo el de por defecto).
(cd "$SYS" && tar --exclude='system/wallpapers/*' -cf - system) | tar -xf - -C "$T"
mkdir -p "$T/system/wallpapers"
cp -a "$SYS"/system/wallpapers/aurora-viva.bmp "$SYS"/system/wallpapers/aurora-amanecer.bmp "$T/system/wallpapers/" 2>/dev/null || true
# Relleno de 1 MiB al FINAL del tar: si el ultimo trozo del fichero no llega bien
# al disco (visto en el Portege: el ultimo fichero, lkpi_ttm.kur, desaparecia y con
# el i915 no cargaba), solo se pierde esto. El kernel para de leer al no ver "ustar".
head -c 1048576 /dev/zero > "$T/.aurora-pad"
# Mismo contenido = mismo fichero (orden y fechas fijos): si no, aurora-update veria un initrd "nuevo" en
# cada compilacion y pediria reiniciar sin necesidad.
REPRO="--format=ustar --owner=0 --group=0 --numeric-owner --sort=name --mtime=@1767225600"
tar $REPRO --exclude=./.aurora-pad -cf "$OUT" -C "$T" .
tar $REPRO -rf "$OUT" -C "$T" ./.aurora-pad
ls -lh "$OUT"
# Tope: con mas, kernel+initrd dejarian de caber tres veces en la ESP de 512 MiB y las actualizaciones
# fallarian en los equipos ya instalados. Lo que no haga falta para montar la raiz no va aqui.
MAX_MB=${BOOT_INITRD_MAX_MB:-64}
if [ "$(stat -c %s "$OUT")" -gt $((MAX_MB * 1048576)) ]; then
  echo "[boot-initrd] ERROR: $OUT pasa de $MAX_MB MiB. Lo mas grande:" >&2
  tar -tvf "$OUT" | sort -k3 -nr | head -8 >&2; rm -f "$OUT"; exit 1
fi
