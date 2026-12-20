#!/bin/bash
# Prueba APT/dpkg de AuroraOS en un chroot Ubuntu 24.04 (necesita root y debootstrap).
# Monta lo mismo que la ISO: wrapper, apt.conf, stubs de installer/apt y sin shadow/debconf/which...
# No es la ISO real (usa los binarios de Ubuntu), pero detecta scripts de mantenimiento que fallan.
#   sudo tests/apt/chroot-test.sh [paquete...]      (por defecto: dbus ca-certificates fontconfig-config libgtk-3-0t64 git openssh-server)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"; A=$ROOT/installer/apt; S=$A/stubs
R=${CHROOT:-/tmp/aurora-apt-chroot}; B=$R/usr/lib/aurora-apt
PK=("$@"); [ ${#PK[@]} -gt 0 ] || PK=(dbus ca-certificates fontconfig-config libgtk-3-0t64 git openssh-server)
if [ ! -d "$R/usr" ]; then
  debootstrap --variant=minbase --include=perl-base,adduser,debconf,gawk,ucf,python3-minimal --components=main,universe noble "$R" http://archive.ubuntu.com/ubuntu
fi
mkdir -p $B/bin $B/etc $B/state/lists/partial $B/cache/archives/partial $B/etc/trusted.gpg.d $B/etc/sources.list.d $B/etc/apt.conf.d $B/etc/preferences.d
if [ ! -e $B/dpkg ]; then
  for n in apt apt-get apt-cache apt-config apt-mark dpkg dpkg-deb dpkg-query dpkg-divert dpkg-statoverride dpkg-trigger update-alternatives; do
    [ -e $R/usr/bin/$n ] && mv $R/usr/bin/$n $B/bin/$n; done
  cp -a $R/var/lib/dpkg $B/dpkg; mkdir -p $B/dpkg/alternatives
fi
for n in apt apt-get apt-cache apt-config apt-mark dpkg dpkg-query dpkg-divert dpkg-statoverride dpkg-trigger update-alternatives; do
  install -m 755 $A/wrapper.sh $R/usr/bin/$n; done
install -m 644 $A/apt.conf $B/apt.conf; install -m 644 $A/sources.list $B/etc/sources.list
# lo que la ISO no trae
for n in groupadd useradd usermod userdel groupdel chage chgrp which run-parts ischroot logger su runuser pidof arch sha512sum; do
  rm -f $R/usr/sbin/$n $R/usr/bin/$n; done
rm -rf $R/usr/share/perl5/Debconf $R/usr/share/debconf/confmodule $R/usr/bin/debconf* $R/usr/sbin/dpkg-reconfigure $R/usr/bin/ucf $R/usr/bin/ucfr
# stubs, igual que el Makefile
mkdir -p $R/usr/share/debconf $R/usr/share/perl5/Debconf/Client
install -m 644 $S/confmodule $R/usr/share/debconf/confmodule
install -m 644 $S/debconf-perl/Debconf/Client/ConfModule.pm $R/usr/share/perl5/Debconf/Client/ConfModule.pm
install -m 755 $S/deb-systemd-helper $R/usr/bin/deb-systemd-helper
for n in deb-systemd-invoke invoke-rc.d update-rc.d logger chage update-shells initctl ucfr udevadm update-initramfs dpkg-reconfigure debconf-set-selections locale-gen update-locale service systemd-machine-id-setup start-stop-daemon depmod setcap; do install -m 755 $S/aurora-nop $R/usr/bin/$n; done
for n in systemctl systemd-tmpfiles systemd-sysusers which run-parts ucf chgrp ischroot lsb_release pidof runlevel arch sha512sum sha384sum sha224sum; do install -m 755 $S/$n $R/usr/bin/$n; done
for n in groupadd useradd usermod userdel groupdel nologin; do install -m 755 $S/$n $R/usr/sbin/$n; done
install -m 644 $S/aurora-useradd-lib.sh $B/aurora-useradd-lib.sh
install -m 755 $S/pam-auth-update $R/usr/sbin/pam-auth-update
cp /etc/resolv.conf $R/etc/resolv.conf
mountpoint -q $R/proc || mount -t proc proc $R/proc
mountpoint -q $R/dev || mount --bind /dev $R/dev
trap 'umount $R/dev $R/proc 2>/dev/null || true' EXIT
# paquetes base de AuroraOS: retenidos
chroot $R /bin/sh -c 'export PATH=/usr/sbin:/usr/bin:/sbin:/bin HOME=/root DEBIAN_FRONTEND=noninteractive
  for p in dpkg apt libapt-pkg6.0t64 gpgv; do echo "$p hold"; done | /usr/lib/aurora-apt/bin/dpkg --admindir=/usr/lib/aurora-apt/dpkg --set-selections
  apt-get update >/dev/null 2>&1; apt-get install -y --no-install-recommends '"${PK[*]}"' 2>&1' | tee /tmp/aurora-apt-chroot.log | grep -E "AuroraOS:|not found|No such|E: |rror" || echo "sin errores"
echo "log completo: /tmp/aurora-apt-chroot.log"
