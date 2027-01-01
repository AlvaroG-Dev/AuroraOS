#!/usr/bin/env python3
"""Iconos de las apps de Aurora.

Reglas (minimalistas, con la misma logica que los de Windows 11): dos a cuatro
formas grandes por icono, vistas de frente, sobre fondo transparente y sin baldosa.
Rejilla de 48: esquina exterior de 2, interior de 1; formas base de 36x48, 48x36,
42x42 o circulo de 48. Degradado suave a 120 grados entre tonos vecinos, sombra corta
solo de una capa sobre la de debajo. Sin contornos, brillos, texturas ni detalle que
no se vea a 48 px. Gama: azules, pizarra y blanco; turquesa como segundo tono.
El mismo dibujo vale para el modo oscuro y el claro.
Salida: assets/brand/appicons/<nombre>.svg y .png (512) y hoja de muestra; con --bmp
tambien assets/system/icons/app-<nombre>{,-claro}.bmp (128, 32 bpp con alfa)."""
import io, math, os, subprocess, sys
import numpy as np
from PIL import Image

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
OUT = os.path.join(ROOT, "assets/brand/appicons")
SYS = os.path.join(ROOT, "assets/system/icons")


def lg(i, c0, c1):
    """Degradado lineal a 120 grados."""
    return ('<linearGradient id="%s" x1=".25" y1="0" x2=".75" y2="1"><stop offset="0" stop-color="%s"/>'
            '<stop offset="1" stop-color="%s"/></linearGradient>') % (i, c0, c1)


DEFS = "".join([
    lg("b1", "#7FD0FF", "#3BA4F7"), lg("b2", "#3A9BF5", "#1672DE"), lg("b3", "#1B6AD0", "#104A9E"),
    lg("b4", "#14549F", "#0E3672"), lg("t1", "#5FE3E8", "#22B4D6"),
    lg("w1", "#FFFFFF", "#DDE5F0"), lg("g1", "#A9B5C6", "#7D8BA1"), lg("g2", "#6F7D94", "#505D73"),
    lg("g3", "#414D63", "#2A3447"), lg("sky", "#63C5FB", "#8FB4FF"),
    '<filter id="s" x="-30%" y="-30%" width="160%" height="170%"><feGaussianBlur stdDeviation="9"/></filter>',
])
_n = [0]


def rr(x, y, w, h, r, fill, extra=""):
    return '<rect x="%g" y="%g" width="%g" height="%g" rx="%g" fill="%s" %s/>' % (x, y, w, h, r, fill, extra)


def path(d, fill="none", extra=""):
    return '<path d="%s" fill="%s" %s/>' % (d, fill, extra)


def circ(x, y, r, fill):
    return '<circle cx="%g" cy="%g" r="%g" fill="%s"/>' % (x, y, r, fill)


def clip(shape, body):
    _n[0] += 1
    return '<clipPath id="k%d">%s</clipPath><g clip-path="url(#k%d)">%s</g>' % (_n[0], shape, _n[0], body)


def over(base, top, o=.38):
    """Pone `top` sobre `base` con su sombra recortada a la forma de debajo."""
    sh = '<g transform="translate(0 9)" filter="url(#s)" opacity="%g">%s</g>' % (o, _black(top))
    return clip(base, base + sh) + top


def _black(svg):
    import re
    return re.sub(r'(fill|stroke)="(url\(#\w+\)|#\w+)"', r'\1="#06142E"', svg)


def gear(cx, cy, ro, ri, n, top=.42, bot=.66):
    p = ""
    st = math.pi / n
    for k in range(n):
        a = 2 * st * k
        q = [(cx + r * math.sin(a + d), cy - r * math.cos(a + d))
             for r, d in ((ri, -st * bot), (ro, -st * top), (ro, st * top), (ri, st * bot))]
        p += ("M" if k == 0 else "A%g %g 0 0 1 " % (ri, ri)) + "%.1f %.1f" % q[0]
        p += "L%.1f %.1f" % q[1] + "A%g %g 0 0 1 %.1f %.1f" % ((ro, ro) + q[2]) + "L%.1f %.1f" % q[3]
    return p + "Z"


def i_aplicaciones():
    s = rr(40, 62, 196, 196, 20, "url(#b2)") + rr(40, 276, 196, 196, 20, "url(#b3)") + rr(254, 276, 196, 196, 20, "url(#b2)")
    return s + '<g transform="rotate(45 364 148)">' + rr(276, 60, 176, 176, 20, "url(#t1)") + "</g>"


def i_archivos():
    back = path("M30 98a22 22 0 0 1 22-22H186L236 126H460a22 22 0 0 1 22 22V380H30Z", "url(#b3)")
    front = path("M30 198a22 22 0 0 1 22-22H460a22 22 0 0 1 22 22V414a22 22 0 0 1-22 22H52a22 22 0 0 1-22-22Z", "url(#b1)")
    return over(back, front, .5)


def i_terminal():
    body = rr(30, 70, 452, 372, 22, "url(#g3)")
    s = body + clip(body, rr(30, 70, 452, 74, 0, "url(#g1)"))
    s += path("M100 212L164 274L100 336", "none", 'stroke="#5FE3E8" stroke-width="36" stroke-linejoin="round" stroke-linecap="round"')
    return s + rr(214, 322, 150, 34, 8, "#FFFFFF")


def i_notas():
    body = rr(74, 48, 364, 434, 22, "url(#w1)")
    s = body + clip(body, rr(74, 48, 364, 104, 0, "url(#b2)"))
    for k in range(4):
        s += rr(124 + k * 80, 24, 24, 72, 12, "url(#b4)")
    for y, w in ((216, 244), (290, 244), (364, 150)):
        s += rr(134, y, w, 28, 8, "#2F83E6")
    return s


def i_imagenes():
    body = rr(36, 52, 440, 408, 22, "url(#sky)")
    s = circ(352, 158, 44, "#FFFFFF")
    far = path("M214 460L366 264a20 20 0 0 1 32 0L560 460Z", "url(#b2)")
    near = path("M-40 460L170 212a20 20 0 0 1 31 0L412 460Z", "url(#b4)")
    return clip(body, body + s + far + near)


def i_configuracion():
    g = path(gear(256, 256, 232, 180, 8), "url(#g2)", 'stroke="url(#g2)" stroke-width="14" stroke-linejoin="round"')
    ring = circ(256, 256, 118, "url(#w1)")
    return over(g, ring, .5) + over(ring, circ(256, 256, 76, "url(#b2)"), .25)


def i_calculadora():
    s = rr(74, 30, 364, 452, 22, "url(#g3)") + rr(112, 68, 288, 104, 11, "url(#b1)")
    for j in range(3):
        for i in range(3):
            s += rr(112 + i * 102, 206 + j * 84, 84, 66, 11, "url(#b2)" if i == 2 else "url(#w1)")
    return s


def i_monitor():
    body = rr(36, 46, 440, 420, 22, "url(#b4)")
    line = "M36 338L146 246L232 318L352 156L476 262"
    s = clip(body, body + path(line + "V466H36Z", "url(#b2)"))
    return s + clip(body, path(line, "none", 'stroke="#5FE3E8" stroke-width="32" stroke-linejoin="round"'))


def i_tienda():
    s = path("M166 190V112a70 70 0 0 1 70-70H276a70 70 0 0 1 70 70V190", "none", 'stroke="url(#b1)" stroke-width="34"')
    s += rr(40, 140, 432, 342, 22, "url(#b2)")
    return s + path("M234 206H278V318H336L256 408L176 318H234Z", "#FFFFFF", 'stroke="#FFFFFF" stroke-width="8" stroke-linejoin="round"')


def i_discos():
    s = path("M104 104a22 22 0 0 1 21-16H387a22 22 0 0 1 21 16L482 306H30Z", "url(#g1)")
    s += path("M30 284H482V402a22 22 0 0 1-22 22H52a22 22 0 0 1-22-22Z", "url(#g3)")
    return s + rr(80, 338, 210, 32, 8, "url(#b1)") + circ(412, 354, 22, "url(#t1)")


def i_generic():
    body = rr(30, 62, 452, 388, 22, "url(#w1)")
    s = body + clip(body, rr(30, 62, 452, 88, 0, "url(#b2)"))
    return s + rr(78, 198, 150, 204, 11, "url(#b1)") + rr(256, 198, 178, 90, 11, "url(#g1)") + rr(256, 312, 178, 90, 11, "url(#g1)")


def i_documento():
    page = path("M96 30H296L416 150V460a22 22 0 0 1-22 22H118a22 22 0 0 1-22-22V52a22 22 0 0 1 22-22Z".replace("M96 30", "M118 30"), "url(#w1)")
    s = over(page, path("M296 30L416 150H318a22 22 0 0 1-22-22Z", "url(#b1)"), .25)
    for y, w in ((226, 200), (296, 200), (366, 120)):
        s += rr(156, y, w, 26, 8, "#8FA0BA")
    return s


NAMES = ("aplicaciones", "archivos", "terminal", "notas", "imagenes", "configuracion",
         "calculadora", "monitor", "tienda", "discos", "generic", "documento")


def build(name):
    svg = '<svg xmlns="http://www.w3.org/2000/svg" width="512" height="512" viewBox="0 0 512 512"><defs>%s</defs>%s</svg>\n' % (
        DEFS, globals()["i_" + name]())
    svg = svg.replace('stop-color="#FFFFFF00"', 'stop-color="#FFFFFF" stop-opacity="0"')
    with open(os.path.join(OUT, name + ".svg"), "w") as f:
        f.write(svg)
    png = subprocess.run(["rsvg-convert", "-w", "1024", "-h", "1024"], input=svg.encode(),
                         capture_output=True, check=True).stdout
    return Image.open(io.BytesIO(png)).convert("RGBA")


def shrink(im, n):
    """Reduce con alfa premultiplicado (sin halos en los bordes)."""
    a = np.asarray(im).astype(np.float32)
    al = a[..., 3:4] / 255
    ch = [Image.fromarray(c).resize((n, n), Image.LANCZOS) for c in
          (a[..., 0] * al[..., 0], a[..., 1] * al[..., 0], a[..., 2] * al[..., 0], a[..., 3])]
    r = np.stack([np.asarray(c) for c in ch], -1)
    k = np.clip(r[..., 3:4], 1, 255) / 255
    r[..., :3] = r[..., :3] / k
    return Image.fromarray(np.clip(r + .5, 0, 255).astype(np.uint8), "RGBA")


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
    icons = {n: build(n) for n in NAMES}
    for n, im in icons.items():
        shrink(im, 512).save(os.path.join(OUT, n + ".png"))
        if "--bmp" in sys.argv:
            b = shrink(im, 128)
            for suf in ("", "-claro"):
                save_bmp32(b, os.path.join(SYS, "app-%s%s.bmp" % (n, suf)))
    if "--bmp" in sys.argv:  # el terminal usa estos dos nombres para su ventana
        for m in ("dark", "light"):
            save_bmp32(shrink(icons["terminal"], 100), os.path.join(SYS, "terminal-window-%s.bmp" % m))
        # Escritorio: carpeta y documento de la misma familia
        save_bmp32(shrink(icons["archivos"], 128), os.path.join(SYS, "folder-icon.bmp"))
        for m in ("dark", "light"):
            save_bmp32(shrink(icons["documento"], 128), os.path.join(SYS, "file-%s.bmp" % m))
    # Hoja: grande y a tamano de Dock, sobre oscuro y claro
    cell, pad = 160, 28
    sheet = Image.new("RGBA", (pad + len(NAMES) * (cell + pad), 2 * (cell + 56 + 3 * pad)))
    for row, bg in enumerate(((0x24, 0x36, 0x86), (0xC9, 0xD8, 0xFF))):
        y0 = row * (cell + 56 + 3 * pad)
        sheet.paste(bg + (255,), (0, y0, sheet.width, y0 + cell + 56 + 3 * pad))
        for i, n in enumerate(NAMES):
            x = pad + i * (cell + pad)
            sheet.alpha_composite(shrink(icons[n], cell), (x, y0 + pad))
            sheet.alpha_composite(shrink(icons[n], 56), (x + 52, y0 + cell + 2 * pad))
    sheet.convert("RGB").save(os.path.join(OUT, "hoja_iconos.png"))
    print("OK", OUT)


main()
