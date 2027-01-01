#!/bin/sh
# Envoltorio: apunta apt/dpkg al estado de AuroraOS y ejecuta el binario real de
# /usr/lib/aurora-apt/bin. Estado persistente: /usr/lib/aurora-apt (ext2 instalado).
# En la ISO en vivo /usr es de solo lectura: el estado va a /var/lib/aurora-apt-state
# (tmpfs /var, 1/4 de la RAM; /run es de solo 4 MB y no cabe) y solo funcionan update/search/show (no se puede instalar en una raiz ro).
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
# Sin terminal: nada de preguntas (debconf, listchanges, conffiles).
export DEBIAN_FRONTEND=noninteractive DEBCONF_NONINTERACTIVE_SEEN=true APT_LISTCHANGES_FRONTEND=none
B=/usr/lib/aurora-apt
S=$B
if ! mkdir -p $B/.rw 2>/dev/null; then
  S=/var/lib/aurora-apt-state
  if [ ! -f $S/apt.conf ]; then
    mkdir -p $S
    cp -a $B/etc $B/dpkg $S/ 2>/dev/null
    sed "s|/usr/lib/aurora-apt|/var/lib/aurora-apt-state|g" $B/apt.conf > $S/apt.conf
  fi
fi
mkdir -p /run/aurora-apt $S/state/lists/partial $S/cache/archives/partial $S/dpkg/updates $S/dpkg/info $S/dpkg/alternatives 2>/dev/null
export APT_CONFIG=$S/apt.conf
n=$(basename "$0")
# Raiz de solo lectura (ISO en vivo): dpkg no puede desempaquetar en /usr y falla con
# "error code (1)" tras decenas de avisos. Se dice claro y se sale antes.
if [ "$S" != "$B" ]; then
  for a in "$@"; do
    case "$n:$a" in
      apt:install|apt:upgrade|apt:full-upgrade|apt:reinstall|apt:remove|apt:purge|apt:autoremove|\
      apt-get:install|apt-get:upgrade|apt-get:dist-upgrade|apt-get:reinstall|apt-get:remove|apt-get:purge|apt-get:autoremove|\
      dpkg:-i|dpkg:--install|dpkg:-r|dpkg:--remove|dpkg:-P|dpkg:--purge|dpkg:--unpack|dpkg:--configure)
        echo "$n: la raiz de la ISO en vivo es de solo lectura: no se pueden instalar ni quitar paquetes." >&2
        echo "Instala AuroraOS en el disco (aurora-install) y usa 'sudo aurora-pkg install ...' desde ahi." >&2
        echo "En vivo solo funcionan: apt update, apt search, apt show, apt-cache, dpkg -l." >&2
        exit 1 ;;
    esac
  done
fi
# Paquetes base que AuroraOS no implementa (systemd, udev...): constan como instalados y
# retenidos (hold: apt no los actualiza ni los desempaqueta). Para no depender de una version
# fija, antes de apt/apt-get se iguala su version a la candidata del repositorio, asi las
# dependencias exactas (= version) entre paquetes de systemd siguen cumpliendose. Los *t64
# (libgnutls30t64...) tambien "proveen" su nombre antiguo (libgnutls30 (= version)): los .deb
# de terceros (code -> libcurl4 -> librtmp1) dependen del nombre sin t64.
case "$n" in apt|apt-get)
  # La lista de paquetes base se saca del propio status (Status: hold): no depende de que
  # exista el fichero fake-packages (en un sistema actualizado puede faltar).
  if [ -f $S/dpkg/status ]; then
    awk '/^Package: / {p=substr($0,10)} /^Status: hold / {print p}' $S/dpkg/status > $S/fake-packages.now
    [ -s $S/fake-packages.now ] && cp -f $S/fake-packages.now $B/fake-packages 2>/dev/null
  fi
  if [ -s $S/fake-packages.now ] && [ -f $S/dpkg/status ]; then
    $B/bin/apt-cache policy $(cat $S/fake-packages.now) 2>/dev/null | awk '/^[^ ].*:$/ {p=$0; sub(/:$/,"",p)} /^  Candidate: / && $2!="(none)" {print p, $2}' > $S/fake-cand
    PROV_DONE=
    if [ ! -s $S/fake-cand ]; then
      # Sin apt-cache (en el PC devolvia 0 candidatas): se leen las listas descargadas
      # directamente. noble-updates manda sobre noble-security, y esta sobre noble.
      LISTS=$(ls $S/state/lists/*_Packages 2>/dev/null)
      if [ -n "$LISTS" ]; then
        awk -v CAND=$S/fake-cand -v PROV=$S/fake-prov 'FNR==1 { r = (FILENAME ~ /-updates_/) ? 3 : (FILENAME ~ /-security_/) ? 2 : 1 }
             FILENAME==ARGV[1] { want[$0]=1; next }
             FNR==1 { ok=0 }
             /^Package: / { p=substr($0,10); ok=(p in want); v=""; pv=""; next }
             ok && /^Version: / { v=substr($0,10); next }
             ok && /^Provides: / { pv=substr($0,11); next }
             ok && /^$/ { if (v != "" && r > rank[p]) { rank[p]=r; ver[p]=v; prov[p]=pv } ok=0 }
             END { for (p in ver) { print p, ver[p] > CAND; if (prov[p] != "") print p "\t" prov[p] > PROV } }' \
             $S/fake-packages.now $LISTS 2>/dev/null
        PROV_DONE=1
      fi
    fi
    echo "AuroraOS: apt: $(wc -l < $S/fake-packages.now) paquetes base, $(wc -l < $S/fake-cand) con version candidata" >&2
    if [ -s $S/fake-cand ]; then
      # Provides reales del repositorio para esos paquetes (perl-base -> perlapi-5.38.2,
      # debconf -> debconf-2.0, mawk -> awk...): sin ellos fallan dependencias de otros paquetes.
      [ -z "$PROV_DONE" ] && $B/bin/apt-cache show $(cut -d' ' -f1 $S/fake-cand) 2>/dev/null | awk '/^Package: / {p=substr($0,10); n[p]++} /^Provides: / && n[p]==1 {print p "\t" substr($0,11)}' > $S/fake-prov
      : >> $S/fake-prov
      awk -F'\t' 'FILENAME==ARGV[1] {split($0,a," "); c[a[1]]=a[2]; next} FILENAME==ARGV[2] {pr[$1]=$2; next} /^Package: / {p=substr($0,10)} /^Provides: / && (p in c) {next} /^Version: / && (p in c) {print "Version: " c[p]; pv = pr[p]; if (p ~ /t64$/) { old = substr(p, 1, length(p) - 3); if (index(pv, old " (") == 0) pv = (pv == "" ? "" : pv ", ") old " (= " c[p] ")" } if (pv != "") print "Provides: " pv; next} {print}' $S/fake-cand $S/fake-prov $S/dpkg/status > $S/dpkg/status.new 2>/dev/null && [ -s $S/dpkg/status.new ] && mv -f $S/dpkg/status.new $S/dpkg/status || echo "AuroraOS: aviso: no se pudieron igualar las versiones de los paquetes base" >&2
    fi
  fi ;;
esac
export DPKG_ADMINDIR=$S/dpkg
# Los paquetes que declara AuroraOS no tienen ficheros: su lista en dpkg/info es vacia. Si
# falta alguna, dpkg avisa ("files list file ... missing") en cada instalacion: se repone.
if [ -f $S/dpkg/status ] && [ -w $S/dpkg/info ]; then
  awk '/^Package: / {p=substr($0,10)} /^Maintainer: AuroraOS / {print p}' $S/dpkg/status |
  while read -r p; do [ -e "$S/dpkg/info/$p.list" ] || : > "$S/dpkg/info/$p.list"; done
fi
case "$n" in dpkg-query|dpkg-divert|dpkg-statoverride|dpkg-trigger)
  set -- "--admindir=$S/dpkg" "$@" ;; esac

# Scripts de mantenimiento tolerantes. Los postinst/prerm/postrm de Ubuntu dan por hecho un
# sistema con systemd, debconf real, usuarios gestionados por shadow, etc. En AuroraOS
# algunos fallan por cosas que no aplican, y un solo fallo deja sin configurar a TODOS sus
# dependientes. Tras desempaquetar, cada script de un paquete que no sea base se envuelve:
# se ejecuta igual, pero si falla se avisa y se sigue (el paquete queda configurado).
soften() {
  for f in $(grep -L AURORA-SOFT $S/dpkg/info/*.postinst $S/dpkg/info/*.prerm $S/dpkg/info/*.postrm 2>/dev/null); do
    b=${f##*/}; stem=${b%.*}; pkg=${stem%%:*}
    grep -qx "$pkg" $B/fake-packages 2>/dev/null && continue
    # Se escribe el envoltorio aparte y se cambia al final: si algo falla a mitad, el script
    # original sigue en su sitio (dpkg no se queda sin postinst).
    printf '#!/bin/sh\n# AURORA-SOFT\n"$0.aurora" "$@"; rc=$?\n[ $rc -eq 0 ] || echo "AuroraOS: $0 devolvio $rc; se continua" >&2\nexit 0\n' > "$f.soft" || { mv -f "$f.soft" "$f.soft.bad" 2>/dev/null; continue; }
    chmod 755 "$f.soft" && cp -p "$f" "$f.aurora" && mv -f "$f.soft" "$f"
  done
}
if [ "$n" = dpkg ]; then
  set -- "--admindir=$S/dpkg" "--path-exclude=/usr/sbin/pam-auth-update" "--force-confdef" "--force-confold" "$@"
  # dpkg -i hace desempaquetar+configurar en un solo proceso: se parte en dos para poder
  # envolver los scripts entre medias (apt ya lo hace asi por su cuenta).
  inst=0; c=$#
  while [ $c -gt 0 ]; do
    a=$1; shift
    case "$a" in -i|--install) a=--unpack; inst=1 ;; esac
    set -- "$@" "$a"; c=$((c - 1))
  done
  soften
  $B/bin/dpkg "$@"; rc=$?
  soften
  if [ "$inst" = 1 ] && [ $rc -eq 0 ]; then
    $B/bin/dpkg "--admindir=$S/dpkg" --configure --pending; rc=$?
  fi
  # Programas multiplataforma recien instalados o actualizados (Firefox, Chrome, VS Code...)
  # traen "Linux" de fabrica: aurora-identidad los deja como AuroraOS (ver ese script).
  case " $* " in *" --unpack "*|*" --configure "*)
    [ $rc -eq 0 ] && [ -x /usr/bin/aurora-identidad ] && /usr/bin/aurora-identidad todo >&2 ;;
  esac
  exit $rc
fi
# polkit es solo "Recommends" de flatpak y aqui no se instalan: sin el, flatpak da
# "PolicyKit1 was not provided by any .service files". Se anade con cualquier
# "apt install flatpak", no solo con aurora-pkg.
case "$n" in apt|apt-get)
  case " $* " in *" install "*|*" reinstall "*)
    case " $* " in *" flatpak "*) set -- "$@" polkitd ;; esac ;;
  esac ;;
esac
exec $B/bin/"$n" "$@"
