#!/usr/bin/env python3
"""Genera kernel/lkpi_nic_ids.h: tabla PCI ID -> modulo .kur de los drivers de
red de Linux portados (Plan_Red.md), leida de las pci_device_id de sus fuentes.
Uso: scripts/gen-lkpi-nic-ids.py   (necesita build/linuxkpi_src/linux)."""
import re, os, sys
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
SRC = os.path.join(ROOT, "build/linuxkpi_src/linux")
# modulo -> (fuente con la tabla, nombre de la tabla, directorios de cabeceras)
DRIVERS = [
    ("lkpi_r8169", "drivers/net/ethernet/realtek/r8169_main.c", "rtl8169_pci_tbl", ["drivers/net/ethernet/realtek"]),
    ("lkpi_e1000e", "drivers/net/ethernet/intel/e1000e/netdev.c", "e1000_pci_tbl", ["drivers/net/ethernet/intel/e1000e"]),
    ("lkpi_igc", "drivers/net/ethernet/intel/igc/igc_main.c", "igc_pci_tbl", ["drivers/net/ethernet/intel/igc"]),
    ("lkpi_e1000", "drivers/net/ethernet/intel/e1000/e1000_main.c", "e1000_pci_tbl", ["drivers/net/ethernet/intel/e1000"]),
    ("lkpi_igb", "drivers/net/ethernet/intel/igb/igb_main.c", "igb_pci_tbl", ["drivers/net/ethernet/intel/igb"]),
    ("lkpi_tg3", "drivers/net/ethernet/broadcom/tg3.c", "tg3_pci_tbl", ["drivers/net/ethernet/broadcom"]),
    ("lkpi_atl1c", "drivers/net/ethernet/atheros/atl1c/atl1c_main.c", "atl1c_pci_tbl", ["drivers/net/ethernet/atheros/atl1c"]),
    ("lkpi_atl1e", "drivers/net/ethernet/atheros/atl1e/atl1e_main.c", "atl1e_pci_tbl", ["drivers/net/ethernet/atheros/atl1e"]),
    ("lkpi_sky2", "drivers/net/ethernet/marvell/sky2.c", "sky2_id_table", ["drivers/net/ethernet/marvell"]),
    ("lkpi_forcedeth", "drivers/net/ethernet/nvidia/forcedeth.c", "pci_tbl", ["drivers/net/ethernet/nvidia"]),
    ("lkpi_mii,lkpi_8139too,lkpi_8139cp", "drivers/net/ethernet/realtek/8139too.c", "rtl8139_pci_tbl", ["drivers/net/ethernet/realtek"]),
    ("lkpi_mii,lkpi_8139cp", "drivers/net/ethernet/realtek/8139cp.c", "cp_pci_tbl", ["drivers/net/ethernet/realtek"]),
    ("lkpi_mii,lkpi_via_rhine", "drivers/net/ethernet/via/via-rhine.c", "rhine_pci_tbl", ["drivers/net/ethernet/via"]),
    ("lkpi_via_velocity", "drivers/net/ethernet/via/via-velocity.c", "velocity_pci_id_table", ["drivers/net/ethernet/via"]),
    ("lkpi_mii,lkpi_pcnet32", "drivers/net/ethernet/amd/pcnet32.c", "pcnet32_pci_tbl", ["drivers/net/ethernet/amd"]),
    ("lkpi_mii,lkpi_e100", "drivers/net/ethernet/intel/e100.c", "e100_id_table", ["drivers/net/ethernet/intel"]),
    ("lkpi_bnx2", "drivers/net/ethernet/broadcom/bnx2.c", "bnx2_pci_tbl", ["drivers/net/ethernet/broadcom"]),
    ("lkpi_vmxnet3", "drivers/net/vmxnet3/vmxnet3_drv.c", "vmxnet3_pciid_table", ["drivers/net/vmxnet3"]),
    ("lkpi_cfg80211,lkpi_mac80211,lkpi_rtw88,lkpi_rtw88_8822b", "drivers/net/wireless/realtek/rtw88/rtw8822be.c", "rtw_8822be_id_table", ["drivers/net/wireless/realtek/rtw88"]),
    ("lkpi_cfg80211,lkpi_mac80211,lkpi_rtw88,lkpi_rtw88_8822c", "drivers/net/wireless/realtek/rtw88/rtw8822ce.c", "rtw_8822ce_id_table", ["drivers/net/wireless/realtek/rtw88"]),
    ("lkpi_cfg80211,lkpi_mac80211,lkpi_rtw88,lkpi_rtw88_8821c", "drivers/net/wireless/realtek/rtw88/rtw8821ce.c", "rtw_8821ce_id_table", ["drivers/net/wireless/realtek/rtw88"]),
    ("lkpi_cfg80211,lkpi_mac80211,lkpi_rtw88,lkpi_rtw88_8723d", "drivers/net/wireless/realtek/rtw88/rtw8723de.c", "rtw_8723de_id_table", ["drivers/net/wireless/realtek/rtw88"]),
    ("lkpi_cfg80211,lkpi_mac80211,lkpi_rtw89,lkpi_rtw89_8852a", "drivers/net/wireless/realtek/rtw89/rtw8852ae.c", "rtw89_8852ae_id_table", ["drivers/net/wireless/realtek/rtw89"]),
    ("lkpi_cfg80211,lkpi_mac80211,lkpi_rtw89,lkpi_rtw89_8852b", "drivers/net/wireless/realtek/rtw89/rtw8852be.c", "rtw89_8852be_id_table", ["drivers/net/wireless/realtek/rtw89"]),
    ("lkpi_cfg80211,lkpi_mac80211,lkpi_rtw89,lkpi_rtw89_8852b,lkpi_rtw89_8852bt", "drivers/net/wireless/realtek/rtw89/rtw8852bte.c", "rtw89_8852bte_id_table", ["drivers/net/wireless/realtek/rtw89"]),
    ("lkpi_cfg80211,lkpi_mac80211,lkpi_rtw89,lkpi_rtw89_8852c", "drivers/net/wireless/realtek/rtw89/rtw8852ce.c", "rtw89_8852ce_id_table", ["drivers/net/wireless/realtek/rtw89"]),
    ("lkpi_cfg80211,lkpi_mac80211,lkpi_rtw89,lkpi_rtw89_8851b", "drivers/net/wireless/realtek/rtw89/rtw8851be.c", "rtw89_8851be_id_table", ["drivers/net/wireless/realtek/rtw89"]),
    ("lkpi_cfg80211,lkpi_mac80211,lkpi_rtw89,lkpi_rtw89_8922a", "drivers/net/wireless/realtek/rtw89/rtw8922ae.c", "rtw89_8922ae_id_table", ["drivers/net/wireless/realtek/rtw89"]),
    ("lkpi_cfg80211,lkpi_mac80211,lkpi_mt76,lkpi_mt7921e", "drivers/net/wireless/mediatek/mt76/mt7921/pci.c", "mt7921_pci_device_table", ["drivers/net/wireless/mediatek/mt76"]),
    ("lkpi_cfg80211,lkpi_mac80211,lkpi_mt76,lkpi_mt7915e", "drivers/net/wireless/mediatek/mt76/mt7915/pci.c", "mt7915_pci_device_table", ["drivers/net/wireless/mediatek/mt76"]),
    ("lkpi_cfg80211,lkpi_mac80211,lkpi_mt76,lkpi_mt7925e", "drivers/net/wireless/mediatek/mt76/mt7925/pci.c", "mt7925_pci_device_table", ["drivers/net/wireless/mediatek/mt76"]),
    ("lkpi_cfg80211,lkpi_mac80211,lkpi_ath,lkpi_ath9k", "drivers/net/wireless/ath/ath9k/pci.c", "ath_pci_id_table", ["drivers/net/wireless/ath/ath9k"]),
    ("lkpi_cfg80211,lkpi_mac80211,lkpi_ath,lkpi_ath10k", "drivers/net/wireless/ath/ath10k/pci.c", "ath10k_pci_id_table", ["drivers/net/wireless/ath/ath10k"]),
    ("lkpi_alx", "drivers/net/ethernet/atheros/alx/main.c", "alx_pci_tbl", ["drivers/net/ethernet/atheros/alx"]),
]
# Atendidos por un .aur nativo: el .aur manda salvo que aur.skip lo omita (entonces, Linux).
NATIVE = {(0x8086, 0x10d3)}
defs = {}
def scan_defs(path):
    try: txt = open(path, errors="replace").read()
    except OSError: return
    for m in re.finditer(r"^\s*#\s*define\s+(\w+)\s+\(?\s*(0x[0-9a-fA-F]+|\d+)\s*\)?\s*(?:/\*.*)?$", txt, re.M):
        defs.setdefault(m.group(1), int(m.group(2), 0))
scan_defs(os.path.join(SRC, "include/linux/pci_ids.h"))
out = []
# Wi-Fi Intel: iwl_hw_card_ids[] con IWL_PCI_DEVICE(dev, subdev, cfg); solo las
# configuraciones MVM compiladas en lkpi_iwlwifi (cfg/7000..sc).
WIFI = "lkpi_cfg80211,lkpi_mac80211,lkpi_iwlwifi,lkpi_iwlmvm"
IWL = os.path.join(SRC, "drivers/net/wireless/intel/iwlwifi")
have = set()
for c in ("7000", "8000", "9000", "22000", "ax210", "bz", "sc"):
    have |= set(re.findall(r"const struct iwl_mac_cfg (\w+)\s*=", open(os.path.join(IWL, "cfg", c + ".c")).read()))
tbl = re.search(r"iwl_hw_card_ids\[\]\s*=\s*\{(.*?)\n\};", open(os.path.join(IWL, "pcie/drv.c")).read(), re.S).group(1)
for m in re.finditer(r"IWL_PCI_DEVICE\(\s*(0x[0-9a-fA-F]+)\s*,\s*\w+\s*,\s*(\w+)\s*\)", tbl):
    if m.group(2) in have: out.append((0x8086, int(m.group(1), 16), WIFI))
# virtio-net (transicional 1af4:1000 y moderno 1af4:1041) sobre el bus virtio de la capa.
for dev in (0x1000, 0x1041):
    out.append((0x1af4, dev, "lkpi_virtio,lkpi_virtio_net"))
for mod, f, tbl, dirs in DRIVERS:
    for d in dirs:
        for fn in os.listdir(os.path.join(SRC, d)):
            if fn.endswith(".h") or fn.endswith(".c"): scan_defs(os.path.join(SRC, d, fn))
    txt = open(os.path.join(SRC, f)).read()
    m = re.search(tbl + r"\[\]\s*=\s*\{(.*?)\n\};", txt, re.S)
    if not m: sys.exit("no encuentro " + tbl)
    body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)
    for e in re.finditer(r"INTEL_E1000_ETHERNET_DEVICE\(\s*(0x[0-9a-fA-F]+)\s*\)", body):
        out.append((0x8086, int(e.group(1), 16), mod))
    for e in re.finditer(r"INTEL_8255X_ETHERNET_DEVICE\(\s*(0x[0-9a-fA-F]+)\s*,", body):
        out.append((0x8086, int(e.group(1), 16), mod))
    for e in re.finditer(r"\{([^{}]*)\}", body):
        raw = e.group(1).strip()
        if not raw or raw == "0": continue
        def val(x):
            x = x.strip()
            if re.fullmatch(r"0x[0-9a-fA-F]+|\d+", x): return int(x, 0)
            return defs.get(x)
        vend = dev = None
        mm = re.match(r"INTEL_E1000_ETHERNET_DEVICE\(\s*(\w+)\s*\)", raw)
        if mm:
            out.append((0x8086, val(mm.group(1)), mod)); continue
        mm = re.match(r"PCI_VDEVICE\(\s*(\w+)\s*,\s*(\w+)\s*\)", raw)
        if mm:
            vend = defs.get("PCI_VENDOR_ID_" + mm.group(1)); dev = val(mm.group(2))
        else:
            mm = re.match(r"PCI_DEVICE(?:_SUB)?\(\s*(\w+)\s*,\s*(\w+)\s*[,)]", raw)
            if mm: vend = val(mm.group(1)); dev = val(mm.group(2))
            else:
                a = [x.strip() for x in raw.split(",")]
                if len(a) >= 2: vend, dev = val(a[0]), val(a[1])
        if vend is None or dev is None:
            print("aviso: entrada sin resolver en %s: %s" % (mod, e.group(1)), file=sys.stderr); continue
        out.append((vend, dev, mod))
seen = set(); rows = []
for v, d, m in out:
    if (v, d) in seen: continue
    seen.add((v, d)); rows.append((v, d, m))
rows.sort()
with open(os.path.join(ROOT, "kernel/lkpi_nic_ids.h"), "w") as fh:
    fh.write("// Generado por scripts/gen-lkpi-nic-ids.py. No editar.\n// PCI ID de las NIC que atienden los drivers de red de Linux (Plan_Red.md).\n")
    fh.write("static const struct { uint16_t vendor, device; uint8_t native; const char *module; } lkpi_nic_ids[] = {\n")
    for v, d, m in rows: fh.write('    {0x%04x, 0x%04x, %d, "%s"},\n' % (v, d, 1 if (v, d) in NATIVE else 0, m))
    fh.write("};\n")
print(len(rows), "IDs")
