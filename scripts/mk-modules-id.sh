#!/bin/bash
# Identifica el juego de modulos LinuxKPI del sysroot en lib/modules/linuxkpi/id. El initrd de arranque
# lleva una copia: aurora-boot solo deja que el kernel cargue los modulos de la raiz si coinciden.
# Uso: scripts/mk-modules-id.sh <sysroot>
set -e
cd "${1:?sysroot}/lib/modules/linuxkpi"
find . -name '*.kur' -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum | cut -d' ' -f1 > id.new
if cmp -s id.new id; then rm -f id.new; else mv -f id.new id; fi
