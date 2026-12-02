#!/usr/bin/env python3
"""Genera kernel/lkpi_usb_ids.h: tabla vendor:product USB -> modulos .kur de los
drivers USB de red de Linux portados (Plan_Red.md N8), leida de las usb_device_id
de sus fuentes (solo USB_DEVICE*(vid, pid); las de clase las cubre lkpi_boot.c).
Uso: scripts/gen-lkpi-usb-ids.py   (necesita build/linuxkpi_src/linux)."""
import re, os
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
SRC = os.path.join(ROOT, "build/linuxkpi_src/linux")
BASE = "lkpi_mii,lkpi_usbcore,lkpi_usbnet"
DRIVERS = [
    (BASE + ",lkpi_r8152", ["drivers/net/usb/r8152.c", "include/linux/usb/r8152.h"]),
    (BASE + ",lkpi_ax88179", ["drivers/net/usb/ax88179_178a.c"]),
    (BASE + ",lkpi_asix", ["drivers/net/usb/asix_devices.c", "drivers/net/usb/asix.h"]),
    (BASE + ",lkpi_smsc95xx", ["drivers/net/usb/smsc95xx.c"]),
    ("lkpi_usbcore,lkpi_bt,lkpi_btusb", ["drivers/bluetooth/btusb.c"]),
    (BASE + ",lkpi_dm9601", ["drivers/net/usb/dm9601.c"]),
    (BASE + ",lkpi_cdc_ether", ["drivers/net/usb/cdc_ether.c"]),
    (BASE + ",lkpi_cdc_ether,lkpi_cdc_subset", ["drivers/net/usb/cdc_subset.c"]),
]
out, seen = [], set()
for mods, files in DRIVERS:
    txt = ""
    for f in files:
        try: txt += open(os.path.join(SRC, f), errors="replace").read() + "\n"
        except OSError: pass
    defs = {m.group(1): int(m.group(2), 0) for m in
            re.finditer(r"^\s*#\s*define\s+(\w+)\s+\(?(0x[0-9a-fA-F]+|\d+)\)?\s*$", txt, re.M)}
    def val(t):
        t = t.strip()
        if re.fullmatch(r"0x[0-9a-fA-F]+|\d+", t): return int(t, 0)
        return defs.get(t)
    for m in re.finditer(r"\bUSB_DEVICE(?:_AND_INTERFACE_INFO)?\(\s*([\w]+)\s*,\s*([\w]+)", txt):
        v, p = val(m.group(1)), val(m.group(2))
        if v is None or p is None or (v, p) in seen: continue
        seen.add((v, p)); out.append((v, p, mods))
out.sort()
with open(os.path.join(ROOT, "kernel/lkpi_usb_ids.h"), "w") as f:
    f.write("// Generado por scripts/gen-lkpi-usb-ids.py. No editar.\n")
    f.write("static const struct { unsigned short vendor, product; const char *module; } lkpi_usb_ids[] = {\n")
    for v, p, mods in out:
        f.write('    {0x%04x, 0x%04x, "%s"},\n' % (v, p, mods))
    f.write("};\n")
print(len(out), "IDs USB")
