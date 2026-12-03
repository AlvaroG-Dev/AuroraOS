# Plan_Bluetooth.md — Bluetooth sobre LinuxKPI

Estado (2026-11-29): sin empezar a compilar; el árbol de Linux 6.18.59 ya trae `net/bluetooth`, `include/net/bluetooth` y `drivers/bluetooth` (scripts/fetch-linux-drivers.sh y scripts/lkpi-ext-inc.sh enlazan las cabeceras).

## Qué hay que decidir
Los controladores (btusb, btintel, btbcm, btrtl, btmtk, btqca) hablan con `struct hci_dev` (hci_alloc_dev, hci_register_dev, hci_recv_frame, hdev->send/setup/shutdown...). Las cabeceras reales (`net/bluetooth/bluetooth.h`) arrastran `struct sock`, `msghdr`, `sockcm_cookie` y `sa_family_t`, es decir, la capa de sockets de Linux.

Prueba hecha: compilar btusb.c con las cabeceras reales falla en 8 sitios, casi todos por `struct sock` incompleto (sk_priority, sk_shutdown, creds), `struct msghdr`/`sockcm_cookie`, `sa_family_t`, `skb_pull_data`, `gpiod_get_optional` y `__counted_by_le`. btrtl/btqca definen funciones que la cabecera repite como stubs (hace falta CONFIG_BT_RTL/CONFIG_BT_QCA=1).

## Camino recomendado (por etapas)
- **B1 — controladores sin pila de Linux.** Shim propio de `hci_core.h`/`hci.h` (solo struct hci_dev y las funciones que usan los drivers), sin sockets. `hci_recv_frame()` entrega las tramas a un dispositivo de caracteres `/dev/hci0` (HCI crudo, como `HCI_CHANNEL_USER`) y `hdev->send` escribe en él. btusb + btintel/btbcm/btrtl/btmtk/btqca como módulos .kur; carga de firmware con la ruta de linux-firmware ya existente. Criterio (este QEMU no trae usb-bt-dongle: se necesita otro QEMU o hardware real): con `-device usb-bt-dongle`, `hciconfig`-equivalente lee el BD_ADDR (HCI_Reset + Read_BD_ADDR).
- **B2 — servicio en usuario.** `aurora-bluetoothd` sobre /dev/hci0: HCI init, inquiry/scan, emparejamiento simple, HID (teclado/ratón) y A2DP después. BlueZ solo si se compila contra glibc del repo (Alvaro usa glibc).
- **B3 — pila de Linux entera (opcional).** Solo si hace falta AF_BLUETOOTH real para software de Linux (Wine, BlueZ): requiere `struct sock` completo en la capa de sockets de la compat Linux, crypto (AES-CMAC, ECDH) para SMP, y los ~50k líneas de net/bluetooth.

## Riesgos
- Sin hardware ni modelo QEMU real para chips Intel/Realtek/MediaTek: solo se verifica con `usb-bt-dongle` (CSR genérico).
- WPA3/TKIP/802.1X y combos Wi-Fi/BT (AX201) comparten firmware; el AX201 usa btintel por USB interno.

## Estado (2026-11-29)
- B1 hecho: lkpi_bt (motor HCI, /dev/hciN con tramas H4) y lkpi_btusb (btusb + btintel/btbcm/btrtl/btmtk/btqca) compilan, enlazan y cargan en QEMU. Autocarga USB por clase e0/01/01 y por vendor:product (btusb.c). Firmware BT (intel/ibt-*, rtl_bt, mediatek/BT_*, qca, brcm/*.hcd) en firmware.list.
- Sin probar con un dongle real (este QEMU no tiene usb-bt-dongle). btintel: sin regmap/ACPI/EFI (stubs).
- B2 primera fase hecha (2026-11-30): `aurora-bt` (user/glibc/apps/aurora-bt) con `info`, `scan [seg]` y `daemon` (reinicia el escaneo cada 30 s y escribe /run/aurora-bt/devices). Probado en QEMU contra `lkpi_btsim` (controlador simulado: `lkpi.load=linuxkpi,lkpi_bt,lkpi_btsim`): version, direccion, nombre, inquiry BR/EDR con RSSI y anuncio LE.
- B2 segunda fase (2026-11-30): `aurora-bt connect AA:BB:.. [pin] [--once]`: conexion ACL, emparejado SSP "just works" (o PIN, 0000 por omision), cifrado, L2CAP (PSM 0x11 y 0x13), SET_PROTOCOL a Boot y reenvio de informes a `/dev/hidinject` (nuevo en el kernel: usb_hid_inject, mismo camino que un teclado/raton USB: input nativo, TTY y evdev). Claves en /data/aurora-bt/keys o /run/aurora-bt/keys. Probado contra `lkpi_btsim`: pareado, reconexion con la clave guardada, teclas y raton llegan.
- Pendiente: teclados con passkey (se teclea en el propio teclado, hoy se rechaza), reconexion iniciada por el dispositivo, daemon que lo haga solo al aparecer /dev/hci0 y recuerde dispositivos, SDP, A2DP. Nada de esto probado con teclado real.

- B2 tercera fase (2026-11-30): `aurora-bt daemon` es ahora el servicio: lo lanza init, espera a /dev/hci0, reconecta los dispositivos con clave guardada (los llama) y acepta sus llamadas (page scan + L2CAP servidor), con passkey: declara DisplayOnly y muestra el codigo para teclearlo en el teclado (consola y /run/aurora-bt/passkey). `aurora-bt connect/scan` piden el controlador al servicio con /run/aurora-bt/pause. Probado en QEMU contra btsim: emparejado y reconexion con clave guardada por el servicio. Sin probar: llamadas entrantes y passkey (el simulador no las genera) y todo con teclado real. Pendiente: SDP, A2DP, interfaz grafica en Configuracion.
- B2 cuarta fase (2026-12-02): `aurora-bt list` (emparejados + conectado, lee /run/aurora-bt/state que escribe el servicio) y `aurora-bt forget addr`. Base para la pagina Bluetooth de Configuracion, que vive en otra rama (claude/project-thread-n3qfbq y derivadas, sin fusionar). Pendiente: esa pagina, SDP, A2DP.
- B2 quinta fase (2026-12-02): pagina "Bluetooth" en Configuracion (rama claude/bluetooth-configuracion, sobre claude/project-thread-uuokvc + esta rama): emparejados/conectados, "Buscar" (aurora-bt scan, resultado en /run/aurora-bt/scan.txt), "Emparejar" (aurora-bt connect, fase en /run/aurora-bt/pair-status, passkey en /run/aurora-bt/passkey) y "Olvidar". Verificada en QEMU con btsim: la pagina se dibuja y Buscar encuentra los 3 dispositivos simulados. Sin probar el clic en Emparejar/Olvidar dentro de la GUI.
