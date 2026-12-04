# Biblioteca comun de groupadd/useradd/usermod/userdel/groupdel (sh puro, sin awk/sed).
# AuroraOS guarda las cuentas en /etc/{passwd,group,shadow,gshadow} (tmpfs sembrado).
P=${AURORA_ETC:-/etc}
die() { echo "$prog: $*" >&2; exit "${2:-1}"; }
# existe "nombre:" como primer campo en fichero $1
has_name() { while IFS= read -r l; do case "$l" in "$2":*) return 0 ;; esac; done < "$1"; return 1; }
# imprime el campo $3 (1-based) de la linea de $2 en $1
get_field() {
  gf_f=$1; gf_n=$2; gf_c=$3
  while IFS= read -r l; do
    case "$l" in
      "$gf_n":*)
        gf_old=$IFS; IFS=:; set -- $l; IFS=$gf_old
        shift $((gf_c - 1)); echo "$1"; return 0 ;;
    esac
  done < "$gf_f"
  return 1
}
# primer id libre en [$2,$3] segun campo $4 del fichero $1
free_id() {
  fi_f=$1; fi_i=$2; fi_max=$3; fi_col=$4
  while [ "$fi_i" -le "$fi_max" ]; do
    id_used "$fi_f" "$fi_i" "$fi_col" || { echo "$fi_i"; return 0; }
    fi_i=$((fi_i + 1))
  done
  return 1
}
id_used() { # fichero id columna
  iu_f=$1; iu_id=$2; iu_c=$3
  while IFS= read -r l; do
    iu_old=$IFS; IFS=:; set -- $l; IFS=$iu_old
    shift $((iu_c - 1)) 2>/dev/null
    [ "$1" = "$iu_id" ] && return 0
  done < "$iu_f"
  return 1
}
# reescribe el fichero $1: lineas "nombre:" -> funcion $3 (recibe la linea, imprime la nueva o nada)
rewrite() {
  f=$1; n=$2; fn=$3; t="$f.new.$$"; : > "$t"
  while IFS= read -r l; do
    case "$l" in "$n":*) $fn "$l" >> "$t" ;; *) printf '%s\n' "$l" >> "$t" ;; esac
  done < "$f"
  cat "$t" > "$f"; rm -f "$t"
}
