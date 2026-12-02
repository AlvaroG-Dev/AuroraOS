# Sesión: drivers de red, Bluetooth y Configuración conectada (2026-11-28 a 2026-12-02)

Resumen de todo el trabajo hecho en este hilo, para que cualquiera pueda retomarlo. Documentos relacionados: `Plan_Red.md`, `Plan_Bluetooth.md`, `docs/Inventario_Drivers_Red.md`, `docs/Guia_Pruebas_Drivers_Red.md`.

## 1. Drivers de red portados a LinuxKPI (Linux 6.18 → módulos `.kur`)

Cada driver es un descriptor `kernel/linuxkpi/drivers/lkpi_<nombre>.mk` listado en `LKPI_MODULES` (linuxkpi.mk). Autocarga por PCI en `kernel/lkpi_nic_ids.h` (generado con `scripts/gen-lkpi-nic-ids.py`, ~595 IDs) y por USB en `kernel/lkpi_usb_ids.h` (`scripts/gen-lkpi-usb-ids.py`). Firmware en `kernel/linuxkpi/firmware.list`.

| Familia | Estado |
|---|---|
| e1000, e1000e, igb, e100, rtl8139/8139cp, pcnet32, virtio-net, vmxnet3, CDC-ECM | DHCP verificado en QEMU |
| igc, r8169, alx/atl1c/atl1e, tg3, sky2, forcedeth, via-rhine/velocity, bnx2 | cargan y registran; sin hardware |
| USB Ethernet: asix, ax88179, r8152, smsc95xx, dm9601, cdc_subset, rndis_host | cargan; sin hardware |
| Wi-Fi Intel iwlwifi | de la sesión anterior |
| Wi-Fi Realtek rtw88 (x4) y rtw89 (x6), Atheros ath9k/ath10k | cargan; sin chip |
| Wi-Fi MediaTek: `lkpi_mt76` (núcleo + connac + mt792x) compartido por `lkpi_mt7921e`, `lkpi_mt7925e`, `lkpi_mt7915e` | cargan juntos en QEMU; sin chip |

Arreglos de la capa: INTx legacy al vuelo, apertura tras el probe, no transmitir hasta que `ndo_open` vuelva, `phylink` mínimo (asix/smsc95xx), cabeceras shim nuevas (regmap, efi, acpi, thermal con ops, hwmon-sysfs RW, mtk_wed, gpio/consumer, skbuff…). Los símbolos de `stubs.c` compartidos entre módulos necesitan `EXPORT_SYMBOL_GPL`. Tras tocar `include/linuxkpi`: `make linuxkpi-clean`.

## 2. Bluetooth (B1 + B2)

- **Kernel:** `lkpi_bt` (motor HCI propio, expone `/dev/hciN` con tramas H4 crudas), `lkpi_btusb` (autocarga por clase USB e0/01/01 en `kernel/lkpi_boot.c`), `lkpi_btsim` (controlador simulado para pruebas).
- **Entrada:** `/dev/hidinject` (`kernel/vfs.c` → `usb_hid_inject()` en `kernel/usb/usb_hid.c`): mismas rutas que un HID USB de arranque (input, TTY, evdev).
- **Usuario:** `aurora-bt` (`user/musl/apps/aurora-bt`): inicialización HCI, búsqueda, emparejado SSP «just works»/PIN, L2CAP HID (PSM 0x11/0x13), protocolo boot. Claves en `/data/aurora-bt/keys` (o `/run`), estado en `/run/aurora-bt/{state,scan.txt,pair-status,passkey}`. El demonio lo lanza init (`run_bluetooth`) y reconecta los dispositivos emparejados; `connect`/`scan` lo pausan con `/run/aurora-bt/pause`.
- Límites: sin A2DP/audio (AuroraOS no tiene subsistema de audio), sin SDP; passkey y conexiones entrantes sin probar.

## 3. Pruebas sin tener el hardware

`precompiled/usr/bin/aurora-netdiag`: un solo comando que recoge lspci, lsusb, módulos, interfaces, rutas, Wi-Fi, Bluetooth, ping y log en `/tmp/aurora-netdiag.txt` (y `/data`). `docs/Guia_Pruebas_Drivers_Red.md` explica además `usb-host`/`vfio-pci` en QEMU+KVM y una tabla de hardware barato por driver. (aurora-netdiag aún sin probar dentro de la ISO.)

## 4. Configuración conectada a la parte gráfica (rama de estética jj8quz)

`user/musl/apps/configuracion/main.c`, ventana 860×580, barra lateral agrupada (Personalización / Conexiones / Sistema) con baldosa de color propio por sección (el verde aurora queda solo para la identidad).

- **Wi-Fi (nueva):** estado con barras de señal, Buscar, lista de redes (más señal primero, sin duplicados), Conectar, campo de clave con teclado (mínimo 8 caracteres), Desconectar, Olvidar, paginación. Si no hay `/dev/aurora-wifi`, explica si el chip PCI se detecta y qué driver tiene (enlace a Dispositivos). Redes WPA3/WPA/WEP/802.1X se marcan «sin soporte».
- **Red:** por interfaz: IP, puerta de enlace (`/proc/net/route`), DNS (`/etc/resolv.conf`), MAC (`SIOCGIFHWADDR`), tráfico; Wi-Fi enlaza a su página.
- **Dispositivos (nueva):** `/proc/bus/pci/devices` + clase de la configuración PCI + enlace `driver` de `/sys/bus/pci/devices/…`; filtros Todos/Red/Gráficos/Almacenamiento/Otros, aviso «Sin driver», recuento de drivers LinuxKPI cargados.
- **Bluetooth:** buscar, emparejar, olvidar sobre `aurora-bt`.
- **Acciones del Wi-Fi** usan `aurora-wifi` (`bash /usr/bin/aurora-wifi …`), ampliado con `known`, `forget`, `reconnect`, `auto` y `daemon`. Las redes se guardan en `/data/aurora-wifi/known` (modo 600). `init` lanza `aurora-wifi daemon` (`run_wifi`): espera al adaptador y, mientras no haya conexión y no se haya pulsado «Desconectar» (`/run/aurora-wifi/pause`), reconecta a la mejor red guardada cada 20 s.
- **Barra de menús:** el panel de red (`kernel/gfx/menubar.c`) ya no abre la Terminal para pedir la clave: lanza `configuracion Wi-Fi --ssid RED` (`kernel/gfx/compositor.c`), con la red elegida y el campo de clave listo.
- Argumentos de la app: nombre o número de sección, `--ssid RED`, `--claro|--oscuro`, `--fondo [ruta]`.

## 5. Verificación

QEMU (TCG, 3 GB, sin Wine/NVIDIA): módulos de Wi-Fi/BT simulados; Configuración muestra las tres redes simuladas, «Conectar» a la red abierta llega a `connected` con IP por DHCP y se refleja en Red y en la barra de menús; Dispositivos lista los 8 dispositivos PCI con driver enlazado. Bluetooth: búsqueda, emparejado, reconexión y teclas/ratón contra `lkpi_btsim`.
**Sin probar:** hardware real, clave WPA2 real (el simulador no valida PSK), USB en Dispositivos, passkey y conexiones entrantes de Bluetooth, `aurora-netdiag` en la ISO, Wi-Fi guardado tras reinicio con `/data` real.

## 6. Trampas

- La ISO de ramas con Wine necesita `WITH_WINE=0` en la nube; pasar `MUSL_CC=/usr/bin/musl-gcc` **como argumento de make** (el Makefile de `user/musl` lo sobrescribe).
- Los binarios `user/musl/*` están versionados: tras un merge con conflicto, reconstruir desde el fuente (`make -B -C user/musl init MUSL_CC=/usr/bin/musl-gcc`).
- `--done` de qemu-drive debe ser un patrón único. La cmdline va dentro de la ISO. El log del kernel tapa la pantalla a los 120 s sin `/data`: F12 lo quita.
- Comprobar que un shim de cabecera no exista antes de escribirlo.

## 7. Pendiente

WPA3/SAE, TKIP, WEP, 802.1X; SDP y A2DP; Wi-Fi USB (Realtek/MediaTek); r8169/alx/igc/tg3 sin probar en real; probar en el Portégé y en el PC.
