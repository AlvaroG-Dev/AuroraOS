#!/usr/bin/env python3
"""Iconos de las apps de Aurora.

Reglas: cada icono es un OBJETO sobre fondo transparente, sin baldosa, con aspecto
de herramienta: esquinas firmes (radio 12-26 sobre 512, nunca capsulas), caras
planas separadas por un corte de luz neto, cantos finos y detalle tecnico. Nada de
formas hinchadas, tonos pastel ni trazos gordos de punta redonda. Materiales:
grafito azulado, aluminio, papel frio; un azul profundo como color principal y el
turquesa solo como senal. El mismo dibujo vale para el modo oscuro y el claro.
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
    lg("paper", "#F7F9FD", "#D3DAE8"), lg("paper2", "#C3CCDE", "#98A4BE"),
    lg("ink", "#2B3450", "#0E1326"), lg("ink2", "#46516F", "#272F49"), lg("ink3", "#1A2036", "#090D1B"),
    lg("blue", "#3D8BFF", "#1550C8"), lg("blueL", "#6FB0FF", "#2C74EA"), lg("blueD", "#1B4FB4", "#0C2C74"),
    lg("turq", "#35D6D9", "#0A8BA3"), lg("alu", "#EEF1F7", "#A3AEC6"), lg("aluD", "#8E9AB6", "#525E7E"),
    lg("bar", "#35D6D9", "#3D8BFF", d="h"), lg("sky", "#0B1640", "#1F4FB0", "#58B4E8"),
    lg("edge", "#FFFFFF", "#FFFFFF00"),
    '<filter id="s" x="-20%" y="-20%" width="140%" height="150%"><feGaussianBlur stdDeviation="7"/></filter>',
])


def rr(x, y, w, h, r, fill, extra=""):
    return '<rect x="%g" y="%g" width="%g" height="%g" rx="%g" fill="%s" %s/>' % (x, y, w, h, r, fill, extra)


def path(d, fill="none", extra=""):
    return '<path d="%s" fill="%s" %s/>' % (d, fill, extra)


def edge(x, y, w, h, r, o=.8, k=4):
    """Canto fino iluminado por arriba."""
    return rr(x + k / 2, y + k / 2, w - k, h - k, max(r - k / 2, 0), "none",
              'stroke="url(#edge)" stroke-width="%g" stroke-opacity="%g"' % (k, o))


def shadow(x, y, w, h, r, o=.45):
    return rr(x, y, w, h, r, "#050A1C", 'opacity="%g" filter="url(#s)"' % o)


_n = [0]


def clip(shape, body):
    _n[0] += 1
    return '<clipPath id="k%d">%s</clipPath><g clip-path="url(#k%d)">%s</g>' % (_n[0], shape, _n[0], body)


def cut(x, y, w, h, r, o=.10):
    """Corte de luz diagonal y neto sobre una cara."""
    return clip(rr(x, y, w, h, r, "#000"),
                path("M%g %gH%gL%g %gH%gZ" % (x, y, x + w * .72, x + w * .34, y + h, x), "#FFFFFF", 'opacity="%g"' % o))


def gear(cx, cy, ro, ri, n, top=.40, bot=.56):
    """Rueda dentada mecanizada: dientes trapezoidales y fondo en arco."""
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
    s = ""
    for x, y, c in ((44, 44, "blue"), (264, 44, "ink"), (44, 264, "ink"), (264, 264, "alu")):
        s += rr(x, y, 204, 204, 24, "url(#%s)" % c) + cut(x, y, 204, 204, 24, .12 if c != "alu" else .35)
        s += edge(x, y, 204, 204, 24, .75)
    s += rr(92, 96, 108, 100, 8, "#FFFFFF") + rr(92, 96, 108, 26, 0, "#9CC6FF") + rr(106, 140, 48, 8, 0, "#1550C8") + rr(106, 160, 72, 8, 0, "#8FA6CF")
    for k, (h, c) in enumerate(((42, "#3D8BFF"), (70, "#3D8BFF"), (104, "#35D6D9"))):
        s += rr(94 + k * 38, 418 - h, 26, h, 3, c)
    s += path("M314 176l34-44 30 26 40-58", "none", 'stroke="#35D6D9" stroke-width="13" stroke-linejoin="miter"')
    s += path("M312 196h108", "none", 'stroke="#7C89AB" stroke-width="7"')
    for j in range(3):
        for i in range(3):
            s += rr(316 + i * 37, 316 + j * 37, 26, 26, 4, "#1550C8" if (i, j) == (2, 0) else "#39445F")
    return s


def i_archivos():
    s = path("M34 108a16 16 0 0 1 16-16h136l40 42h236a16 16 0 0 1 16 16v240H34Z", "url(#blueD)")
    s += path("M36 110a16 16 0 0 1 14-16h135l40 42h237a16 16 0 0 1 14 14", "none", 'stroke="#6FA4F5" stroke-width="4"')
    s += rr(74, 152, 364, 200, 6, "url(#paper2)") + rr(62, 172, 388, 200, 6, "url(#paper)")
    s += rr(86, 188, 96, 8, 0, "#6C7CA0")
    s += shadow(30, 200, 452, 190, 10, .55)
    f = "M26 212h460v200a18 18 0 0 1-18 18H44a18 18 0 0 1-18-18Z"
    s += path(f, "url(#blue)") + clip(path(f, "#000"), path("M26 212H354L190 430H26Z", "#FFFFFF", 'opacity=".11"') + rr(26, 404, 460, 26, 0, "#0C2C74", 'opacity=".45"'))
    s += path("M26 214.5h460", "none", 'stroke="#B9D7FF" stroke-width="5"')
    s += rr(374, 352, 76, 30, 4, "#0C2C74", 'opacity=".55"') + rr(384, 363, 56, 8, 0, "#9CC6FF")
    return s


def i_terminal():
    x, y, w, h, r = 28, 62, 456, 388, 24
    s = rr(x, y, w, h, r, "url(#ink3)")
    s += path("M28 126v-40a24 24 0 0 1 24-24h408a24 24 0 0 1 24 24v40Z", "url(#ink2)")
    s += cut(x, y, w, h, r, .055) + rr(28, 126, 456, 4, 0, "#050A1C")
    for k, c in enumerate(("#FF6A3D", "#4DA3FF", "#3EE89B")):
        s += '<circle cx="%d" cy="95" r="10" fill="%s"/>' % (66 + k * 34, c)
    s += path("M78 186l62 50-62 50", "none", 'stroke="#35D6D9" stroke-width="24" stroke-linejoin="miter"')
    s += rr(166, 268, 92, 20, 0, "#F2F5FB")
    for bx, by, bw, c in ((78, 338, 118, "#3D8BFF"), (208, 338, 64, "#7C89AB"), (284, 338, 92, "#7C89AB"),
                          (78, 372, 56, "#7C89AB"), (146, 372, 166, "#4A5676"), (78, 406, 204, "#4A5676")):
        s += rr(bx, by, bw, 12, 0, c)
    s += rr(x + 2, y + 2, w - 4, h - 4, r - 2, "none", 'stroke="#8693B8" stroke-opacity=".65" stroke-width="4"') + edge(x, y, w, h, r, .6)
    return s


def i_notas():
    s = rr(76, 44, 332, 430, 18, "url(#ink3)")                            # contratapa
    s += rr(92, 50, 318, 412, 8, "url(#paper2)") + rr(88, 46, 318, 410, 8, "url(#paper)")
    s += path("M70 56a18 18 0 0 1 18-18h42v440H88a18 18 0 0 1-18-18Z", "url(#blue)")   # lomo
    s += rr(126, 38, 4, 440, 0, "#0C2C74") + path("M72.500 56a16 16 0 0 1 16-15.500h40", "none", 'stroke="#B9D7FF" stroke-width="4"')
    for yy in (92, 168, 244, 320, 396):
        s += rr(84, yy, 30, 14, 2, "#0C2C74")
    s += rr(160, 92, 148, 18, 0, "#1F2A48")
    for yy in range(146, 430, 36):
        s += rr(160, yy, 218, 4, 0, "#A9B5CC")
    for yy, w in ((134, 196), (170, 172), (206, 130)):
        s += rr(160, yy, w, 8, 0, "#55648A")
    # portaminas metalico
    s += '<g transform="translate(330 300) rotate(38)">'
    s += path("M-20-196H32V120L6 180Z", "#050A1C", 'opacity=".45" filter="url(#s)"')
    s += rr(-12, -232, 24, 34, 3, "url(#aluD)") + rr(-22, -200, 44, 308, 4, "#1A2340")
    s += rr(-22, -200, 15, 308, 0, "#4A587F") + rr(8, -200, 14, 308, 0, "#0C1124")
    s += rr(-22, -168, 44, 12, 0, "#35D6D9") + rr(-22, 40, 44, 68, 0, "#AEB9D0") + rr(8, 40, 14, 68, 0, "#717E9E") + rr(-22, 40, 15, 68, 0, "#E8ECF5")
    for yy in (52, 66, 80, 94):
        s += rr(-22, yy, 44, 5, 0, "#525E7E")
    s += path("M-22 108H22L5 166H-5Z", "#C7D0E2") + path("M8 108H22L5 166H1Z", "#7F8CAB") + rr(-3, 166, 6, 20, 0, "#1A2340")
    return s + "</g>"


def i_imagenes():
    s = '<g transform="rotate(7 256 256)">' + rr(70, 78, 372, 356, 8, "url(#aluD)") + edge(70, 78, 372, 356, 8, .5) + "</g>"
    s += shadow(44, 92, 424, 350, 10, .5) + rr(40, 78, 432, 356, 10, "url(#paper)") + edge(40, 78, 432, 356, 10, 1)
    b = rr(62, 100, 388, 282, 0, "url(#sky)") + '<circle cx="346" cy="176" r="30" fill="#F7F9FD"/>'
    b += path("M62 330L176 190L262 300V382H62Z", "#16306E") + path("M176 190L262 300V382H204Z", "#0E1F4C")   # montes: cara de luz y de sombra
    b += path("M176 190L142 232L164 244L180 228L200 246L212 236Z", "#E6EEFB")
    b += path("M210 382L330 232L450 356V382Z", "#2C63C4") + path("M330 232L450 356V382H348Z", "#173A85")
    b += path("M330 232L300 270L322 282L338 266L356 284L368 272Z", "#F7F9FD")
    b += path("M62 352L150 336L268 360L450 340V382H62Z", "#0A8BA3") + path("M62 368L210 356L450 370V382H62Z", "#35D6D9")
    s += clip(rr(62, 100, 388, 282, 2, "#000"), b) + rr(62, 100, 388, 282, 2, "none", 'stroke="#0E1326" stroke-opacity=".45" stroke-width="4"')
    s += rr(62, 402, 84, 10, 0, "#6C7CA0") + rr(394, 402, 56, 10, 0, "#A9B5CC")
    return s


def i_configuracion():
    g = gear(256, 256, 232, 186, 12)
    s = path(g, "url(#aluD)", 'transform="translate(0 6)"') + path(g, "url(#alu)")
    s += clip(path(g, "#000"), path("M0 0H330L170 512H0Z", "#FFFFFF", 'opacity=".28"'))
    s += path(g, "none", 'stroke="url(#edge)" stroke-width="4"')
    s += '<circle cx="256" cy="256" r="152" fill="#39445F"/><circle cx="256" cy="259" r="148" fill="url(#ink)"/>'
    s += '<circle cx="256" cy="256" r="122" fill="none" stroke="#55648A" stroke-width="3"/>'
    for k in range(6):                                                  # radios mecanizados
        s += '<g transform="rotate(%d 256 256)">' % (k * 60) + path("M244 110H268L274 200H238Z", "url(#alu)") + path("M256 110H268L274 200H256Z", "#7F8CAB") + "</g>"
    s += '<circle cx="256" cy="256" r="76" fill="url(#alu)"/><circle cx="256" cy="256" r="62" fill="url(#blue)"/>'
    s += clip('<circle cx="256" cy="256" r="62"/>', path("M180 180H290L230 330H180Z", "#FFFFFF", 'opacity=".16"'))
    s += '<circle cx="256" cy="256" r="26" fill="#0C2C74"/><circle cx="256" cy="259" r="22" fill="url(#ink3)"/>'
    return s


def i_calculadora():
    x, y, w, h, r = 84, 26, 344, 460, 22
    s = rr(x, y + 5, w, h, r, "#090D1B") + rr(x, y, w, h - 4, r, "url(#ink2)") + cut(x, y, w, h - 4, r, .06) + edge(x, y, w, h - 4, r, .8)
    s += rr(108, 52, 296, 104, 8, "#090D1B") + rr(112, 56, 288, 96, 5, "url(#paper)") + path("M112 56H300L236 152H112Z", "#FFFFFF", 'opacity=".5"')
    dig = {1: "M26 0V54", 2: "M0 0H26V27H0V54H26", 8: "M0 0H26V54H0ZM0 27H26"}   # visor: 128
    for k, n in enumerate((1, 2, 8)):
        s += path(dig[n], "none", 'transform="translate(%d 77)" stroke="#141B33" stroke-width="9" stroke-linecap="square"' % (262 + k * 44))
    for j in range(4):
        for i in range(4):
            if i == 3 and j == 3:
                continue
            kx, ky = 108 + i * 76, 180 + j * 72
            hh = 130 if i == 3 and j == 2 else 58
            f = "url(#blue)" if i == 3 and j == 2 else "url(#aluD)" if j == 0 or i == 3 else "url(#alu)"
            s += rr(kx, ky + 5, 68, hh, 7, "#090D1B") + rr(kx, ky, 68, hh, 7, f) + edge(kx, ky, 68, hh, 7, .8, 3)
    s += rr(368 - 8 + 0, 377, 36, 7, 0, "#FFFFFF") + rr(360, 393, 36, 7, 0, "#FFFFFF")
    return s


def i_monitor():
    s = '<circle cx="256" cy="260" r="228" fill="url(#aluD)"/><circle cx="256" cy="255" r="228" fill="url(#alu)"/>'
    s += clip('<circle cx="256" cy="255" r="228"/>', path("M0 0H330L170 512H0Z", "#FFFFFF", 'opacity=".3"'))
    s += '<circle cx="256" cy="256" r="204" fill="#39445F"/><circle cx="256" cy="258" r="200" fill="url(#ink3)"/>'

    def pt(r, a):
        a = math.radians(a)
        return 256 + r * math.sin(a), 262 - r * math.cos(a)

    def arc(r, a0, a1, w, c):
        (x0, y0), (x1, y1) = pt(r, a0), pt(r, a1)
        return path("M%.1f %.1fA%g %g 0 %d 1 %.1f %.1f" % (x0, y0, r, r, a1 - a0 > 180, x1, y1), "none", 'stroke="%s" stroke-width="%d"' % (c, w))
    s += arc(168, -125, 125, 16, "#2B3450") + arc(168, -125, 44, 16, "url(#bar)") + arc(168, 92, 125, 16, "#FF6A3D")
    for k in range(21):
        a = -125 + k * 12.5
        big = k % 4 == 0
        (x0, y0), (x1, y1) = pt(120 if big else 134, a), pt(150, a)
        s += path("M%.1f %.1fL%.1f %.1f" % (x0, y0, x1, y1), "none", 'stroke="%s" stroke-width="%d"' % ("#F2F5FB" if big else "#7C89AB", 9 if big else 4))
    s += '<g transform="rotate(44 256 262)">' + path("M245 300L253 122H256V300Z", "#FFFFFF") + path("M256 122H259L267 300H256Z", "#AEB9D0") + "</g>"
    s += '<circle cx="256" cy="262" r="30" fill="url(#aluD)"/><circle cx="256" cy="260" r="24" fill="url(#ink2)"/>'
    s += rr(204, 358, 104, 44, 4, "#050A1C") + rr(206, 360, 100, 40, 3, "none", 'stroke="#46516F" stroke-width="3"')
    for k in range(5):
        s += rr(216 + k * 17, 370, 11, 20, 0, "#35D6D9" if k < 3 else "#2B3450")
    return s


def i_tienda():
    s = path("M170 190V104a20 20 0 0 1 20-20H322a20 20 0 0 1 20 20V190", "none", 'stroke="url(#aluD)" stroke-width="20" transform="translate(0 -28)"')
    f = "M70 138H442L474 452a24 24 0 0 1-24 26H62a24 24 0 0 1-24-26Z"
    s += path(f, "url(#blue)") + clip(path(f, "#000"),
        path("M70 138H342L196 478H30Z", "#FFFFFF", 'opacity=".11"') + path("M442 138L474 478H512V138Z M442 138L404 478H480Z", "#0C2C74", 'opacity=".42"'))
    s += path("M71 140.500H441", "none", 'stroke="#B9D7FF" stroke-width="5"')
    for x in (170, 342):
        s += rr(x - 17, 170, 34, 34, 5, "#0C2C74")
    s += path("M170 190V88a20 20 0 0 1 20-20H322a20 20 0 0 1 20 20V190", "none", 'stroke="url(#alu)" stroke-width="18"')
    a = "M238 240H274V326H318L256 392L194 326H238Z"
    s += path(a, "#050A1C", 'opacity=".4" filter="url(#s)" transform="translate(0 7)"') + path(a, "#FFFFFF") + path("M256 240H274V326H318L256 392Z", "#D3DAE8")
    s += rr(184, 418, 144, 16, 0, "#35D6D9")
    return s


def i_discos():
    s = path("M104 84H408L484 282H28Z", "url(#alu)") + path("M104 84H300L214 282H28Z", "#FFFFFF", 'opacity=".3"')
    s += path("M105 86H407", "none", 'stroke="#FFFFFF" stroke-width="4"')
    s += path("M136 110H376L424 252H88Z", "#39445F") + path("M139 114H373L419 249H93Z", "url(#ink3)")
    s += '<ellipse cx="252" cy="184" rx="122" ry="56" fill="url(#aluD)"/><ellipse cx="252" cy="181" rx="122" ry="56" fill="url(#alu)"/>'
    s += path("M252 181L146 153A122 56 0 0 1 200 130Z", "#FFFFFF", 'opacity=".8"') + path("M252 181L358 209A122 56 0 0 1 304 232Z", "#717E9E", 'opacity=".7"')
    s += '<ellipse cx="252" cy="181" rx="36" ry="17" fill="#525E7E"/><ellipse cx="252" cy="179" rx="18" ry="8" fill="#EEF1F7"/>'
    s += path("M396 232L372 214L282 186L286 180L384 200L412 224Z", "#F2F5FB") + path("M396 232L372 214L282 186L380 206L412 224Z", "#8E9AB6")
    s += path("M28 282H484V398a18 18 0 0 1-18 18H46a18 18 0 0 1-18-18Z", "url(#ink2)") + path("M28 284H484", "none", 'stroke="#8693B8" stroke-width="4"')
    s += clip(rr(28, 282, 456, 134, 10, "#000"), path("M28 282H330L270 416H28Z", "#FFFFFF", 'opacity=".06"'))
    s += rr(62, 330, 236, 22, 2, "#090D1B") + rr(62, 330, 150, 22, 2, "url(#bar)")
    for k in range(6):
        s += rr(62 + k * 24, 372, 14, 8, 0, "#55648A")
    for k, c in enumerate(("#3D8BFF", "#35D6D9")):
        s += rr(392 + k * 32, 330, 20, 22, 2, c)
    return s


def i_generic():
    x, y, w, h, r = 32, 58, 448, 396, 24
    s = rr(x, y + 5, w, h, r, "#525E7E") + rr(x, y, w, h, r, "url(#paper)")
    s += path("M32 124V82a24 24 0 0 1 24-24H456a24 24 0 0 1 24 24v42Z", "url(#ink2)") + edge(x, y, w, h, r, .8)
    for k in range(3):
        s += rr(60 + k * 30, 83, 17, 17, 3, "#AEB9D0")
    s += rr(56, 148, 116, 282, 5, "url(#ink)") + rr(74, 168, 80, 12, 0, "#3D8BFF")
    for yy in (200, 226, 252, 278):
        s += rr(74, yy, 58, 8, 0, "#7C89AB")
    s += rr(192, 148, 264, 150, 5, "url(#blue)") + cut(192, 148, 264, 150, 5, .14)
    s += path("M214 272l58-66 42 34 68-60 52 44", "none", 'stroke="#FFFFFF" stroke-width="12"')
    s += rr(192, 318, 122, 112, 5, "url(#turq)") + rr(334, 318, 122, 112, 5, "url(#aluD)")
    return s


def i_documento():
    f = "M96 30H300L416 146V466a16 16 0 0 1-16 16H112a16 16 0 0 1-16-16V46a16 16 0 0 1 16-16Z"
    f = f.replace("M96 30H300", "M112 30H300")
    s = path(f, "url(#paper)", 'stroke="#6C7CA0" stroke-opacity=".7" stroke-width="4"') + path("M300 30V146H416Z", "url(#paper2)")
    s += rr(132, 92, 84, 64, 3, "url(#blue)") + rr(132, 190, 168, 14, 0, "#1F2A48")
    for y, w in ((236, 248), (270, 248), (304, 212), (354, 248), (388, 248), (422, 130)):
        s += rr(132, y, w, 9, 0, "#8794B3")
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
