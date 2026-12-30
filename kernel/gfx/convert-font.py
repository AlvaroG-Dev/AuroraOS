#!/usr/bin/env python3
"""Rasteriza una fuente a una cabecera C (font_aa_t). Requiere Pillow.

  convert-font.py FICHERO TAMAÑO NOMBRE [--mono]

Además del ASCII (glyphs[]) exporta la tabla `ext`: los caracteres Latin-1 y
otros habituales (guiones, comillas, flechas, €...) con sus acentos de verdad y,
salvo con --mono, cada glifo en 4 posiciones subpíxel. Así el espaciado es el de
la fuente (avances en 1/64 px) y no el que sale de redondear cada letra.
Todas las cabeceras del sistema: make -C user regen-font
"""
import sys
from PIL import Image, ImageDraw, ImageFont

args = [a for a in sys.argv[1:] if not a.startswith('--')]
path, size, name = args[0], int(args[1]), args[2]
mono = '--mono' in sys.argv
font = ImageFont.truetype(path, size, layout_engine=ImageFont.Layout.BASIC)
big = ImageFont.truetype(path, 1024, layout_engine=ImageFont.Layout.BASIC)
PH = 1 if mono else 4
EXTRA = [0x131, 0x152, 0x153, 0x2013, 0x2014, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
         0x2026, 0x20AC, 0x2190, 0x2191, 0x2192, 0x2193, 0x2212, 0x2248, 0x2264, 0x2265,
         0x2318, 0x2713, 0x2715]
if mono:
    EXTRA += list(range(0x2500, 0x25A0)) + [0x25A0, 0x25B2, 0x25B6, 0x25BC, 0x25C0,
                                             0x25CB, 0x25CF, 0x276F, 0xE0A0, 0xE0B0, 0xE0B2]
EXTRA = sorted(EXTRA)
CPS = list(range(128)) + list(range(0xA0, 0x100)) + EXTRA
PAD = 4
notdef = font.getmask('\uFFFE').getbbox()
out, bitmaps, rows = [], {}, []


def raster(ch, frac):
    w = int(font.getlength(ch)) + 2 * PAD + size
    img = Image.new('L', (w, size * 2 + 2 * PAD), 0)
    ImageDraw.Draw(img).text((PAD + frac, PAD), ch, font=font, fill=255)
    bb = img.getbbox()
    if not bb:
        return None
    return bb[0] - PAD, bb[1] - PAD, bb[2] - bb[0], bb[3] - bb[1], img.crop(bb).tobytes()


adv64 = []
for cp in CPS:
    a = big.getlength(chr(cp)) * size / 1024.0 if cp >= 32 and cp != 127 else 0
    adv64.append(round(a) * 64 if mono else round(a * 64))

for ph in range(PH):
    for i, cp in enumerate(CPS):
        r = raster(chr(cp), ph / PH) if cp > 32 and cp not in (127, 0xA0, 0xAD) else None
        adv = (adv64[i] + 32) // 64
        if not r:
            rows.append((0, 0, 0, 0, adv, '0'))
            continue
        x, y, w, h, px = r
        if px not in bitmaps:
            v = 'b_%s_%d' % (name, len(bitmaps))
            bitmaps[px] = v
            out.append('static const uint8_t %s[] = {%s};' % (v, ','.join(map(str, px))))
        rows.append((w, h, x, size - y, adv, bitmaps[px]))


def tab(rs):
    return ',\n'.join('  {%d,%d,%d,%d,%d,%s}' % r for r in rs)


n = len(CPS)
print('// GENERADO por kernel/gfx/convert-font.py. No editar a mano.')
print('#pragma once\n#include "../font_aa.h"\n')
print('\n'.join(out))
print('static const uint16_t x_%s[] = {%s};' % (name, ','.join(map(str, EXTRA))))
print('static const uint16_t a_%s[] = {%s};' % (name, ','.join(map(str, adv64))))
print('static const glyph_aa_t e_%s[] = {\n%s};' % (name, tab(rows)))
print('static const font_aa_t %s = {\n  .height = %d,\n  .glyphs = {\n%s},' % (name, size, tab(rows[:128])))
print('  .phases = %d, .count = %d, .nextra = %d,\n  .extra = x_%s, .adv64 = a_%s, .ext = e_%s};'
      % (PH, n, len(EXTRA), name, name, name))
