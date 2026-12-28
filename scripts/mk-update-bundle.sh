#!/bin/bash
# mk-update-bundle.sh: genera el paquete de actualizacion de AuroraOS (canal dev).
#
#   scripts/mk-update-bundle.sh --genkey [--key RUTA]        (una sola vez)
#   ... --archive [--prev-manifest F --prev-version V]   formato para GitHub Releases: sin
#        espejo files/; delta.tar.xz (cambios respecto a la version previa) + full-NN.tar.xz
#        (trozos <1,5 GiB) + boot-kernel.elf/boot-initrd.tar/BOOTX64.EFI como ficheros sueltos
#   scripts/mk-update-bundle.sh --embed --sysroot sysroot    (lo llama make: deja en el
#        sysroot el manifiesto 'instalado' para que el primer update solo mande diferencias)
#   scripts/mk-update-bundle.sh --sysroot sysroot --out build/update
#        [--version V] [--key RUTA] [--kernel F --initrd F --loader F --loader-bios F]
#
# Resultado en --out (se sirve tal cual por HTTP, p. ej. python3 -m http.server):
#   channel.json   version, canal, fecha
#   MANIFEST       tipo<TAB>sha256|destino<TAB>modo<TAB>uid:gid<TAB>ruta  (una por fichero)
#   MANIFEST.sig   firma ed25519 de channel.json + MANIFEST (openssl)
#   files/<ruta>   espejo de los ficheros (el cliente baja solo los que cambian)
#   boot/          kernel.elf, initrd.tar, BOOTX64.EFI (+ sha256) para U1
# La clave publica va en installer/update-dev.pub (se instala en el sistema).
set -eu
cd "$(dirname "$0")/.."
KEY=${AURORA_UPDATE_KEY:-$HOME/.aurora-update/dev.key}
SYSROOT=sysroot; OUT=build/update; VERSION=; KERNEL=; INITRD=; LOADER=; LOADER_BIOS=; GEN=0; EMBED=0; ARCHIVE=0; PREV_MAN=; PREV_VER=
# Los ficheros del sistema instalado son de root. Quien construye (p. ej. el runner de GitHub,
# uid 1001) no lo es: el manifiesto y los tar llevarian 1001:1001 y al aplicar la actualizacion
# sudo/su dejarian de ser setuid-root. Si no se construye como root, todo se declara 0:0.
own() { if [ "$(id -u)" = 0 ]; then stat -c %u:%g "$1"; else echo 0:0; fi; }
TAROWN=; [ "$(id -u)" = 0 ] || TAROWN="--owner=0 --group=0 --numeric-owner"
while [ $# -gt 0 ]; do
  case $1 in
    --genkey) GEN=1; shift ;;
    --embed) EMBED=1; shift ;;
    --archive) ARCHIVE=1; shift ;;
    --prev-manifest) PREV_MAN=$2; shift 2 ;;
    --prev-version) PREV_VER=$2; shift 2 ;;
    --key) KEY=$2; shift 2 ;;
    --sysroot) SYSROOT=$2; shift 2 ;;
    --out) OUT=$2; shift 2 ;;
    --version) VERSION=$2; shift 2 ;;
    --kernel) KERNEL=$2; shift 2 ;;
    --initrd) INITRD=$2; shift 2 ;;
    --loader) LOADER=$2; shift 2 ;;
    --loader-bios) LOADER_BIOS=$2; shift 2 ;;
    -h|--help) sed -n 2,16p "$0"; exit 0 ;;
    *) echo "opcion desconocida: $1" >&2; exit 2 ;;
  esac
done
if [ "$GEN" = 1 ]; then
  [ ! -e "$KEY" ] || { echo "ya existe $KEY (no se sobrescribe)" >&2; exit 1; }
  mkdir -p "$(dirname "$KEY")"; umask 077
  openssl genpkey -algorithm ed25519 -out "$KEY"
  openssl pkey -in "$KEY" -pubout -out installer/update-dev.pub
  echo "Clave privada: $KEY  (guardala; no se sube al repo)"
  echo "Clave publica: installer/update-dev.pub  (hazle git add/commit)"
  exit 0
fi
[ -d "$SYSROOT" ] || { echo "no existe $SYSROOT" >&2; exit 1; }
[ "$EMBED" = 1 ] || [ -f "$KEY" ] || { echo "falta la clave $KEY: ejecuta --genkey" >&2; exit 1; }
[ -n "$VERSION" ] || VERSION="dev-$(date -u +%Y%m%d-%H%M)-$(git rev-parse --short HEAD 2>/dev/null || echo nogit)"

PRUNE=()
while read -r p; do
  case $p in ''|'#'*) continue ;; esac
  PRUNE+=( -path "./$p" -prune -o )
done < installer/update-excludes.txt

[ "$EMBED" = 0 ] || OUT=$(mktemp -d)
rm -rf "$OUT"; mkdir -p "$OUT/files"
echo "[bundle] manifiesto de $SYSROOT ..."
( cd "$SYSROOT"
  find . "${PRUNE[@]}" \( -type f -o -type l -o -type d \) ! -path . -print0 | sort -z |
  python3 -I -c '
# Una sola pasada con los sha256 en paralelo: con un sha256sum, cut y stat por
# fichero esto tardaba varios minutos.
import hashlib, os, stat, sys
from concurrent.futures import ThreadPoolExecutor
root = os.geteuid() == 0  # ver own(): sin ser root todo se declara 0:0
def line(f):
    st = os.lstat(f); own = b"%d:%d" % (st.st_uid, st.st_gid) if root else b"0:0"
    r = f[2:] if f.startswith(b"./") else f
    if stat.S_ISLNK(st.st_mode): return b"l\t%s\t120777\t%s\t%s\n" % (os.readlink(f), own, r)
    mode = b"%o" % stat.S_IMODE(st.st_mode)
    if stat.S_ISDIR(st.st_mode): return b"d\t-\t%s\t%s\t%s\n" % (mode, own, r)
    with open(f, "rb") as fh: h = hashlib.file_digest(fh, "sha256") if hasattr(hashlib, "file_digest") else hashlib.sha256(fh.read())
    return b"f\t%s\t%s\t%s\t%s\n" % (h.hexdigest().encode(), mode, own, r)
with ThreadPoolExecutor(os.cpu_count()) as ex:
    sys.stdout.buffer.writelines(ex.map(line, sys.stdin.buffer.read().split(b"\0")[:-1], chunksize=64))
' ) > "$OUT/MANIFEST"
if [ "$EMBED" = 1 ]; then
  mkdir -p "$SYSROOT/usr/share/aurora-update"
  # El propio directorio aurora-update esta en el manifiesto: se excluye su contenido variable.
  grep -v -P '\t(usr/share/aurora-update/(installed\.manifest|version))$' "$OUT/MANIFEST" > "$SYSROOT/usr/share/aurora-update/installed.manifest"
  echo "base-$(date -u +%Y%m%d-%H%M)" > "$SYSROOT/usr/share/aurora-update/version"
  rm -rf "$OUT"; echo "[bundle] manifiesto instalado embebido en $SYSROOT"; exit 0
fi
if [ "$ARCHIVE" = 0 ]; then
echo "[bundle] espejo de ficheros ..."
awk -F'\t' '$1=="f"||$1=="l"||$1=="d"{print $5}' "$OUT/MANIFEST" > "$OUT/.list"
tar -C "$SYSROOT" $TAROWN --hard-dereference --no-recursion -cf - -T "$OUT/.list" | tar -C "$OUT/files" -xpf -
rm -f "$OUT/.list"
else
rmdir "$OUT/files"
echo "[bundle] archivos para release (full en trozos, xz -${XZ_LEVEL:-6}) ..."
awk -F'\t' '$1=="f"{print $5}' "$OUT/MANIFEST" > "$OUT/.files"
# trozos de <1,5 GiB sin comprimir (los assets de GitHub admiten <2 GiB)
n=0; acc=0; : > "$OUT/.chunk"
while IFS= read -r r; do
  sz=$(stat -c %s "$SYSROOT/$r")
  if [ $((acc + sz)) -gt 1610612736 ] && [ "$acc" -gt 0 ]; then
    tar -C "$SYSROOT" $TAROWN --hard-dereference --no-recursion -cf - -T "$OUT/.chunk" | xz -T0 -${XZ_LEVEL:-6} > "$OUT/full-$(printf %02d $n).tar.xz"; n=$((n+1)); acc=0; : > "$OUT/.chunk"
  fi
  echo "$r" >> "$OUT/.chunk"; acc=$((acc + sz))
done < "$OUT/.files"
[ "$acc" -eq 0 ] || { tar -C "$SYSROOT" $TAROWN --hard-dereference --no-recursion -cf - -T "$OUT/.chunk" | xz -T0 -${XZ_LEVEL:-6} > "$OUT/full-$(printf %02d $n).tar.xz"; n=$((n+1)); }
FULLS=$(cd "$OUT" && ls full-*.tar.xz | sed 's/.*/"&"/' | paste -sd,)
DELTA_JSON=
if [ -n "$PREV_MAN" ] && [ -f "$PREV_MAN" ]; then
  awk -F'\t' 'NR==FNR{a[$5]=$0; next} $1=="f" && a[$5]!=$0 {print $5}' "$PREV_MAN" "$OUT/MANIFEST" > "$OUT/.delta"
  tar -C "$SYSROOT" $TAROWN --hard-dereference --no-recursion -cf - -T "$OUT/.delta" | xz -T0 -${XZ_LEVEL:-6} > "$OUT/delta.tar.xz"
  DELTA_JSON=",\"delta_from\":\"$PREV_VER\",\"delta\":\"delta.tar.xz\""
  echo "[bundle] delta: $(wc -l < "$OUT/.delta") ficheros"
fi
rm -f "$OUT/.files" "$OUT/.chunk" "$OUT/.delta"
fi
if [ -n "$KERNEL$INITRD$LOADER$LOADER_BIOS" ]; then
  BD="$OUT/boot"; [ "$ARCHIVE" = 0 ] || BD="$OUT"; PFX=; [ "$ARCHIVE" = 0 ] || PFX=boot-
  mkdir -p "$OUT/boot"
  [ -z "$KERNEL" ] || cp "$KERNEL" "$BD/${PFX}kernel.elf"
  [ -z "$INITRD" ] || cp "$INITRD" "$BD/${PFX}initrd.tar"
  [ -z "$LOADER" ] || cp "$LOADER" "$BD/${PFX}BOOTX64.EFI"
  [ -z "$LOADER_BIOS" ] || cp "$LOADER_BIOS" "$BD/${PFX}stage2.bin"
  # Lineas 'b' del MANIFEST (van firmadas): kernel/initrd/cargador para los slots A/B.
  for f in kernel.elf initrd.tar BOOTX64.EFI stage2.bin; do
    [ -f "$BD/${PFX}$f" ] && printf 'b\t%s\t644\t0:0\tboot/%s\n' "$(sha256sum "$BD/${PFX}$f" | cut -d' ' -f1)" "$f" >> "$OUT/MANIFEST"
  done
  [ "$ARCHIVE" = 0 ] || rmdir "$OUT/boot" 2>/dev/null || true
fi
if [ "$ARCHIVE" = 1 ]; then
  printf '{"channel":"dev","version":"%s","date":"%s","min_updater":1,"mode":"archive","full":[%s]%s}\n' "$VERSION" "$(date -u +%FT%TZ)" "$FULLS" "$DELTA_JSON" > "$OUT/channel.json"
else
  printf '{"channel":"dev","version":"%s","date":"%s","min_updater":1}\n' "$VERSION" "$(date -u +%FT%TZ)" > "$OUT/channel.json"
fi
cat "$OUT/channel.json" "$OUT/MANIFEST" > "$OUT/.signed"
openssl pkeyutl -sign -rawin -inkey "$KEY" -in "$OUT/.signed" -out "$OUT/MANIFEST.sig"
rm -f "$OUT/.signed"
echo "[bundle] $VERSION: $(grep -c '^f' "$OUT/MANIFEST") ficheros -> $OUT"
echo "[bundle] servir:  cd $OUT && python3 -m http.server 8000"
