# Auditoría de dpkg/apt en AuroraOS (2026-12-05)

Alcance: cómo se integra apt/dpkg de Ubuntu 24.04 (noble) en la ISO (`installer/apt/`, bloque `WITH_APT`
del Makefile) y qué se rompe al instalar paquetes reales. Método:

1. Análisis estático de los scripts de mantenimiento de 548 paquetes (dependencias de dbus, GTK,
   build-essential, python, git, openssh, nginx, postgresql, libreoffice, firefox, etc.) frente a
   los comandos que la ISO trae de verdad (`precompiled/`).
2. Prueba real en un chroot Ubuntu 24.04 con el wrapper, el `apt.conf` y los stubs del repo y sin
   `groupadd`, `which`, `debconf`, etc. (`tests/apt/chroot-test.sh`). No es la ISO real: usa los
   binarios de Ubuntu, pero ejecuta los scripts de mantenimiento de verdad.

## Hallazgos corregidos

| # | Problema | Efecto | Arreglo |
|---|----------|--------|---------|
| 1 | 38 paquetes de la ISO sin registrar en dpkg (`dpkg`, `apt`, `libapt-pkg6.0t64`, `gpgv`, `libgnutls30t64`, `libselinux1`, `libsystemd0`, `libzstd1`, …) | Un paquete que dependiera de ellos los descargaba y **pisaba `/usr/bin/dpkg` (el wrapper) y las librerías de apt**. Reproducido en el chroot | `installer/apt/status`: ahora constan como `hold ok installed` (80 paquetes base, todos retenidos) |
| 2 | apt reemplazaba paquetes base (`libc6`, `util-linux`, `libpam0g`…) | `libc.so.6` desaparecía a mitad de instalación | `hold` + versión igualada a la candidata antes de cada `apt` (`fake-packages` + wrapper) |
| 3 | Un `postinst` fallido dejaba sin configurar a todos sus dependientes | Cascada de `dependency problems` | El wrapper de `dpkg` envuelve `postinst/prerm/postrm` de los paquetes no base: si fallan, avisa (`AuroraOS: … se continua`) y sigue. Probado en el chroot |
| 4 | `dpkg -i` desempaqueta y configura en un solo proceso | No se pueden envolver los scripts | Se parte en `--unpack` + `--configure --pending` |
| 5 | Faltaban comandos que usan los scripts | `groupadd`, `logger`, `which`, `run-parts`, `ucf(r)`, `systemctl`, `systemd-sysusers/tmpfiles`, `chgrp`, `ischroot`, `lsb_release`, `pidof`, `nologin`, `sha512sum`, `udevadm`, `update-initramfs`, `service`… | `installer/apt/stubs/` (usuarios reales sobre `/etc/passwd`/`group`, sysusers y tmpfiles mínimos; el resto, no-ops) |
| 6 | `debconf` real ausente | `libpam-runtime` y otros fallaban al cargar `Debconf::Client::ConfModule` | `confmodule` en sh y módulo Perl mínimos; `pam-auth-update` excluido (AuroraOS gestiona `/etc/pam.d`) |
| 7 | Sin terminal, dpkg/debconf podían preguntar | Bloqueos | `DEBIAN_FRONTEND=noninteractive`, `--force-confdef --force-confold` |
| 8 | `.deb` descargados se quedaban en la raíz en RAM | Doble uso de espacio | `APT::Keep-Downloaded-Packages "false"` |
| 9 | `root.img` con pocos inodos | `No space left` con GB libres | +1 inodo por 16 KiB de holgura (e24275d1) |
| 10 | La ISO trae GTK, Mesa, X11, GLib... sin registrar: apt los descargaba y pisaba (200 paquetes para VS Code, libllvm incluida) | `scripts/gen-apt-status.py` registra en hold, al construir, los paquetes Ubuntu cuyas librerias `lib*.so.N` estan todas en el sysroot (indice Contents de Ubuntu, cacheado en `build/apt/contents`) |

## Riesgos conocidos (no corregidos)

1. **(Resuelto) `/etc` y `/var` eran tmpfs** (`kernel/tmpfs.c`: 4 MB con lista fija de semillas),
   pero el estado de dpkg persiste en `/usr/lib/aurora-apt` en el sistema instalado. Tras
   reiniciar, los conffiles y `/etc/alternatives` desaparecían y dpkg creía que existían.
   Ahora `aurora-boot` no enlaza el `/etc` ni el `/var` del kernel cuando la raíz es escribible
   (ISO en vivo con COW o sistema instalado): se usan los de la raíz (disco), como en Linux. Los
   tmpfs solo rellenan lo que falte (nunca pisan) y siguen para `/run`, `/tmp` y `/dev/shm`. En el
   live, las cuentas de `/data/etc/{passwd,group,shadow}` mandan sobre las de la imagen. `/var`
   recibe el esqueleto FHS (`log`, `lib`, `cache`, `spool`, `tmp` 1777, `run -> ../run`) y
   `/var/lib/dpkg -> /usr/lib/aurora-apt/dpkg`. Con raíz de solo lectura (`ro`) todo sigue como
   antes. **Sin probar en la ISO**: es un cambio de arranque.
2. **Ficheros de la ISO que no vienen de dpkg** (python3, perl, git, curl, openssl, GTK/Mesa/Wayland
   en `precompiled/`): dpkg no los conoce, así que apt puede instalar el paquete Ubuntu encima
   (ya pasó con `libgtk-3-0t64` o `libdrm`). Funciona mientras la ABI coincida (glibc 2.39), pero
   puede degradar versiones propias. Recomendación: registrarlos también como paquetes retenidos
   en `status` según se vaya viendo cuáles se pisan.
3. **`preinst` no se puede envolver** (dpkg lo ejecuta nada más extraer). Si falla, aborta el
   paquete. Entre los 548 analizados solo usan comandos que no hay: `dirmngr`, `convert`, `rsync`,
   `busctl` (paquetes concretos).
4. **El "continuar tras fallo" oculta fallos reales**: un paquete queda "instalado" aunque su
   `postinst` no creara un usuario o un fichero. Hay que leer los `AuroraOS: … se continua`.
5. **Paquetes retenidos no reciben actualizaciones** (seguridad de `libc6`, `libgnutls`…) salvo
   que se actualice la ISO.
6. `/var` es tmpfs: no existe `/var/lib/dpkg`; los scripts que lean ese camino a mano fallarán
   (casi todos usan `dpkg`/`dpkg-query`, que sí llevan `--admindir`).
7. Paquetes con servicios (nginx, postgresql, cups…) se instalan, pero no arrancan: no hay systemd
   ni runlevels (`invoke-rc.d`, `service`, `systemctl` son no-ops).

## Cómo repetir la prueba

```
sudo tests/apt/chroot-test.sh                # conjunto por defecto
sudo tests/apt/chroot-test.sh nginx cups-daemon
```

Muestra solo las líneas con `AuroraOS:`, `not found`, `No such`, `E:` o `rror`; el log completo
queda en `/tmp/aurora-apt-chroot.log`.
