# Guía para probar los drivers de red y Bluetooth sin tener el equipo

Pensada para Alvaro: el PC real cuesta tiempo, así que casi todo se puede probar antes sin tocarlo, o pidiendo a otra gente **un solo comando**.

## 1. Un comando para quien sí tiene el equipo: `aurora-netdiag`

Arrancar la ISO en cualquier PC (basta el modo live), abrir un terminal y ejecutar:

```
aurora-netdiag
```

Hace todo solo (lspci, lsusb, módulos cargados, interfaces, rutas, Wi-Fi, Bluetooth, ping y las líneas del log que importan) y lo guarda en `/tmp/aurora-netdiag.txt` y en `/data` si hay. Muestra un resumen corto: vale una foto de la pantalla. Con eso se ve qué chip tiene, qué driver cargó y dónde falla, sin pedirle nada más a esa persona.

Quién puede ejecutarlo: amigos, familia, compañeros de trabajo, foros de sistemas operativos hobby (OSDev, r/osdev, r/linuxhardware) con el mensaje «arranca esta ISO desde un USB, escribe aurora-netdiag y mándame el resultado». No instala nada ni escribe en el disco del equipo.

## 2. Probar en tu propia máquina con KVM (la más potente)

Tu Kali tiene KVM. QEMU puede **pasarle a AuroraOS un dispositivo real de tu equipo** sin reiniciar nada:

- **USB (asix, ax88179, r8152, smsc95xx, dm9601, cdc_ether/rndis, btusb, Wi-Fi USB):** enchufas el adaptador y lo cedes al invitado:
  `-device qemu-xhci -device usb-host,vendorid=0x0b95,productid=0x1790`
  (los IDs salen de `lsusb` en Kali). Es la prueba más barata y fiable de un driver USB: el chip es real y el invitado es AuroraOS.
- **PCI con VFIO (Wi-Fi, NICs Ethernet de una tarjeta extra):** `vfio-pci` sobre una tarjeta secundaria (no la que te da Internet):
  `-device vfio-pci,host=0000:03:00.0`. Pide IOMMU activa (`intel_iommu=on` en tu 12700KF) y un grupo IOMMU limpio. Sirve para iwlwifi/mt76/ath/rtw/igc/r8169/tg3… sin arrancar el PC real con la ISO.
- Para ver el driver de Linux en el otro extremo, sigue siendo útil el `lsmod`/`dmesg` de Kali con la misma tarjeta, y comparar mensajes.

Limitación: un chip con firmware raro o que necesite ASPM/ACPI propio puede comportarse distinto en un invitado; si falla aquí no siempre falla en real, pero si funciona aquí, casi seguro funciona.

## 3. Lo que ya se prueba en QEMU puro (sin hardware)

| Familia | Cómo | Estado |
|---|---|---|
| e1000, e1000e, igb, rtl8139, pcnet32, e100, virtio-net, vmxnet3 | `-nic user,model=<modelo>` + DHCP | probado con DHCP |
| CDC-ECM / USB-net | `-device qemu-xhci -device usb-net` | probado con DHCP |
| Wi-Fi (cfg80211+mac80211) | módulo `lkpi_wlansim` (3 redes simuladas) | probado: scan, asociación, DHCP |
| Bluetooth (HCI, emparejado, HID) | módulo `lkpi_btsim` + `aurora-bt` | probado: pareado, reconexión, teclas y ratón |
| Todo el resto | solo carga y registro del driver | cargan; sin chip no se ejercita |

El supplicant WPA2 (4-way handshake) se prueba aparte, en el host, con `tests/linuxkpi/wpa_psk_test.c`.

## 4. Hardware barato y por qué (por familia)

Todo esto se puede comprar de segunda mano; cada cosa valida un driver entero.

| Driver | Qué comprar (aprox.) | Notas |
|---|---|---|
| r8169 | cualquier tarjeta/placa con RTL8111/8168 (≈5 €) o dongle RTL8153 | muy común |
| tg3 | NetXtreme BCM5751/5755/5761 PCIe x1 (≈5-8 €) | servidores Dell/HP |
| alx | Atheros AR8161/AR8171 (portátiles viejos) | |
| sky2 / forcedeth / via-rhine / via-velocity / bnx2 | tarjetas PCI/PCIe antiguas de reciclaje | casi gratis |
| igb / igc / e1000e | Intel I210/I211/I225/I226/82574L (≈10-15 €) | I226 = tu placa (igc) |
| Wi-Fi Intel (iwlwifi) | AX200/AX210 M.2 (≈10 €) + adaptador M.2 E-key → PCIe x1 | tu AX201 es CNVi (no extraíble) |
| Wi-Fi MediaTek (mt7921e/mt7925e/mt7915e) | MT7921K/MT7922 M.2 (≈8-12 €); MT7925 en portátiles nuevos; MT7915 en tarjetas Wi-Fi 6 mini-PCIe/M.2 | un M.2 de portátil + adaptador PCIe |
| Wi-Fi Realtek (rtw88/rtw89) | RTL8821CE, RTL8822BE/CE, RTL8852AE/BE (≈6-12 €) | tarjetas OEM |
| Wi-Fi Atheros (ath9k/ath10k) | AR9285/AR9462/AR9380 (ath9k), QCA9880/QCA6174 (ath10k) mini-PCIe | muy barato, mucho stock |
| USB Ethernet | ASIX AX88772/AX88179 (≈8-15 €), Realtek RTL8152/8153, SMSC LAN9514/LAN7500, Davicom DM9601 | cualquier «adaptador USB a RJ45» |
| Bluetooth | CSR8510 (≈3 €, también sirve de `usb-bt-dongle` genérico), Intel AX200/AX210 BT, Realtek 8761B, Broadcom BCM20702 (≈5 €) | y un teclado/ratón BT cualquiera |
| vmxnet3 | VMware Workstation Player / ESXi (gratis) | si nunca has virtualizado en VMware, ya basta |
| Intel PRO/1000, PCnet, 82540EM | VirtualBox los emula | segunda opinión sin comprar nada |

Regla práctica para no comprar a ciegas: el ID `vendor:device` del chip ya está en `kernel/lkpi_nic_ids.h` (PCI) y `kernel/lkpi_usb_ids.h` (USB); si el producto lo cita en su ficha (o en `lspci -nn` de quien te lo vende), puedes buscar ahí si la ISO lo cargará.

## 5. Plan de pruebas por orden de rentabilidad

1. Con lo que ya tienes y KVM: **dongle USB y Bluetooth con `usb-host`** (un adaptador USB-Ethernet de 8 €, un CSR de 3 €) → valida asix/ax88179/r8152/smsc/btusb y todo el camino Bluetooth real.
2. **Un M.2 Wi-Fi barato + adaptador PCIe + VFIO** → valida un chip Wi-Fi por driver (mt76, iwlwifi, rtw89…).
3. **Pedir `aurora-netdiag` a 5-10 personas** con hardware variado (portátiles viejos, placas distintas): cubre r8169, tg3, alx, sky2, ath9k, etc., sin comprar nada.
4. Tu Portégé (AC3160, I217-V) y tu PC (igc, AX201) como pruebas finales en real.

## 6. Qué mirar en el resultado

- `lspci -nn`/`lsusb`: el ID del chip.
- `lkpi_*` cargados: debe aparecer el módulo del driver (autocarga por ID).
- `dmesg`: una línea de registro de la interfaz (`eth0`/`wlan0`) y, para Wi-Fi, que se cargó el firmware.
- `ip addr`: IP por DHCP; `ping` a la puerta de enlace y a 1.1.1.1.
- Si falla: la última línea de `dmesg` del driver y el ID. Con eso se puede arreglar sin tener el equipo.
