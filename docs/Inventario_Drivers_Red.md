# Inventario de drivers de red en main (b7a9a6a1, 2026-11-28)

Solo lectura del código de main + Plan_Red.md. No he podido ejecutar nada (sin QEMU/hardware).

## Soportados (7 familias Ethernet + Wi-Fi Intel + virtio)
| Driver | Vía | Chips / PCI IDs | IDs en autocarga | Estado de pruebas |
|---|---|---|---|---|
| e1000e (nativo `drivers/aur/e1000e`) | nativo .aur | 8086:10d3 (82574L) | cede al de Linux con aur.skip | QEMU |
| e1000e | LinuxKPI (`lkpi_e1000e`) | I217/I218/I219, 82571-82583, 82574L… | 116 | QEMU (MSI-X). I217-V del Portégé: reportado funcionando en real (memoria). MSI/INTx sin probar |
| igc | LinuxKPI | I225/I226 (I226-V 8086:125c del PC real, 15f2/15f3, 125b…) | 16 | Solo compila/carga; real pendiente |
| igb | LinuxKPI | I210/I211/I350/82576/82580/i354… | 35 | DHCP en QEMU |
| e1000 | LinuxKPI | 82540EM/82545EM… (PCI clásico) | 37 | DHCP en QEMU; sin jumbo |
| r8169 | LinuxKPI | RTL8168/8111, 8169, 8125 (2.5G), 8126, 8127, 8136, 8161/62/67 + D-Link/Linksys/Buffalo | 22 | Compila; sin probar (QEMU no lo emula) |
| alx | LinuxKPI | Atheros/Qualcomm AR8161/8162/8171/8172, Killer E2200/2400/2500 (1969:1091, 10a0, 10a1, e091, e0a1, e0b1) | 7 | Compila; sin probar |
| virtio-net | LinuxKPI (driver compacto propio) | 1af4:1000 / 1041 | 2 | DHCP en QEMU |
| tg3 (Broadcom BCM57xx) | LinuxKPI, módulo `lkpi_tg3` existe | — | **0: no está en la tabla de autocarga** (gen-lkpi-nic-ids.py no lo lista) | Plan_Red lo da por pendiente: no hay evidencia de que compile/cargue |
| Wi-Fi Intel iwlwifi+iwlmvm sobre cfg80211/mac80211 portados | LinuxKPI | 7260/3160/3165/8260/9xxx/AX200/AX201/AX210/AX211… (ej. 08b3 AC3160, 7a70 AX201) | 47 | Cargan en QEMU, `lkpi_wlansim` simulado (scan/assoc/DHCP). Asociación en AX201/AC3160 reales: sin confirmar. WPA2-PSK/abierta; sin WPA3/TKIP/WEP/802.1X |

Total en tabla de autocarga: 286 líneas (≈235 IDs de Ethernet+virtio y 47 Wi-Fi), 7 módulos Ethernet.
Pila propia: ARP, IP, ICMP, UDP, TCP, DHCP (solo en primer carrier-up), sockets, loopback. Capa LinuxKPI-NET: net_device, sk_buff, NAPI, mini-phylib, puente netif_t.

## No existen en main
Por orden de lo común que es el hardware:
1. **Realtek Wi-Fi** (RTL8821CE/8822CE/8852AE, rtw88/rtw89): muy común en portátiles, no hay nada.
2. **MediaTek Wi-Fi** (MT7921/MT7922/MT7612 mt76): común en AMD y placas recientes.
3. **Qualcomm/Atheros Wi-Fi** (ath9k/ath10k/ath11k, QCA6174, WCN685x): portátiles Dell/Lenovo, AMD.
4. **Broadcom Wi-Fi** (brcmfmac/b43, Macs): fuera por ahora.
5. **USB-Ethernet y USB-Wi-Fi**: no hay usbnet/cdc_ether/r8152/ax88179/smsc95xx ni ningún driver USB de red (xhci.aur solo da HID/almacenamiento). Los adaptadores USB-C a Ethernet (RTL8152/8153, ASIX AX88179) son muy comunes.
6. **tg3** (Broadcom NetXtreme): módulo hecho pero sin tabla de autocarga ni prueba; es lo más barato de cerrar.
7. **Realtek r8168 antiguo, r8125 ya cubierto**; Killer E3000 (= RTL8125/Intel) ya cubierto.
8. **Intel 10G (ixgbe/i40e/ice)** y Mellanox: servidores, baja prioridad. Intel igbvf/SR-IOV: no.
9. **Otros Ethernet**: Broadcom bnx2/bnxt, Marvell sky2/yukon, VIA rhine, SiS, RTL8139 (QEMU), vmxnet3, Aquantia/Marvell AQC (10G de consumo), Realtek 8125 ya cubierto.
10. **Bluetooth (btusb)**: pendiente, no es red pero comparte combo con Wi-Fi.
11. Funciones: WPA3/SAE, TKIP, WEP, 802.1X, offloads (TSO/GRO), VLAN, jumbo en e1000.

## Ramas claude/ no fusionadas
No he podido revisar sus diffs (solo main clonada); `git ls-remote` muestra 30 ramas. Ni main ni Plan_Red.md apuntan a drivers de red nuevos en ramas: la memoria no menciona ninguna con NIC adicionales. Si quieres, reviso `claude/project-thread-ll4256` y `n3qfbq`.

## Actualización 2026-11-28 (rama claude/project-thread-9tbgcc, sin fusionar)
Nuevos (compilan y enlazan sin símbolos sin resolver; sin probar en hardware real):
- Ethernet: tg3, atl1c, atl1e, sky2, forcedeth, 8139too, 8139cp, via-rhine, via-velocity, pcnet32, e100, bnx2 (+ módulo mii).
- Wi-Fi Realtek rtw88: 8822BE, 8822CE, 8821CE, 8723DE.
- Wi-Fi Realtek rtw89: 8852AE, 8852BE, 8852BTE, 8852CE, 8851BE, 8922AE (firmware en firmware.list).
- Autocarga por ID PCI: 560 IDs en kernel/lkpi_nic_ids.h.
Pendiente: USB-Ethernet (necesita shim LinuxKPI-USB), mt76, ath9k/ath10k, vmxnet3 (page_pool), Bluetooth, WPA3/TKIP/802.1X.
Conocido: 8139cp registra pero falla al abrir (-22) en QEMU.


## Actualización 2026-11-28 (rama claude/project-thread-9tbgcc, 49ce19ce, sin fusionar)
- Arreglos de la capa: INTx legacy al vuelo (8139cp ya abre) y apertura del netdev tras el probe (e100 ya no se cuelga).
- Verificado con DHCP en QEMU: rtl8139, 8139cp, pcnet32, e100, e1000, e1000e, virtio-net, y USB CDC-ECM (qemu-xhci + usb-net) con autocarga sin cmdline.
- Cargan y registran en QEMU, sin hardware para probar: tg3, atl1c/e, sky2, forcedeth, via-rhine/velocity, bnx2, rtw88 x4, rtw89 x6.
- USB-Ethernet (puente kernel/usb/usb_lkpi.c + lkpi_usbcore): usbnet, cdc_ether, rndis_host, ax88179, dm9601, cdc_subset, r8152 compilan y enlazan; autocarga por clase e ID (kernel/lkpi_usb_ids.h). Sin probar en real salvo CDC-ECM en QEMU.
- mt7921e (MediaTek MT7921/MT7922) compila, carga y registra en QEMU (sin hardware; kthread_park es un stub y no hay suspensión). Pendiente: asix (phylink.h), smsc95xx (irqdomain.h), mt7925/mt7915, ath9k/ath10k, vmxnet3, Bluetooth btusb, WPA3/TKIP/802.1X.
- ath9k y ath10k (Atheros) + modulo común lkpi_ath: cargan y registran en QEMU (sin hardware). Falta Bluetooth, vmxnet3, asix (phylink), smsc95xx (irqdomain).
- vmxnet3: DHCP verificado en QEMU (model=vmxnet3). Arreglo de la capa: no se transmite hasta que ndo_open vuelve.
- asix (AX88172/772/178) y smsc95xx cargan y registran en QEMU, con un phylink mínimo (net/phylink.c) sobre el mini phylib e irqdomain de mentira (los PHY se sondean). Sin hardware.
- Pendiente: Bluetooth (btusb necesita la pila HCI/L2CAP y un servicio en usuario), mt7925/mt7915, WPA3/TKIP/802.1X.

- 2026-12-02: mt7925e (MediaTek MT7925 / 0717, Wi-Fi 7 PCIe) portado; el nucleo mt76 pasa a un modulo comun lkpi_mt76 compartido con mt7921e. Carga y registra en QEMU junto a mt7921e; sin hardware. mt7915 pendiente.

- 2026-12-02: mt7915e (MT7915/MT7916, Wi-Fi 6 PCIe) portado; stubs de thermal/WED/hwmon en cabeceras LinuxKPI; recompilacion limpia de todos los modulos OK; mt7915e carga con mt7921e y mt7925e. Con esto no quedan drivers de red/Wi-Fi pendientes salvo los de Realtek/MediaTek USB y funciones del supplicant (WPA3/TKIP/WEP/802.1X). Guia de pruebas: Guia_Pruebas_Drivers_Red.md; comando aurora-netdiag.
