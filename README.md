# Aurora OS

Aurora OS es un sistema operativo **bare-metal de 64 bits (x86_64)** escrito desde cero, con arranque **UEFI y BIOS**, kernel monolítico con SMP, memoria virtual, procesos aislados en Ring 3, una **capa de compatibilidad con Linux**, drivers de kernel (`.kur`) y de usuario (`.aur`) y un escritorio gráfico propio con estilo macOS y personalidad Aurora (verde aurora `#3EE89B` como identidad).

El objetivo es un sistema **completo y usable**: que arranque en un PC real, instale en disco, tenga red, gráficos acelerados, aplicaciones propias, apps de Linux y Windows (Wine) y herramientas para compilarse a sí mismo.

> **Idioma:** el proyecto, sus comentarios y su documentación están en español.

## La libc es solo glibc

Aurora usa **glibc 2.39** (la de Ubuntu 24.04) en todo el sistema. No hay musl ni BusyBox:

- los programas de Linux (bash, coreutils, Python, Perl, Git, apt/dpkg, GTK, Qt, Mesa, Wine…) son binarios de Ubuntu sin tocar que corren sobre la capa de compatibilidad Linux del kernel con las bibliotecas de `libs/glibc/`;
- las apps y herramientas propias de Aurora (`init`, Terminal, Archivos, Calculadora, Notas, Imágenes, Configuración, Monitor, instalador, `aurora-run`…) viven en `user/glibc/` y se enlazan **estáticas contra glibc 2.39**;
- el compilador sale de `scripts/glibc-cc.sh`: toolchain propio si existe, y si no `gcc` del host contra un sysroot con la glibc 2.39 de Ubuntu (puente que también vale en Kali/Debian). Ver [Toolchain](#toolchain-glibc-propio).

## Estado actual

Leyenda: ✅ hecho y probado en QEMU · 🧪 hecho, pendiente de probar en hardware real · 🟡 parcial · ⬜ pendiente. El detalle y la fecha de cada cosa están en el plan correspondiente.

| Área | Estado | Notas |
|---|---|---|
| Boot UEFI + BIOS, ELF64, GOP, ISO live, instalador a disco | ✅ | «Raíz en el medio» ([docs/Arranque_Raiz_en_Medio.md](docs/Arranque_Raiz_en_Medio.md)); instalador gráfico `aurora-installer` |
| Kernel: GDT/IDT, PMM/buddy/slab, paging, demand paging, COW en `fork`, NX/SMEP/SMAP | ✅ | |
| SMP (ACPI/MADT, LAPIC/IOAPIC, IPI, TLB shootdown), scheduler, hilos, futex | ✅ | [SMP_Impl.md](SMP_Impl.md) |
| Sistemas de ficheros: FAT32, ext2/ext4, ISO9660, tmpfs, devtmpfs, procfs, sysfs | ✅ | ext4 con diario y recuperación ([docs/Plan_Ext4.md](docs/Plan_Ext4.md), [docs/Plan_Ext2.md](docs/Plan_Ext2.md)); NTFS no |
| Almacenamiento: ATA, AHCI/SATA, particiones MBR/GPT/EBR | ✅ | |
| ABI Linux x86_64 (≈ cientos de syscalls, epoll, signalfd, memfd, SysV shm/sem/msg, AF_UNIX, netlink, rseq…) | ✅ | Pruebas en `tests/compat/` |
| Usuarios y permisos reales: login, `su`, `sudo`, `passwd`, setuid, `/etc/shadow` | ✅ | [Plan_Usuarios.md](Plan_Usuarios.md) |
| Drivers de usuario `.aur` (AHCI, xHCI, PS/2…) y de kernel `.kur` | ✅ | |
| **LinuxKPI**: drivers de Linux 6.18 cargados como `.kur` | ✅ | Capas L0–L7 y L9 (IOMMU, pm_runtime, suspend, ASPM…) en [Plan_LinuxKPI.md](Plan_LinuxKPI.md) |
| Seguridad: IOMMU/VT-d, verificación de módulos `.kur` | 🟡 | IOMMU solo con `iommu=on`, y los dispositivos sin dominio privado quedan en pass-through; los `.kur` llevan SHA-256 pero **no firma** ([docs/Verificacion_Revision.md](docs/Verificacion_Revision.md), [docs/Plan_Seguridad.md](docs/Plan_Seguridad.md) en la rama `claude/project-thread-e24qbf`) |
| Gráficos: Intel i915 (Haswell…), virtio-gpu, bochs, simpledrm | ✅ / 🧪 | i915 se prueba en un portátil Haswell |
| Gráficos: NVIDIA RTX 4060 (módulos abiertos, modeset, Vulkan/GL) | 🧪 | ≈ 52-56 fps en `vkcube`; ver [Plan_NVIDIA.md](Plan_NVIDIA.md) |
| Red: pila TCP/IP propia (ARP, IP, ICMP, UDP, TCP, DHCP, DNS) | ✅ | |
| Red cableada: e1000e, igb, e1000, virtio-net ✅; igc, r8169, alx, tg3 y más 🧪 | ✅ / 🧪 | [docs/Inventario_Drivers_Red.md](docs/Inventario_Drivers_Red.md) |
| Wi-Fi: cfg80211 + mac80211 + iwlwifi (AX201, AC 3160) | 🧪 | WPA2-PSK y red abierta; sin WPA3/TKIP/802.1X. Simulador `lkpi_wlansim` en QEMU |
| Bluetooth: HCI + btusb, `aurora-bt` (escaneo, emparejado, teclados HID) | 🧪 | [Plan_Bluetooth.md](Plan_Bluetooth.md) |
| USB: xHCI, hubs, almacenamiento, HID | ✅ / 🧪 | |
| Energía: ACPI S5, botón de encendido, reinicio con cadena de fallbacks | ✅ / 🧪 | S3/S4 reales pendientes ([Plan_Power.md](Plan_Power.md)) |
| Escritorio Aurora: compositor, Dock, lanzador, Alt+Tab, encajar ventanas, notificaciones, pantalla de bloqueo y login, modo claro/oscuro, fondos | ✅ | Diseño en [docs/Diseno_Identidad_Grafica.md](docs/Diseno_Identidad_Grafica.md) |
| Wayland propio (`aurora-wayland`), Xwayland, GTK3/Qt5 con tema Aurora | ✅ | [docs/Wayland_Estado_y_Decisiones.md](docs/Wayland_Estado_y_Decisiones.md) |
| Wine 11 (Windows en ventanas Aurora) | 🟡 | `notepad`, `winemine`, `winecfg` funcionan; fallos con GPU NVIDIA real |
| Apps nativas: Terminal, Archivos, Calculadora, Notas, Imágenes, Configuración, Monitor, Aplicaciones | ✅ | |
| Apps de Linux: bash, Python 3.12, Perl, Git, apt/dpkg de Ubuntu 24.04, nano, less… | ✅ | |
| **Autocompilación**: gcc/g++ 13, binutils, make, nasm, xorriso… dentro de la ISO | 🟡 | `aurora-src` extrae el código; compila hello y paquetes pequeños. Ver [docs/Plan_GCC_Autocompilacion.md](docs/Plan_GCC_Autocompilacion.md) |
| Toolchain glibc propio (`x86_64-pc-aurora-gnu`) | 🟡 | Cross compilado desde el host; ver [Toolchain](#toolchain-glibc-propio) |
| Seguridad avanzada: ASLR/KASLR, canarios en el kernel, sandboxing | ⬜ | |

## Hoja de ruta (futuras cosas)

Orden aproximado de prioridad. El detalle técnico vive en cada plan; los hitos cerrados se quedan en [ROADMAP.md](ROADMAP.md).

1. **Probar en hardware real lo hecho en QEMU** (lo que más pesa): `igc`/`r8169`/`alx`, Wi-Fi AX201, Bluetooth, NVIDIA con 3D estable a 60 Hz (rejilla de vblank en `claude/nvidia-vblank-arranque`), i915 en el portátil Haswell y `make iso` en las dos máquinas.
2. **Toolchain y autocompilación** ([Plan_GCC_Autocompilacion.md](docs/Plan_GCC_Autocompilacion.md)): sustituir el `gcc` del host por el cross propio en todo el build, binutils/GCC/glibc construidos desde fuentes con bootstrap de 3 etapas, y compilar kernel e ISO dentro de AuroraOS.
3. **Rendimiento**: medir con KVM los fallos de página lentos (`PF-SLOW`), arranque de apps GTK/Qt, reloj del kernel a 1 kHz ([docs/Evaluacion_Reloj_Kernel.md](docs/Evaluacion_Reloj_Kernel.md)).
4. **Gráficos**: explicit sync y modo MAILBOX en NVIDIA, multi-monitor y cambio de resolución en caliente, Wine con aceleración.
5. **Red**: Wi-Fi Realtek/MediaTek/Atheros, Ethernet por USB, WPA3/TKIP/802.1X, `/var` persistente ([Plan_Red.md](Plan_Red.md)).
6. **Energía**: S3 (suspensión) y S4 reales, gestión de batería ([Plan_Power.md](Plan_Power.md)).
7. **Almacenamiento**: NVMe, fase E8 de ext2/ext4, instalación guiada con particionado.
8. **Máquina virtual mínima** para Windows (`aurora-vm`, rama `claude/mini-vm-teclado`, pendiente de fusionar).
9. **Seguridad**: ASLR/KASLR, hardening de syscalls, capabilities y sandboxing, TLS.
10. **Documentación y SDK**: guía de compilación de apps para Aurora con el toolchain propio.

## Compilar

El `Makefile` prepara el entorno solo (`make env`: paquetes del host, sysroot de glibc 2.39, pila Wayland, fuentes de Linux fijadas para LinuxKPI). Necesita red la primera vez.

```bash
# Debian / Ubuntu / Kali
sudo apt install build-essential nasm clang lld qemu-system-x86 ovmf mtools \
     dosfstools xorriso gdisk python3 python3-pil zstd rsync patch git curl

make iso                      # genera aurora.iso (live USB/CD, UEFI y BIOS)
make run-iso                  # arranca la ISO en QEMU
```

Variables útiles: `WITH_NVIDIA=0`, `WITH_MESA=0` (ISO mucho más ligera, sin NVIDIA ni Mesa), `WITH_DEVTOOLS=0`, `WITH_SOURCE=0`, `KUR_CC=gcc`, `GLIBC_CC=...` (fuerza el compilador del userland), `SKIP_ENV=1`.

Otros destinos: `make run`, `make run-smp-kvm`, `make run-smp-kvm-ahci` (Q35 + AHCI + SMP con KVM), `make installer-iso`, `make clean`.

Apps nativas por separado: `make -C user/glibc` (compila y copia a `sysroot/usr/bin`).

### Toolchain glibc propio

`scripts/glibc-cc.sh` decide con qué compilador se construye el userland, siempre contra glibc 2.39:

1. `GLIBC_CC=...` si lo defines tú;
2. el cross propio `build/aurora-toolchain/bin/x86_64-pc-aurora-gnu-gcc` (`scripts/build-aurora-toolchain.sh`: binutils 2.42 + GCC 13.3 parcheados contra el sysroot de Aurora);
3. el `gcc` del host con `--sysroot=build/aurora-sysroot`, que se crea la primera vez con las cabeceras y `libc.a` de Ubuntu noble (`scripts/fetch-devtools.sh` + `scripts/mk-aurora-sysroot.sh`);
4. el `gcc` nativo (dentro de AuroraOS).

El plan completo (qué falta para construir glibc y GCC desde fuentes sin depender del host) está en [docs/Plan_Toolchain_glibc.md](docs/Plan_Toolchain_glibc.md).

## Probar

```bash
# Suite del kernel (en QEMU) y batería completa
python3 scripts/qemu-drive.py -t 1500 -m 6G --cmdline "lkpi.auto=off" --done 'passed, '
python3 scripts/qemu-drive.py -t 1500 -m 6G --cmdline "lkpi.auto=off" \
        --boot-test /usr/bin/lkpi_test --done 'LKPI-TEST:'
```

Las pruebas de userland están en `tests/` (compatibilidad Linux en `tests/compat/`, ext2 en `tests/ext2/`, Wayland en `tests/wayland/`, LinuxKPI en `tests/linuxkpi/`). `scripts/qemu-live-test.sh`, `session-test.sh` y `users-test.sh` cubren el arranque, la sesión y el login. Sin KVM (TCG) todo es mucho más lento.

## Estructura del repositorio

```
AuroraOS/
├── bootloader/          # UEFI (clang + lld-link) y BIOS
├── kernel/              # Kernel monolítico: mm, sched, vfs, ext2/fat32, net/, gfx/, drm/, linuxkpi/, tests/
├── user/
│   ├── apps/            # Apps con la ABI Aurora nativa (pruebas de memoria, ELF, IPC...)
│   ├── glibc/           # init, apps de escritorio y herramientas (estáticas, glibc 2.39)
│   ├── aurora-wayland/  # Servidor Wayland y puente X11
│   ├── aurora-users/    # login, su, sudo, passwd
│   └── aurora-gtk-module, aurora-qt-theme   # tema Aurora para GTK y Qt
├── libs/glibc/          # glibc 2.39 y bibliotecas de ejecución (Ubuntu 24.04)
├── drivers/             # Drivers de usuario .aur
├── precompiled/         # Binarios de Ubuntu ya preparados (bash, coreutils, weston, foot...)
├── installer/           # Instalador y lista de exclusiones del initrd
├── scripts/             # Build, fetch de dependencias, pruebas en QEMU, toolchain
├── tests/               # Pruebas de userland, compat, ext2, LinuxKPI, Wayland
├── docs/                # Planes y notas de diseño
└── Plan_*.md, ROADMAP.md, TODO.md
```

## Documentación

[ROADMAP.md](ROADMAP.md) (hitos cerrados) · [TODO.md](TODO.md) · [Plan_LinuxKPI.md](Plan_LinuxKPI.md) · [Plan_NVIDIA.md](Plan_NVIDIA.md) · [Plan_Red.md](Plan_Red.md) · [Plan_Bluetooth.md](Plan_Bluetooth.md) · [Plan_Power.md](Plan_Power.md) · [Plan_Usuarios.md](Plan_Usuarios.md) · [Plan_Wayland_Unificado.md](Plan_Wayland_Unificado.md) · [docs/Plan_Ext2.md](docs/Plan_Ext2.md) · [docs/Plan_Ext4.md](docs/Plan_Ext4.md) · [docs/Plan_GCC_Autocompilacion.md](docs/Plan_GCC_Autocompilacion.md) · [docs/Plan_Toolchain_glibc.md](docs/Plan_Toolchain_glibc.md) · [glibc_port.md](glibc_port.md)

## Filosofía

Corrección, aislamiento, observabilidad, funcionalidad y rendimiento, por ese orden. Cada corrección importante debe llevar, cuando se pueda, una regresión automatizada.
