# Raíz en el medio de arranque y detección del disco de arranque

## Problema
El cargador copiaba **todo** el sysroot (initrd.tar, ~1,8 GB) a RAM, y por
debajo de 4 GiB si podía: hacían falta ~6 GB de RAM y un hueco contiguo enorme.

## Solución (`ROOT_ON_MEDIA=1`, por omisión)
* **initrd mínimo** (`build/boot-initrd.tar`, ~47 MB; `scripts/mk-boot-initrd.sh`):
  `aurora-boot` + drivers .aur/.kur + firmware + /etc (semillas) + /system.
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
