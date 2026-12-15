#!/bin/bash
# Genera la imagen de la RAIZ del sistema vivo (ISO / USB): un ext2 de solo
# lectura con TODO el sysroot, que el initrd minimo (aurora-boot) monta con
# root=LABEL=AURORALIVE. Asi el initrd cargado en RAM es de ~40 MB en lugar de
# 1,5-2 GB y el resto se lee del propio medio bajo demanda.
#
# Uso: scripts/mk-root-img.sh <sysroot> <salida.img> [etiqueta] [lista-exclusion]
#   lista-exclusion: fichero con patrones de tar --exclude (ISO instaladora).
#
# ext4 (por omision; ROOT_FS=ext2 vuelve a ext2) con 4 KiB: extents + flex_bg,
# sin journal ni checksums (medio de solo lectura con capa COW en RAM). Solo
# usa opciones que soporta el kernel. Propietario: con usuario normal se usa un user namespace
# (unshare -r) para que todo salga como root:root, igual que el tar del initrd.
set -e
SYS=${1:?sysroot}; OUT=${2:?salida.img}; LABEL=${3:-AURORALIVE}; EXCL=${4:-}
export PATH="$PATH:/sbin:/usr/sbin"
command -v mke2fs >/dev/null || { echo "[root.img] falta mke2fs (paquete e2fsprogs)"; exit 1; }

# Puntos de montaje: aurora-boot hace bind de los montajes del kernel y pivot_root, y en una raiz de solo lectura no puede crearlos.
for d in oldroot newroot proc dev sys run tmp mnt media cdrom data var etc root home; do mkdir -p "$SYS/$d"; done
SRC=$SYS; STAGE=
cleanup() { if [ -n "$STAGE" ]; then rm -rf "$STAGE"; fi; }
trap cleanup EXIT
if [ -n "$EXCL" ]; then
  STAGE=$(mktemp -d "$(dirname "$OUT")/rootstage.XXXXXX")
  tar -C "$SYS" --exclude-from="$EXCL" -cf - . | tar -C "$STAGE" -xpf -
  SRC=$STAGE
fi

# Tamano: bloques de datos (redondeo a 4 KiB por fichero) + indirectos +
# tablas de inodos + margen. Si mke2fs se queda sin espacio se reintenta con
# mas margen.
nfiles=$(find "$SRC" | wc -l)
data_blocks=$(find "$SRC" -type f -printf '%s\n' | awk '{b+=int(($1+4095)/4096)} END{print b+0}')
nmeta=$(find "$SRC" \( -type d -o -type l \) | wc -l)
inodes=$(( nfiles + nfiles / 20 + 500 ))
base=$(( data_blocks + data_blocks / 1000 + nmeta + inodes * 256 / 4096 + 2048 ))

ROOT_FS=${ROOT_FS:-ext4}
case "$ROOT_FS" in
  ext4) FEATS=none,extent,flex_bg,huge_file,dir_nlink,extra_isize,sparse_super,large_file,filetype,ext_attr,dir_index ;;
  ext2) FEATS=none,sparse_super,large_file,filetype,ext_attr,dir_index ;;
  *) echo "[root.img] ROOT_FS debe ser ext4 o ext2"; exit 1 ;;
esac

run_mke2fs() {
  local blocks=$1
  rm -f "$OUT"
  local cmd=(mke2fs -q -F -t "$ROOT_FS" -b 4096 -I 256 -L "$LABEL" -m 0 -N "$inodes"
             -O "$FEATS"
             -E root_owner=0:0 -d "$SRC" "$OUT" "$blocks")
  if [ "$(id -u)" = 0 ]; then
    "${cmd[@]}"
  elif unshare -r true 2>/dev/null; then
    unshare -r "${cmd[@]}"
  else
    echo "[root.img] AVISO: sin root ni user namespaces: los ficheros quedaran con tu uid" >&2
    "${cmd[@]}"
  fi
}

# Holgura libre para escribir en el live (la raiz va en RAM con COW: apt install, etc.).
PAD_MB=${ROOT_PAD_MB:-1536}
# Inodos libres para el vivo: sin esto dpkg agota los inodos (ENOSPC con GB libres). 1 por cada 16 KiB de holgura.
inodes=$(( inodes + PAD_MB * 64 ))
base=$(( base + PAD_MB * 64 * 256 / 4096 ))
blocks=$(( base + base / 100 + 2048 + PAD_MB * 256 ))   # +1 %, 8 MiB y holgura
for try in 1 2 3 4; do
  if run_mke2fs "$blocks" 2>"$OUT.err"; then rm -f "$OUT.err"; break; fi
  if [ "$try" = 4 ]; then cat "$OUT.err"; rm -f "$OUT.err"; exit 1; fi
  blocks=$(( blocks + blocks / 20 ))
done

# Ajustar el tamano al contenido real (no hace falta: el margen es pequeno) y
# comprobar el sistema de ficheros.
e2fsck -fn "$OUT" >/dev/null || { echo "[root.img] e2fsck -fn fallo"; exit 1; }
# Etiqueta de solo lectura: marcar como limpio y sin montajes.
echo "[root.img] $(du -h --apparent-size "$OUT" | cut -f1) $ROOT_FS '$LABEL' ($nfiles ficheros)"
