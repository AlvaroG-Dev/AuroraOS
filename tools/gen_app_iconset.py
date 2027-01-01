#!/usr/bin/env python3
"""Set de iconos de las apps de Aurora.

Reglas: todas las apps comparten la MISMA baldosa redondeada (tinta azulada en
modo oscuro, blanca en modo claro, sin degradados) y glifos del mismo grupo. El
color vivo va en el glifo y es el acento de cada app, el mismo que usa dentro de
su ventana, asi el icono y la app se reconocen juntos.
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

# Dos juegos, uno por modo del escritorio (el Dock elige por tema).
SETS = {"": (0x1C, 0x23, 0x40), "-claro": (0xFF, 0xFF, 0xFF)}
# Glifo de cada app: (sobre baldosa oscura, sobre baldosa blanca)
GLYPH = {"aplicaciones": ("#37DDE6", "#00A3B8"), "archivos": ("#4DA0FF", "#1F74F5"),
         "terminal": ("#3EE89B", "#0DA868"), "notas": ("#FFCB2E", "#F2A900"),
         "imagenes": ("#FF6678", "#F5364C"), "configuracion": ("#8F9DFF", "#4656E0"),
         "calculadora": ("#FF9440", "#F97316"), "monitor": ("#B08CFF", "#7A45F0"),
         "tienda": ("#5B96FF", "#2E6BF0"), "generic": ("#9FB2E8", "#5B74C9")}
NAMES = tuple(GLYPH)


def tile(col):
    im = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    d.rounded_rectangle((32, 32, S - 32, S - 32), radius=232, fill=col + (255,))
    return im, d


# Glifos: Fluent UI System Icons (Microsoft, MIT), el mismo grupo para todos:
# assets/brand/appicons/fluent/.
FLUENT = {"archivos": "folder_48_filled", "notas": "note_48_filled",
          "configuracion": "settings_48_filled", "calculadora": "calculator_24_filled",
          "monitor": "data_bar_vertical_32_filled", "imagenes": "image_48_filled",
          "terminal": "window_console_20_filled", "aplicaciones": "apps_48_filled",
          "generic": "app_generic_48_filled"}


def glyph(name, col="#FFFFFF"):
    import subprocess, io
    src = "tienda.svg" if name == "tienda" else "fluent/" + FLUENT[name] + ".svg"  # Tienda: glifo propio
    svg = open(os.path.join(ROOT, "assets/brand/appicons", src)).read()
    svg = svg.replace("<path ", '<path fill="%s" ' % col, 1)
    size = 640
    png = subprocess.run(["rsvg-convert", "-w", str(size), "-h", str(size)], input=svg.encode(),
                         capture_output=True, check=True).stdout
    return Image.open(io.BytesIO(png)).convert("RGBA")


def build(name, suffix=""):
    im, d = tile(SETS[suffix])
    g = glyph(name, GLYPH[name][1 if suffix else 0])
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
    for row, (suf, bg) in enumerate((("", (0x2B, 0x50, 0xC8)), ("-claro", (0xC9, 0xD8, 0xFF)))):
        y0 = pad + row * (cell + 2 * pad)
        ImageDraw.Draw(sheet).rectangle((0, y0 - pad, sheet.width, y0 + cell + pad), fill=bg + (255,))
        for i, n in enumerate(NAMES):
            sheet.alpha_composite(sheets[suf][n].resize((cell, cell), Image.LANCZOS), (pad + i * (cell + pad), y0))
    sheet.convert("RGB").save(os.path.join(OUT, "hoja_iconos.png"))
    print("OK", OUT)


main()
