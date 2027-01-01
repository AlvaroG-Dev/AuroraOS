#!/usr/bin/env python3
"""Iconos de las apps de Aurora.

Reglas: cada icono es un OBJETO dibujado (carpeta, cuaderno, foto...) sobre fondo
transparente, sin baldosa. Todos comparten materiales: papel blanco azulado, tinta
azul noche, y los tonos del fondo de Aurora (azul, violeta, turquesa). Ninguno es
de un solo color: llevan luz arriba, canto claro y sombra entre sus piezas. Los
calidos solo salen como detalle pequeno (el sol de la foto, la madera del lapiz).
El mismo dibujo vale para el modo oscuro y el claro.
Salida: assets/brand/appicons/<nombre>.svg y .png (512) y hoja de muestra; con --bmp
tambien assets/system/icons/app-<nombre>{,-claro}.bmp (128, 32 bpp con alfa)."""
import io, math, os, subprocess, sys
import numpy as np
from PIL import Image

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
OUT = os.path.join(ROOT, "assets/brand/appicons")
SYS = os.path.join(ROOT, "assets/system/icons")


def lg(i, *cols, d="v"):
    """Degradado lineal i; cols repartidos por igual. d: v, h o x (diagonal)."""
    x2, y2 = {"v": (0, 1), "h": (1, 0), "x": (1, 1)}[d]
    n = len(cols) - 1
    st = "".join('<stop offset="%.3f" stop-color="%s"/>' % (k / n, c) for k, c in enumerate(cols))
    return '<linearGradient id="%s" x1="0" y1="0" x2="%d" y2="%d">%s</linearGradient>' % (i, x2, y2, st)


DEFS = "".join([
    lg("paper", "#FFFFFF", "#DDE6FB"), lg("paper2", "#E3EAFC", "#B9C7EC"),
    lg("ink", "#34437F", "#161D42"), lg("ink2", "#4A5CA4", "#2A3770"),
    lg("blue", "#6DB4FF", "#2A66F2"), lg("blueD", "#3B7BEE", "#1C44B8"),
    lg("violet", "#A48BFF", "#5A3FE0"), lg("turq", "#62E8E2", "#0FA3C4"),
    lg("steel", "#F4F7FF", "#9FB0DC"), lg("steelD", "#8496C9", "#4C5D97"),
    lg("sky", "#2B2F8F", "#6A45D6", "#B98CF5"),
    lg("w1", "#5B7CFF", "#2F48D0"), lg("w2", "#45B4FF", "#1B6FDC"), lg("w3", "#55E3D2", "#0C8FA8"),
    lg("arc", "#43E3CF", "#3D9BFF", "#8C63FF", d="h"),
    lg("rim", "#FFFFFF", "#FFFFFF00"),
    '<filter id="s" x="-20%" y="-20%" width="140%" height="150%"><feGaussianBlur stdDeviation="9"/></filter>',
    '<filter id="s2" x="-20%" y="-20%" width="140%" height="150%"><feGaussianBlur stdDeviation="5"/></filter>',
])


def rr(x, y, w, h, r, fill, extra=""):
    return '<rect x="%g" y="%g" width="%g" height="%g" rx="%g" fill="%s" %s/>' % (x, y, w, h, r, fill, extra)


def rim(x, y, w, h, r, o=.6, k=5):
    """Canto iluminado por arriba."""
    return rr(x + k / 2, y + k / 2, w - k, h - k, r - k / 2, "none",
              'stroke="url(#rim)" stroke-width="%g" stroke-opacity="%g"' % (k, o))


def shadow(x, y, w, h, r, o=.35, f="s"):
    return rr(x, y, w, h, r, "#0B1236", 'opacity="%g" filter="url(#%s)"' % (o, f))


def gear(cx, cy, ro, ri, n, top=.46, bot=.62):
    """Rueda dentada con dientes trapezoidales de esquinas suaves (por el trazo)."""
    p = []
    for k in range(n):
        a = 2 * math.pi * k / n
        st = math.pi / n
        for r, da in ((ri, -st * bot), (ro, -st * top), (ro, st * top), (ri, st * bot)):
            p.append((cx + r * math.sin(a + da), cy - r * math.cos(a + da)))
    return "M" + "L".join("%.1f %.1f" % q for q in p) + "Z"


def i_aplicaciones():
    s = ""
    for x, y, c in ((52, 52, "blue"), (268, 52, "violet"), (52, 268, "turq"), (268, 268, "paper")):
        s += shadow(x + 4, y + 16, 184, 180, 50, .3, "s2") + rr(x, y, 192, 192, 54, "url(#%s)" % c)
        s += rim(x, y, 192, 192, 54, .75, 6)
    # dentro de cada pieza, un trozo de app: ventana, rueda, grafica y lista
    s += rr(94, 104, 108, 88, 18, "#FFFFFF", 'opacity=".95"') + rr(94, 104, 108, 28, 14, "#BFDcFF")
    s += rr(110, 148, 56, 10, 5, "#4C8BFA") + rr(110, 168, 36, 10, 5, "#9CC4FF")
    s += '<circle cx="364" cy="148" r="38" fill="none" stroke="#FFFFFF" stroke-opacity=".35" stroke-width="20"/>'
    s += '<path d="M364 110a38 38 0 0 1 33 57" fill="none" stroke="#FFFFFF" stroke-width="20" stroke-linecap="round"/>'
    for x, h, o in ((100, 44, .7), (137, 72, .85), (174, 98, 1)):
        s += rr(x, 412 - h, 24, h, 10, "#FFFFFF", 'opacity="%g"' % o)
    for y, c, w in ((318, "#3D7BFF", 76), (354, "#7B5CF5", 58), (390, "#12B5CF", 68)):
        s += '<circle cx="318" cy="%d" r="11" fill="%s"/>' % (y + 6, c) + rr(342, y, w, 12, 6, "#A9B8E2")
    return s


def i_archivos():
    s = '<path d="M36 138c0-25 19-44 44-44h104c13 0 24 5 33 14l28 30h187c25 0 44 19 44 44v200H36Z" fill="url(#blueD)"/>'
    s += '<path d="M39 140c0-24 18-43 41-43h104c12 0 22 4 31 13l29 31h188c23 0 41 17 41 40" fill="none" stroke="#9CC8FF" stroke-opacity=".7" stroke-width="5"/>'
    s += shadow(84, 150, 344, 200, 20, .3, "s2")
    s += '<g transform="rotate(-3 256 260)">' + rr(88, 142, 330, 230, 20, "url(#paper2)") + "</g>"
    s += rr(78, 164, 356, 220, 20, "url(#paper)")
    s += rr(106, 184, 120, 10, 5, "#9DB2E8")
    s += shadow(30, 200, 452, 200, 44, .35, "s2")
    s += '<path d="M28 250c0-25 19-44 44-44h368c25 0 44 19 44 44v128c0 29-21 50-50 50H78c-29 0-50-21-50-50Z" fill="url(#blue)"/>'
    s += '<path d="M31 250c0-23 18-41 41-41h368c23 0 41 18 41 41v128c0 27-20 47-47 47H78c-27 0-47-20-47-47Z" fill="none" stroke="url(#rim)" stroke-opacity=".8" stroke-width="6"/>'
    s += rr(190, 372, 132, 16, 8, "#FFFFFF", 'opacity=".55"')
    return s


def i_terminal():
    x, y, w, h, r = 30, 66, 452, 380, 58
    s = rr(x, y, w, h, r, "url(#ink)")
    s += '<path d="M30 148v-24c0-34 24-58 58-58h336c34 0 58 24 58 58v24Z" fill="url(#steel)"/>'
    s += rr(30, 146, 452, 5, 0, "#0B1236", 'opacity=".35"')
    for cx, c in ((88, "#FF6A3D"), (126, "#4DA3FF"), (164, "#3EE89B")):
        s += '<circle cx="%d" cy="107" r="13" fill="%s"/>' % (cx, c)
    s += rr(214, 99, 84, 15, 7.5, "#A9B8E2")
    s += '<path d="M84 206l52 46-52 46" fill="none" stroke="#5FE9DF" stroke-width="28" stroke-linecap="round" stroke-linejoin="round"/>'
    s += rr(168, 284, 104, 26, 13, "#FFFFFF")
    s += rr(84, 348, 150, 18, 9, "#6F84D6") + rr(250, 348, 72, 18, 9, "#9C86FF")
    s += rr(84, 384, 92, 18, 9, "#4B5DA8") + rr(192, 384, 168, 18, 9, "#4B5DA8")
    s += rim(x, y, w, h, r, .9, 6)
    s += rr(33, 69, 446, 374, 55, "none", 'stroke="#8FA4F0" stroke-opacity=".45" stroke-width="5"')
    return s


def i_notas():
    s = shadow(84, 76, 320, 392, 44, .3)
    s += rr(70, 62, 330, 404, 46, "url(#violet)")                      # tapa
    s += rr(88, 76, 316, 384, 34, "url(#paper2)") + rr(84, 70, 316, 380, 34, "url(#paper)")
    s += '<path d="M84 142v-38c0-20 14-34 34-34h248c20 0 34 14 34 34v38Z" fill="url(#violet)"/>'
    s += rr(84, 142, 316, 8, 0, "#2B1E8C", 'opacity=".22"')
    for k in range(5):                                                 # anillas
        x = 122 + k * 56
        s += '<circle cx="%d" cy="112" r="12" fill="#2B1E8C" opacity=".55"/>' % (x + 8)
        s += rr(x, 40, 16, 76, 8, "url(#steel)", 'stroke="#5C6DA6" stroke-opacity=".45" stroke-width="2"')
    for y, w in ((196, 232), (244, 200), (292, 232), (340, 128), (388, 92)):
        s += rr(122, y, w, 14, 7, "#B7C5EC")
    s += rr(122, 196, 120, 14, 7, "#5A7BEA")
    # lapiz
    s += '<g transform="translate(300 300) rotate(42)">'
    s += rr(-20, -186, 52, 330, 12, "#0B1236", 'opacity=".35" filter="url(#s2)"')
    s += '<path d="M-28-190c0-14 10-24 28-24s28 10 28 24v26h-56Z" fill="url(#violet)"/>'
    s += rr(-28, -168, 56, 26, 3, "url(#steel)")
    s += rr(-28, -144, 19, 258, 0, "#7FF0E6") + rr(-9, -144, 18, 258, 0, "#2CC4D2") + rr(9, -144, 19, 258, 0, "#1192B4")
    s += '<path d="M-28 112h56L0 184Z" fill="#FFE3BD"/><path d="M9 112h19L0 184Z" fill="#E9BC8A"/><path d="M-10 158h20L0 184Z" fill="#1A2350"/>'
    return s + "</g>"


def i_imagenes():
    s = '<g transform="rotate(9 256 256)">' + rr(62, 84, 388, 340, 44, "url(#steelD)") + rr(62, 84, 388, 340, 44, "url(#paper2)", 'opacity=".75"') + "</g>"
    s += shadow(40, 104, 432, 340, 46, .4, "s2")
    s += '<g transform="rotate(-4 256 256)">' + rr(36, 88, 440, 344, 48, "url(#paper)")
    s += '<clipPath id="c"><rect x="62" y="114" width="388" height="292" rx="28"/></clipPath><g clip-path="url(#c)">'
    s += rr(62, 114, 388, 292, 0, "url(#sky)")
    s += '<circle cx="342" cy="196" r="62" fill="#FFE9C7" opacity=".22"/><circle cx="342" cy="196" r="38" fill="#FFF1D8"/>'
    s += '<path d="M62 272C150 190 226 226 300 268S410 270 450 232V406H62Z" fill="url(#w1)"/>'
    s += '<path d="M62 322C130 270 210 262 290 304S400 330 450 296V406H62Z" fill="url(#w2)"/>'
    s += '<path d="M62 372C150 322 236 334 312 358S410 372 450 352V406H62Z" fill="url(#w3)"/>'
    s += '<path d="M62 272C150 190 226 226 300 268S410 270 450 232M62 322C130 270 210 262 290 304S400 330 450 296M62 372C150 322 236 334 312 358S410 372 450 352" fill="none" stroke="#FFFFFF" stroke-opacity=".45" stroke-width="4"/>'
    s += "</g>" + rr(62, 114, 388, 292, 28, "none", 'stroke="#1A2350" stroke-opacity=".18" stroke-width="4"')
    return s + "</g>"


def i_configuracion():
    g = gear(256, 256, 214, 168, 10)
    s = '<path d="%s" fill="url(#steelD)" stroke="url(#steelD)" stroke-width="30" stroke-linejoin="round" transform="translate(0 7)"/>' % g
    s += '<path d="%s" fill="url(#steel)" stroke="url(#steel)" stroke-width="28" stroke-linejoin="round"/>' % g
    s += '<circle cx="256" cy="256" r="146" fill="url(#steelD)"/><circle cx="256" cy="260" r="140" fill="url(#ink)"/>'
    g2 = gear(256, 256, 104, 80, 8)                                    # engranaje interior
    s += '<path d="%s" fill="#0B1236" opacity=".5" filter="url(#s2)" transform="translate(0 8)"/>' % g2
    s += '<path d="%s" fill="url(#blue)" stroke="url(#blue)" stroke-width="18" stroke-linejoin="round"/>' % g2
    s += '<circle cx="256" cy="256" r="44" fill="url(#blueD)"/><circle cx="256" cy="259" r="38" fill="url(#ink)"/>'
    s += '<path d="M134 196a136 136 0 0 1 244 0" fill="none" stroke="#FFFFFF" stroke-opacity=".28" stroke-width="5" stroke-linecap="round"/>'
    return s


def i_calculadora():
    x, y, w, h, r = 82, 30, 348, 452, 60
    s = rr(x, y + 4, w, h, r, "url(#steelD)") + rr(x, y, w, h - 6, r, "url(#steel)") + rim(x, y, w, h - 6, r, 1, 6)
    s += rr(114, 64, 284, 104, 26, "url(#ink)") + rr(116, 66, 280, 100, 24, "none", 'stroke="#0B1236" stroke-opacity=".5" stroke-width="4"')
    dig = {1: "M24 0V52", 2: "M0 0H24V26H0V52H24", 8: "M0 0H24V52H0ZM0 26H24"}  # visor: 128
    for k, n in enumerate((1, 2, 8)):
        s += '<path d="%s" transform="translate(%d 90)" fill="none" stroke="#5FE9DF" stroke-width="11" stroke-linecap="round" stroke-linejoin="round"/>' % (dig[n], 258 + k * 44)
    for j in range(4):
        for i in range(4):
            if i == 3 and j == 3:
                continue
            kx, ky = 114 + i * 74, 192 + j * 66
            hh = 50 if not (i == 3 and j == 2) else 116
            f = "url(#paper)" if i < 3 else ("url(#violet)" if j < 2 else "url(#blue)")
            if j == 0 and i < 3:
                f = "url(#ink2)"
            s += shadow(kx, ky + 7, 62, hh, 16, .32, "s2") + rr(kx, ky, 62, hh, 16, f) + rim(kx, ky, 62, hh, 16, .7, 4)
    return s


def i_monitor():
    s = '<circle cx="256" cy="262" r="220" fill="url(#steelD)"/><circle cx="256" cy="256" r="220" fill="url(#steel)"/>'
    s += '<circle cx="256" cy="256" r="190" fill="url(#steelD)"/><circle cx="256" cy="259" r="186" fill="url(#ink)"/>'

    def pt(r, a):
        a = math.radians(a)
        return 256 + r * math.sin(a), 262 - r * math.cos(a)

    def arc(r, a0, a1):
        (x0, y0), (x1, y1) = pt(r, a0), pt(r, a1)
        return "M%.1f %.1fA%g %g 0 %d 1 %.1f %.1f" % (x0, y0, r, r, a1 - a0 > 180, x1, y1)
    s += '<path d="%s" fill="none" stroke="#4B5DA8" stroke-opacity=".6" stroke-width="34" stroke-linecap="round"/>' % arc(138, -125, 125)
    s += '<path d="%s" fill="none" stroke="url(#arc)" stroke-width="34" stroke-linecap="round"/>' % arc(138, -125, 58)
    for a in range(-125, 126, 25):
        (x0, y0), (x1, y1) = pt(96, a), pt(108, a)
        s += '<path d="M%.1f %.1fL%.1f %.1f" stroke="#A9B8E2" stroke-width="7" stroke-linecap="round"/>' % (x0, y0, x1, y1)
    s += '<g transform="rotate(58 256 262)"><path d="M244 262L252 146a4 4 0 0 1 8 0L268 262Z" fill="#FFFFFF"/><path d="M256 142a4 4 0 0 1 4 4L268 262H256Z" fill="#C3D0F4"/></g>'
    s += '<circle cx="256" cy="262" r="30" fill="url(#steel)"/><circle cx="256" cy="262" r="13" fill="url(#blue)"/>'
    s += rr(206, 366, 100, 24, 12, "#5FE9DF")
    s += '<circle cx="256" cy="256" r="216" fill="none" stroke="url(#rim)" stroke-width="6"/>'
    return s


def i_tienda():
    s = '<path d="M172 176v-44a84 84 0 0 1 168 0v44" fill="none" stroke="url(#steelD)" stroke-width="26" stroke-linecap="round" transform="translate(0 -8)"/>'
    s += '<path d="M90 138h332c20 0 35 14 37 34l21 254c3 34-22 58-54 58H86c-32 0-57-24-54-58l21-254c2-20 17-34 37-34Z" fill="url(#blue)"/>'
    s += '<path d="M32 420l2-24h444l2 30c3 34-22 58-54 58H86c-32 0-57-24-54-58Z" fill="#1C44B8" opacity=".35"/>'
    s += '<path d="M90 141h332c18 0 32 13 34 31l21 254c3 32-20 55-51 55H86c-31 0-54-23-51-55l21-254c2-18 16-31 34-31Z" fill="none" stroke="url(#rim)" stroke-opacity=".8" stroke-width="6"/>'
    for x in (172, 340):
        s += '<circle cx="%d" cy="186" r="17" fill="#1C44B8"/>' % x
    s += '<path d="M172 186v-54a84 84 0 0 1 168 0v54" fill="none" stroke="url(#steel)" stroke-width="22" stroke-linecap="round"/>'
    a = "M256 226v120M200 302l56 56 56-56"
    s += '<path d="%s" fill="none" stroke="#0B1236" stroke-opacity=".3" stroke-width="36" stroke-linecap="round" stroke-linejoin="round" transform="translate(0 8)" filter="url(#s2)"/>' % a
    s += '<path d="%s" fill="none" stroke="#FFFFFF" stroke-width="36" stroke-linecap="round" stroke-linejoin="round"/>' % a
    s += rr(174, 406, 164, 28, 14, "#7FF0E6")
    return s


def i_discos():
    s = '<path d="M112 92h288c22 0 39 12 46 33l38 167H28l38-167c7-21 24-33 46-33Z" fill="url(#steel)"/>'
    s += '<path d="M112 95h288c20 0 36 11 43 31" fill="none" stroke="#FFFFFF" stroke-width="6" stroke-linecap="round"/>'
    s += '<ellipse cx="256" cy="192" rx="142" ry="70" fill="url(#steelD)"/><ellipse cx="256" cy="188" rx="138" ry="66" fill="url(#paper)"/>'
    s += '<path d="M118 188a138 66 0 0 1 90-62l48 62Z" fill="#62E8E2" opacity=".55"/><path d="M394 188a138 66 0 0 1-90 62l-48-62Z" fill="#8C63FF" opacity=".4"/>'
    s += '<ellipse cx="256" cy="188" rx="40" ry="19" fill="url(#steelD)"/><ellipse cx="256" cy="186" rx="18" ry="8" fill="#F4F7FF"/>'
    s += rr(28, 268, 456, 152, 42, "url(#ink)") + rim(28, 268, 456, 152, 42, .6, 6)
    s += rr(68, 330, 210, 28, 14, "#0B1236") + rr(68, 330, 132, 28, 14, "url(#arc)")
    s += '<circle cx="378" cy="344" r="15" fill="#4DA3FF"/><circle cx="430" cy="344" r="15" fill="#5FE9DF"/>'
    return s


def i_generic():
    x, y, w, h, r = 36, 62, 440, 388, 56
    s = rr(x, y + 5, w, h, r, "url(#steelD)") + rr(x, y, w, h, r, "url(#paper)")
    s += '<path d="M36 150v-32c0-33 23-56 56-56h328c33 0 56 23 56 56v32Z" fill="url(#blue)"/>' + rim(x, y, w, h, r, .8, 6)
    for cx in (92, 130, 168):
        s += '<circle cx="%d" cy="107" r="12" fill="#FFFFFF" opacity=".9"/>' % cx
    s += rr(72, 184, 122, 228, 24, "url(#paper2)") + rr(92, 208, 82, 14, 7, "#5A7BEA")
    for yy in (242, 276, 310):
        s += rr(92, yy, 66, 14, 7, "#94A6D8")
    s += rr(218, 184, 222, 128, 24, "url(#violet)") + '<circle cx="280" cy="248" r="30" fill="#FFFFFF" opacity=".9"/>'
    s += rr(328, 226, 84, 14, 7, "#FFFFFF", 'opacity=".9"') + rr(328, 256, 56, 14, 7, "#FFFFFF", 'opacity=".6"')
    s += rr(218, 334, 102, 78, 22, "url(#turq)") + rr(338, 334, 102, 78, 22, "url(#blue)")
    return s


def i_documento():
    s = shadow(104, 180, 304, 302, 40, .3, "s2")
    s += '<path d="M138 30h166l114 114v294c0 26-18 44-44 44H138c-26 0-44-18-44-44V74c0-26 18-44 44-44Z" fill="url(#paper)" stroke="#8FA0D0" stroke-opacity=".55" stroke-width="4"/>'
    s += '<path d="M304 30v76c0 24 14 38 38 38h76Z" fill="url(#paper2)"/>'
    s += rr(144, 196, 150, 20, 10, "url(#blue)")
    for y, w in ((248, 224), (296, 224), (344, 176), (392, 110)):
        s += rr(144, y, w, 18, 9, "#AFBEE8")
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
