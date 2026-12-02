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
# Dos juegos, uno por modo del escritorio (el Dock elige por tema):
#   oscuro: baldosa grafito azulado como el escritorio + glifo menta claro
#   claro : baldosa casi blanca + glifo teal profundo
SETS = {"": ((0x22, 0x37, 0x3D), "#E4F6F1"), "-claro": ((0xF3, 0xF6, 0xF7), "#1F7A78")}
NAMES = ("archivos", "notas", "configuracion", "calculadora", "monitor", "imagenes",
         "terminal", "aplicaciones", "generic")
PAL = {n: SETS[""][0] for n in NAMES}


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


def glyph(name, col="#FFFFFF"):
    import subprocess, io
    svg = open(os.path.join(ROOT, "assets/brand/appicons/fluent", FLUENT[name] + ".svg")).read()
    svg = svg.replace("<path ", '<path fill="%s" ' % col, 1)
    size = 640
    png = subprocess.run(["rsvg-convert", "-w", str(size), "-h", str(size)], input=svg.encode(),
                         capture_output=True, check=True).stdout
    return Image.open(io.BytesIO(png)).convert("RGBA")


def build(name, suffix=""):
    tcol, gcol = SETS[suffix]
    im, d = tile(tcol)
    g = glyph(name, gcol)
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
    sheets = {}
    for suf in SETS:
        icons = {n: build(n, suf) for n in NAMES}
        sheets[suf] = icons
        for n, im in icons.items():
            im.save(os.path.join(OUT, n + suf + ".png"))
            if "--bmp" in sys.argv:
                save_bmp32(im.resize((128, 128), Image.LANCZOS), os.path.join(SYS, "app-%s%s.bmp" % (n, suf)))
    if "--bmp" in sys.argv:  # el terminal usa estos dos nombres para su ventana
        save_bmp32(sheets[""]["terminal"].resize((100, 100), Image.LANCZOS),
                   os.path.join(SYS, "terminal-window-dark.bmp"))
        save_bmp32(sheets["-claro"]["terminal"].resize((100, 100), Image.LANCZOS),
                   os.path.join(SYS, "terminal-window-light.bmp"))
    cell, pad = 160, 28
    sheet = Image.new("RGBA", (pad + len(NAMES) * (cell + pad), 2 * (cell + 2 * pad)), (0, 0, 0, 0))
    for row, (suf, bg) in enumerate((("", (0x0E, 0x14, 0x12)), ("-claro", (0xE9, 0xEE, 0xEE)))):
        y0 = pad + row * (cell + 2 * pad)
        ImageDraw.Draw(sheet).rectangle((0, y0 - pad, sheet.width, y0 + cell + pad), fill=bg + (255,))
        for i, n in enumerate(NAMES):
            sheet.alpha_composite(sheets[suf][n].resize((cell, cell), Image.LANCZOS), (pad + i * (cell + pad), y0))
    sheet.convert("RGB").save(os.path.join(OUT, "hoja_iconos.png"))
    print("OK", OUT)


main()
