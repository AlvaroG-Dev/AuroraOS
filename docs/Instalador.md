# Instalador de AuroraOS (ISO instaladora)

Dos piezas: el motor `scripts/aurora-install` (bash, `/usr/sbin/aurora-install`) y la
app gráfica `user/glibc/apps/aurora-installer`, que lo llama y lee su progreso.
Prueba E2E en QEMU: `tests/installer/run_install_test.sh`.

## Pasos de la app
Bienvenida → Disco → Cuenta → Tu equipo → Extras → (resumen y confirmación) → Instalando → Listo.

* **Disco:** lista hasta 5 discos con tamaño y contenido (vacío, N particiones, «ya tiene
  AuroraOS»); el medio de instalación y los discos < 2 GiB salen apagados. «Buscar discos»
  recarga la lista. En un disco con AuroraOS aparece **Reparar arranque** (no borra nada).
* **Cuenta:** nombre, usuario, contraseña con medidor de fuerza y «Mostrar/Ocultar».
* **Tu equipo:** nombre del equipo (`/data/aurora-hostname`, que ya lee el compositor),
  inicio de sesión automático sí/no (`aur.login=auto:` en la línea del kernel) y **reparto
  del disco** con barra y botones −/+ (pasos de 4 GiB) o «Recomendado».
* **Instalando:** porcentaje real de la copia, cinco etapas con marca, tiempo transcurrido y
  estimación de lo que queda. Si falla: el motivo y las últimas líneas del registro.

## Motor
`aurora-install --disk /dev/X [--root-mb N] [--hostname H] [--no-autologin] [--user U --hash-file F ...]`

* **Reparto:** ESP 512 MiB + raíz + `/data`. La raíz necesita lo que ocupa el sistema live
  (+30 % + 1 GiB); por omisión el doble de eso, entre 16 y 48 GiB. **`/data` (homes) se lleva
  todo el sobrante** (antes se quedaba en 1 GiB aunque el disco fuera de 1 TB). Mínimo de
  `/data`: 1 GiB.
* `--plan --disk D [--root-mb N]`: imprime `ok= disk= esp= root= data= need= min_root= max_root= why=`
  (la app lo usa para dibujar la barra). `--probe --disk D`: `aurora=0|1 parts=N labels=...`.
* `--repair --disk D`: monta la ESP, relee el UUID de la raíz, conserva usuario/sesión del
  `aurora.conf` anterior y repone `BOOTX64.EFI`, kernel e initrd de la ISO,
  y copia a la raíz los módulos y firmware de ese kernel.
* **Seguridad:** se niega a instalar sobre un disco con particiones montadas o con firma ISO 9660;
  borra 4 MiB al principio y al final antes de crear la GPT (sin restos de tablas viejas);
  espera a que aparezcan `p1..p3`.
* **Fallos:** `die` desmonta destino, `/data` y ESP y deja `-1 <motivo>` en
  `/run/aurora-install.progress`. Registro en `/run/aurora-install.log`, copiado a
  `<ESP>/aurora/install.log` al terminar.
* **Verificación final:** la cuenta existe en passwd/shadow, kernel/cargador/initrd de la ESP
  tienen el mismo tamaño que los de la ISO, `e2fsck -fn` de raíz y datos.

## Pendiente
* Distribución de teclado: el kernel solo tiene tablas US para su TTY (ps2/usb_hid); el
  instalador no puede ofrecerla hasta que el kernel soporte capas.
* Zona horaria: `/etc` es tmpfs con seeds fijos; falta un sitio persistente que alguien lea.
* Instalar junto a otro sistema (redimensionar) y BIOS: solo UEFI y disco entero.
* Probado solo en QEMU; PC real y Portégé sin probar.

## Discos (gestor de particiones, estilo GParted)
App `Discos` (`user/glibc/apps/discos`, también en el instalador: botón «Discos» de la
bienvenida) sobre el motor `scripts/aurora-disk` (`/usr/sbin/aurora-disk`, usable a mano).
Barra del disco con colores por sistema de archivos, tabla (tamaño, usado, libre, inicio,
montaje) y botones: Nueva, Borrar, Formatear, Redimensionar/Mover, Comprobar/Reparar,
Etiqueta, Montar/Desmontar, Tabla nueva (GPT o DOS), Actualizar.

* **Crear/borrar/tablas:** con `fdisk` (sin firmas al borrar). GPT hasta 128, DOS solo
  4 primarias (sin extendidas/lógicas).
* **Formatear:** ext4/ext3/ext2/FAT32. **Etiqueta:** solo ext (en FAT, reformatear).
* **Redimensionar:** ext2/3/4 (e2fsck → resize2fs → tabla) y particiones sin sistema; el
  mínimo sale de `resize2fs -P`. FAT/NTFS no (no hay herramienta).
* **Mover:** copia los datos con `dd` por trozos (sentido seguro frente al solape) y
  reescribe la tabla conservando el tipo; cualquier sistema de archivos vale. Un corte de
  luz durante el movimiento puede dejar la partición inservible (la app avisa).
* Nada se toca si la partición está montada. Se pierden el nombre GPT y el PARTUUID al
  reescribir la tabla (los UUID de los sistemas de archivos no cambian).
* Las operaciones se aplican al momento tras confirmar (sin cola de pendientes como GParted).
* Prueba: `tests/installer/run_disk_test.sh` (crear, rellenar con datos aleatorios, crecer,
  reducir, mover arriba y abajo comprobando el sha256, borrar, formatear, DOS...).
* No incluido: instalar en particiones existentes sin borrar el disco (el instalador sigue
  usando el disco entero), extendidas/lógicas, NTFS/FAT redimensionar, cola de operaciones.

## Instalar junto a otro sistema (BIOS y UEFI)

- `aurora-install --region INICIO:FIN [--replace /dev/sdXN] [--boot bios|uefi|auto]`: usa solo ese rango
  de sectores (hueco libre o una partición sin sistema de ficheros que se borra antes). El resto del disco no se toca.
- Tabla DOS casi llena: se crea una extendida con 3 lógicas (ESP, raíz, datos). Con GPT o huecos primarios, 3 primarias.
- BIOS: ESP FAT32 con 160 sectores reservados; `stage2` va en el sector 16 de esa partición y `stage1` en el MBR
  (bloque `AURB` en 0x1A0: LBA de stage2 y de la partición). Se conservan la tabla y la firma del disco. El código
  de arranque anterior (p. ej. GRUB de Kali) se guarda en `\aurora\oldmbr.bin` y se arranca desde el menú.
- UEFI: el menú arranca otros `.efi` de cualquier volumen (`entry=Nombre|efi:\ruta`).
- `aurora.conf`: `timeout=N`, `entry=Nombre|mbr:/aurora/oldmbr.bin` (BIOS), `entry=Nombre|pbr:LBA` (BIOS),
  `entry=Nombre|efi:\ruta` (UEFI). El menú solo aparece si hay entradas.
- Límites: un cargador UEFI no puede arrancar un Linux instalado en modo BIOS (y al revés): se instala en el
  modo con el que se arrancó la ISO (`aur.fw=` en /proc/cmdline). El `stage2-iso.bin` (ISO híbrida) debe caber en 63
  sectores; el `stage2.bin` del disco instalado (con el menú gráfico) puede llegar a 120 sectores (60 KB).
- **Menú de arranque gráfico** (UEFI y BIOS, `bootloader/common/aurora_bootmenu.h`, mismo código en los dos): tarjetas
  por sistema con icono y color propios (AuroraOS, Windows, Linux, otros), texto Inter, cuenta atrás con barra de
  progreso, `↑ ↓ Inicio Fin AvPág RePág`, `1-9` acceso directo, `Intro` iniciar, cualquier tecla detiene la cuenta.
  Si un sistema no arranca vuelve al menú con un aviso en vez de caer en AuroraOS. Resolución: la del GOP (UEFI) o el
  mejor modo VBE lineal de 32 bpp hasta 1920x1080 (BIOS); la UI se escala sola. Sin GOP/VBE lineal usa el menú de
  texto de siempre. Se ve igual en los dos modos; la etiqueta de arriba a la derecha dice `UEFI` o `BIOS`.
  - Vista previa sin arrancar nada: `gcc -O1 -I bootloader/common -o /tmp/abm tools/bootmenu_preview.c &&
    /tmp/abm menu.ppm 1280 720 2 4` (ancho, alto, seleccionada, nº de entradas).
  - La fuente se regenera con `tools/gen_bootmenu_font.py` (subconjunto ASCII de Inter 14 del kernel, 4 bits).
  - BIOS: `stage2.bin` lleva el menú gráfico (~58 KB); `stage2-iso.bin` no (la ISO nunca muestra menú).
- Pruebas: `tests/bios/run_loader_test.sh`, `run_uefi_menu_test.sh`, `run_install_bios_test.sh`.
