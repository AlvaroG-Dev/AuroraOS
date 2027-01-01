# Raíz en el medio de arranque y detección del disco de arranque

## Problema
El cargador copiaba **todo** el sysroot (initrd.tar, ~1,8 GB) a RAM, y por
debajo de 4 GiB si podía: hacían falta ~6 GB de RAM y un hueco contiguo enorme.

## Solución (`ROOT_ON_MEDIA=1`, por omisión)
* **initrd mínimo** (`build/boot-initrd.tar`, ~30 MB; `scripts/mk-boot-initrd.sh`):
  `aurora-boot` + drivers de almacenamiento y pantalla + /etc (semillas) + /system.
  Los demás módulos LinuxKPI (Wi-Fi, Bluetooth, sonido, NVIDIA...) y su firmware están solo en la
  raíz: el kernel los deja pendientes y los carga cuando `aurora-boot` escribe `load` en
  `/proc/lkpi_boot`, con la raíz montada y antes de `init`. `lib/modules/linuxkpi/id`
  (`scripts/mk-modules-id.sh`) identifica el juego de módulos; si el de la raíz no es el del initrd
  no se cargan.
  Es el mismo que ya usaban los sistemas instalados.
* **Raíz completa** = `build/root.img`, un ext2 de 4 KiB con etiqueta
  `AURORALIVE` (`scripts/mk-root-img.sh`), de solo lectura. Va como fichero de la
  ISO (`/aurora-root.img`) **y** como partición MBR nº 2 de la ISO híbrida
  (la nº 3 es AURORADATA), así el kernel la ve como disco tanto en un USB
  (volcado de la ISO) como en un CD (`sr02`).
* `cmdline` del live: `root=LABEL=AURORALIVE rootwait=60`. `aurora-boot` monta la
  raíz en solo lectura, hace `pivot_root` y ejecuta `/usr/bin/init`.
* Todo sigue disponible: nada se ha quitado del sistema; solo se lee del medio
  bajo demanda (caché de bloques) en vez de estar entero en RAM.
* `ROOT_ON_MEDIA=0` vuelve al initrd monolítico.

## Detección del disco de arranque
1. El cargador rellena `kernel_boot_info.boot_dev_*`:
   * UEFI: device path del volumen del kernel (nodo HD: nº de partición, inicio,
     tamaño, firma MBR o GUID GPT; nodo CD-ROM si es El Torito).
   * BIOS: unidad INT 13h + partición MBR de la que carga + firma de disco (bytes 440..443).
   La ISO se construye con una firma MBR aleatoria.
2. `kernel/bootdev.c` lo casa con los block devices (por inicio+tamaño y firma;
   si es CD, por la unidad óptica o, si la ISO está volcada a un USB, por la
   posición de `efi.img`). Resultado en `/proc/bootdev` (`disk=sdb`, `part=sdb1`).
3. Usos:
   * `/data` (log y datos) solo se monta del **disco de arranque**; los demás
     USB/discos se ignoran (`automount=all` lo desactiva). Si el arranque fue
     desde CD o el cargador no informa, se mantiene el criterio anterior.
   * `aurora-boot`: con varias particiones con la misma etiqueta/UUID gana la del
     disco de arranque.
   * La raíz `AURORALIVE` nunca se monta como `/data`.

## Soporte en el kernel
* `part.c` escanea unidades ópticas (2048 B/sector) con MBR de ISO híbrida
  (LBAs de 512 B → sectores de 2048).

## Pruebas
`make iso` y luego `scripts/qemu-live-test.sh 2G`: UEFI y BIOS × CD y USB (con
un USB distractor), 2 GB de RAM. Resultado 2026-12-02: 4/4 OK (sin Wine ni NVIDIA).
Pendiente: PC real y Portégé; ISO completa con Wine (+680 MB en root.img, no en RAM).

## ADVERTENCIA (2026-12-02) — qué se cambió y qué no hay que deshacer
* **No volver a meter el sysroot entero en `initrd.tar`/`efi.img`**: el cargador lo
  copia a RAM (UEFI exigía hueco contiguo <4 GiB y ~6 GB de RAM; FAT16/xorriso
  fallaban con efi.img >4 GiB). El initrd de la ESP es `build/boot-initrd.tar`
  (~30 MB, tope de 64 MiB en `mk-boot-initrd.sh`: en la ESP de 512 MiB tienen que caber varias
  copias para actualizar). Todo lo grande va a `root.img`.
* Un fichero nuevo del sistema solo hay que ponerlo en `sysroot/`: `root.img` lo
  recoge. Lo que el kernel necesite **antes** del `pivot_root` (drivers para llegar a la raíz,
  /etc semilla, /system) debe estar en `scripts/mk-boot-initrd.sh`.
* La raíz del live es de **solo lectura** y `aurora-boot` no puede crear
  directorios en ella: los puntos de montaje (`oldroot`, `proc`, `dev`…) los crea
  `scripts/mk-root-img.sh`. Un montaje nuevo del kernel sobre `/algo` exige que
  `/algo` exista en el sysroot.
* La etiqueta `AURORALIVE` está reservada: nunca se monta como `/data`, y el
  instalador no debe copiar `root=LABEL=AURORALIVE` a un disco instalado
  (`aurora-install` usa el `aurora.conf` limpio de `/usr/share/aurora-installer`).
* El layout MBR de la ISO es: p1 efi.img, p2 raíz, p3 AURORADATA (antes p2). Nada
  debe depender de `sdX2` como datos: se monta por etiqueta/FS.
* `kernel_boot_info` creció a 736 bytes; BIOS y UEFI y kernel deben recompilarse
  juntos (hay `_Static_assert`).
* Tests QEMU del repo que arman su propio initrd (`tests/*/run.sh`) siguen
  funcionando: el kernel acepta un initrd con `/usr/bin/init` real (raíz = tarfs).
* Las baterías que miden el sistema completo en QEMU ya no necesitan 6 GB: bastan 2 GB.
