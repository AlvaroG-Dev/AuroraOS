#!/usr/bin/env python3
# Genera lock_fonts.h: Inter rasterizada a los tamaños de la pantalla de
# bloqueo (reloj enorme, fecha, nombre, texto). Latin-1 completo para tildes.
#   python3 user/glibc/apps/bloqueo/gen_fonts.py > user/glibc/apps/bloqueo/lock_fonts.h
import sys
from PIL import ImageFont, Image, ImageDraw

TTF = 'kernel/gfx/pre-fonts-tmp/Inter-VariableFont_opsz,wght.ttf'
LATIN = [chr(c) for c in range(32, 127)] + [chr(c) for c in range(0xA1, 0x100)]
CLOCK = list(' 0123456789:')
# (nombre, tamaño px, peso, caracteres)
FONTS = [('lk_clock', 176, 200, CLOCK),
         ('lk_date', 30, 400, LATIN),
         ('lk_name', 28, 600, LATIN),
         ('lk_ui', 18, 400, LATIN),
         ('lk_small', 15, 500, LATIN),
         ('lk_avatar', 44, 500, LATIN)]

out = ['// GENERADO por gen_fonts.py (Inter). No editar a mano.',
       '#pragma once', '#include <stdint.h>', '',
       '// bx/by: esquina superior izquierda del glifo respecto al origen en la',
       '// linea base (by < 0 = por encima).',
       'typedef struct { uint16_t w, h; int16_t bx, by; uint16_t adv; const uint8_t *bm; } lk_glyph_t;',
       'typedef struct { int size; lk_glyph_t g[256]; } lk_font_t;', '']
for name, size, wght, chars in FONTS:
    f = ImageFont.truetype(TTF, size)
    try:
        f.set_variation_by_axes([min(max(size, 14), 32), wght])
    except Exception as e:
        print('aviso: %s' % e, file=sys.stderr)
    glyphs = {}
    for ch in chars:
        c = ord(ch)
        adv = int(round(f.getlength(ch)))
        bb = f.getbbox(ch, anchor='ls')
        if ch == ' ' or not bb or bb[2] <= bb[0] or bb[3] <= bb[1]:
            glyphs[c] = (0, 0, 0, 0, adv, None)
            continue
        w, h = bb[2] - bb[0], bb[3] - bb[1]
        img = Image.new('L', (w, h), 0)
        ImageDraw.Draw(img).text((-bb[0], -bb[1]), ch, font=f, fill=255, anchor='ls')
        px = list(img.getdata())
        var = '%s_g%d' % (name, c)
        out.append('static const uint8_t %s[] = {' % var)
        for i in range(0, len(px), 24):
            out.append('  ' + ','.join('%d' % p for p in px[i:i + 24]) + ',')
        out.append('};')
        glyphs[c] = (w, h, bb[0], bb[1], adv, var)
    out.append('static const lk_font_t %s = {' % name)
    out.append('  .size = %d,' % size)
    out.append('  .g = {')
    for c, (w, h, bx, by, adv, var) in sorted(glyphs.items()):
        out.append('    [%d] = {%d, %d, %d, %d, %d, %s},' % (c, w, h, bx, by, adv, var or '0'))
    out.append('  }')
    out.append('};')
    out.append('')
print('\n'.join(out))
