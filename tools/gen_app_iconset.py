#!/usr/bin/env python3
"""Set de iconos de las apps de Aurora (familia neutra, estilo Windows 11/FlowOS).

Reglas: todas las apps comparten la MISMA baldosa redondeada (grafito azulado,
sin degradados) y el mismo lenguaje: glifo blanco con un unico tono secundario
acero. Nada de un color distinto por app y nada de verde (el verde aurora es solo
identidad: logo y acentos del sistema).
Salida: assets/brand/appicons/<nombre>.png (512) y hoja de muestra; con --bmp
tambien assets/system/icons/app-<nombre>.bmp (128, 32 bpp con alfa)."""
import os, sys
import numpy as np
from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
OUT = os.path.join(ROOT, "assets/brand/appicons")
SYS = os.path.join(ROOT, "assets/system/icons")
S = 1024  # lienzo (se reduce a 512)
W = (255, 255, 255, 255)

TILE = (0x39, 0x41, 0x4E)   # baldosa comun
STEEL = (0x9A, 0xA8, 0xBD)  # tono secundario comun
STEEL_L = (0xD3, 0xDB, 0xE6)
# Tonos apagados con la misma luminosidad y saturacion: color, pero una sola familia.
PAL = {"archivos": (0x4A, 0x7C, 0xB8), "notas": (0xB0, 0x86, 0x3A),
       "configuracion": (0x5C, 0x67, 0x7A), "calculadora": (0x3E, 0x8E, 0x88),
       "monitor": (0x76, 0x6A, 0xB0), "imagenes": (0xB0, 0x60, 0x70),
       "terminal": (0x32, 0x38, 0x43), "aplicaciones": (0x5A, 0x6E, 0xB0),
       "generic": (0x5C, 0x67, 0x7A)}


def tile(col):
    im = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    d.rounded_rectangle((32, 32, S - 32, S - 32), radius=232, fill=col + (255,))
    return im, d


# Glifos: Fluent UI System Icons (Microsoft, MIT), el mismo grupo para todos:
# assets/brand/appicons/fluent/. Se pintan en blanco sobre la baldosa comun.
FLUENT = {"archivos": "folder_48_filled", "notas": "note_48_filled",
          "configuracion": "settings_48_filled", "calculadora": "calculator_24_filled",
          "monitor": "data_bar_vertical_32_filled", "imagenes": "image_48_filled",
          "terminal": "window_console_20_filled", "aplicaciones": "apps_48_filled",
          "generic": "app_generic_48_filled"}


def glyph(name):
    import subprocess, io
    svg = open(os.path.join(ROOT, "assets/brand/appicons/fluent", FLUENT[name] + ".svg")).read()
    svg = svg.replace("<path ", '<path fill="#FFFFFF" ', 1) if 'fill=' not in svg else svg
    size = 560
    png = subprocess.run(["rsvg-convert", "-w", str(size), "-h", str(size)], input=svg.encode(),
                         capture_output=True, check=True).stdout
    return Image.open(io.BytesIO(png)).convert("RGBA")


def build(name):
    im, d = tile(PAL[name])
    g = glyph(name)
    im.alpha_composite(g, ((S - g.width) // 2, (S - g.height) // 2))
    return im.resize((512, 512), Image.LANCZOS)


def save_bmp32(im, path):
    a = np.asarray(im.convert("RGBA"))
    bgra = a[..., [2, 1, 0, 3]][::-1].copy()
    h, w = a.shape[:2]
    hdr = b"BM" + (54 + bgra.nbytes).to_bytes(4, "little") + b"\0\0\0\0" + (54).to_bytes(4, "little")
    dib = (40).to_bytes(4, "little") + w.to_bytes(4, "little") + h.to_bytes(4, "little") + \
        (1).to_bytes(2, "little") + (32).to_bytes(2, "little") + b"\0" * 24
    with open(path, "wb") as f:
        f.write(hdr + dib + bgra.tobytes())


def main():
    os.makedirs(OUT, exist_ok=True)
    icons = {n: build(n) for n in PAL}
    for n, im in icons.items():
        im.save(os.path.join(OUT, n + ".png"))
        if "--bmp" in sys.argv:
            save_bmp32(im.resize((128, 128), Image.LANCZOS), os.path.join(SYS, "app-%s.bmp" % n))
    # hoja de muestra sobre fondo oscuro y claro
    names = list(PAL)
    cell, pad = 200, 36
    sheet = Image.new("RGBA", (pad + len(names) * (cell + pad), 2 * (cell + 80) + pad), (0, 0, 0, 0))
    try:
        font = ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 22)
    except Exception:
        font = None
    for row, bg in enumerate(((0x0E, 0x14, 0x12), (0xF4, 0xF7, 0xF5))):
        y0 = pad + row * (cell + 80)
        ImageDraw.Draw(sheet).rectangle((0, y0 - pad // 2, sheet.width, y0 + cell + 80 - pad // 2), fill=bg + (255,))
        for i, n in enumerate(names):
            x = pad + i * (cell + pad)
            sheet.alpha_composite(icons[n].resize((cell, cell), Image.LANCZOS), (x, y0))
            col = (0xE8, 0xF2, 0xEE) if row == 0 else (0x14, 0x20, 0x1B)
            ImageDraw.Draw(sheet).text((x, y0 + cell + 14), n.capitalize(), fill=col + (255,), font=font)
    sheet.convert("RGB").save(os.path.join(OUT, "hoja_iconos.png"))
    print("OK", OUT)


main()
