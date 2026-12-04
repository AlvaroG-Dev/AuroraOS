#!/bin/sh
# Envoltorio: apunta apt/dpkg al estado de AuroraOS y ejecuta el binario real de
# /usr/lib/aurora-apt/bin. Estado persistente: /usr/lib/aurora-apt (ext2 instalado).
# En la ISO en vivo /usr es de solo lectura: el estado va a /var/lib/aurora-apt-state
# (tmpfs /var, 1/4 de la RAM; /run es de solo 4 MB y no cabe) y solo funcionan update/search/show (no se puede instalar en una raiz ro).
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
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
# dependencias exactas (= version) entre paquetes de systemd siguen cumpliendose.
case "$n" in apt|apt-get)
  if [ -s $B/fake-packages ] && [ -f $S/dpkg/status ]; then
    $B/bin/apt-cache policy $(cat $B/fake-packages) 2>/dev/null | awk '/^[^ ].*:$/ {p=$0; sub(/:$/,"",p)} /^  Candidate: / && $2!="(none)" {print p, $2}' > $S/fake-cand
    if [ -s $S/fake-cand ]; then
      awk 'NR==FNR {c[$1]=$2; next} /^Package: / {p=substr($0,10)} /^Version: / && (p in c) {print "Version: " c[p]; next} {print}' $S/fake-cand $S/dpkg/status > $S/dpkg/status.new 2>/dev/null && [ -s $S/dpkg/status.new ] && mv -f $S/dpkg/status.new $S/dpkg/status
    fi
  fi ;;
esac
export DPKG_ADMINDIR=$S/dpkg
case "$n" in dpkg|dpkg-query|dpkg-divert|dpkg-statoverride|dpkg-trigger)
  set -- "--admindir=$S/dpkg" "--path-exclude=/usr/sbin/pam-auth-update" "$@" ;; esac
exec $B/bin/"$n" "$@"
