#!/usr/bin/env python3
"""Genera bootloader/common/aurora_boot_font.h a partir de las fuentes Inter del
kernel (kernel/gfx/fonts). Subconjunto ASCII 32..126, alfa de 4 bits (2 px por
byte, nibble alto = pixel par), autocontenido: lo usan los dos gestores de
arranque (UEFI y BIOS) sin depender de las cabeceras del kernel."""
import re, sys, os
root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
fonts = [("reg", "font_inter_regular14.h", "inter_regular_14"),
         ("bold", "font_inter_bold14.h", "inter_bold_14")]
out = ["/* bootloader/common/aurora_boot_font.h - generado por tools/gen_bootmenu_font.py (no editar) */",
       "#ifndef AURORA_BOOT_FONT_H", "#define AURORA_BOOT_FONT_H", "#include <stdint.h>", "",
       "typedef struct { uint8_t w, h; int8_t bx, by; uint8_t adv; uint16_t off; } abf_glyph_t;",
       "typedef struct { int ascent, descent; const abf_glyph_t *g; const uint8_t *bits; } abf_font_t;", ""]
for tag, fn, name in fonts:
    t = open(os.path.join(root, "kernel/gfx/fonts", fn)).read()
    bmps = {}
    for m in re.finditer(r"glyph_bmp_%s_(\d+)\[\]\s*=\s*\{([^}]*)\}" % name, t):
        bmps[int(m.group(1))] = [int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]+", m.group(2))]
    gl = re.findall(r"\.width\s*=\s*(-?\d+),\s*\.height\s*=\s*(-?\d+),\s*\.bearing_x\s*=\s*(-?\d+),\s*"
                    r"\.bearing_y\s*=\s*(-?\d+),\s*\.advance\s*=\s*(-?\d+)", t)
    asc = int(re.search(r"\.height\s*=\s*(\d+),\s*\.glyphs", t).group(1))
    assert len(gl) == 128, (fn, len(gl))
    desc = 0
    nib = []
    rows = []
    for c in range(32, 127):
        w, h, bx, by, adv = map(int, gl[c])
        off = len(nib) // 2
        data = bmps[c] if w * h else []
        assert len(data) == w * h, (c, len(data), w, h)
        if h:
            desc = max(desc, h - by)
        for v in data:
            nib.append(v >> 4)
        if len(nib) & 1:
            nib.append(0)
        rows.append((w, h, bx, by, adv, off))
    blob = [(nib[i] << 4) | nib[i + 1] for i in range(0, len(nib), 2)]
    out.append("static const abf_glyph_t k_abf_%s_g[95] = {" % tag)
    for r in rows:
        out.append("  {%d,%d,%d,%d,%d,%d}," % r)
    out.append("};")
    out.append("static const uint8_t k_abf_%s_b[%d] = {" % (tag, len(blob)))
    for i in range(0, len(blob), 24):
        out.append("  " + ",".join(str(x) for x in blob[i:i + 24]) + ",")
    out.append("};")
    out.append("static const abf_font_t k_abf_%s = {%d, %d, k_abf_%s_g, k_abf_%s_b};" % (tag, asc, desc, tag, tag))
    out.append("")
    print(fn, "ascent", asc, "descent", desc, "bytes", len(blob), file=sys.stderr)
out.append("#endif")
open(os.path.join(root, "bootloader/common/aurora_boot_font.h"), "w").write("\n".join(out) + "\n")
