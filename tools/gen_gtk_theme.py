#!/usr/bin/env python3
"""Tema GTK de Aurora: recolorea a verde aurora (sin degradados) y genera la
variante clara. Se puede ejecutar varias veces (es idempotente).

Entrada/salida: precompiled/usr/share/themes/Aurora{,-light}/ y
precompiled/usr/share/aurora/xdg/gtk-4.0/gtk-light.css
Paleta: kernel/gfx/theme.c (k_dark / k_light) y theme.h (acento)."""
import os, re, shutil

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
TH = os.path.join(ROOT, "precompiled/usr/share/themes")
XDG = os.path.join(ROOT, "precompiled/usr/share/aurora/xdg")

ACCENT_MAP = {  # azul macOS -> verde aurora
    "#0A84FF": "#3EE89B", "#409CFF": "#6BF083", "#0A6FDB": "#2DB878",
    "#5AAAFF": "#6BF083", "#1A8FFF": "#3EE89B", "#0A5CB8": "#2DB878",
    "#0A4F99": "#1C6B4A",
}
ON_ACCENT = "#04261A"
ACCENT_CTX = re.compile(r"suggested-action|button\.default|:checked|row:selected|"
                        r"\.view:selected|iconview:selected|menuitem:hover|"
                        r"modelbutton:hover|modelbutton:focus|calendar:selected|"
                        r"treeview\.view:selected")


def read(p):
    with open(p, encoding="utf-8") as f:
        return f.read()


def write(p, s):
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "w", encoding="utf-8") as f:
        f.write(s)


def ink(h):
    """Gris neutro oscuro -> tinta azulada de la paleta oscura (theme.c)."""
    r, g, b = (int(h[i:i + 2], 16) for i in (1, 3, 5))
    if not 0x12 <= max(r, g, b) <= 0x62 or max(r, g, b) - min(r, g, b) > 5:
        return h
    m = (r + g + b) // 3
    return "#%02X%02X%02X" % (round(m * .78), round(m * .92), round(m * 1.1 + 11))


def flatten_gradients(s):
    return re.sub(r"linear-gradient\(to bottom, (#[0-9A-Fa-f]{6}), (#[0-9A-Fa-f]{6})\)",
                  r"linear-gradient(to bottom, \2, \2)", s)


def recolor_rules(s, fn):
    """Aplica fn(selector, cuerpo) a cada regla `selector { cuerpo }`."""
    return re.sub(r"([^{}]+)\{([^{}]*)\}",
                  lambda m: m.group(1) + "{" + fn(m.group(1), m.group(2)) + "}", s)


BACKDROP = """
/* (selectores repetidos: mas especificidad que los de Adwaita) */
window *:selected:selected:backdrop:backdrop {
  background-color: #2DB878;
  color: #04261A;
}
/* ---- Ventana sin foco: la seleccion conserva el verde (Adwaita usa su azul) ---- */
row:selected:backdrop, treeview.view:selected:backdrop, iconview:selected:backdrop,
list row:selected:backdrop, .view:selected:backdrop, check:checked:backdrop,
radio:checked:backdrop, switch:checked:backdrop, calendar:selected:backdrop {
  background-color: #2DB878;
  color: #04261A;
}
button.suggested-action:backdrop, button.default:backdrop {
  background-image: linear-gradient(to bottom, #2DB878, #2DB878);
  background-color: #2DB878;
  color: #04261A;
}
"""

# GTK3: superficies que Adwaita pinta con sus grises fijos (vista de texto, pestanas,
# controles desactivados y todo lo de una ventana sin foco) -> paleta de Aurora.
SURFACES3 = """
/* ---- Superficies con gris fijo en Adwaita ---- */
.background:backdrop, window:backdrop, dialog:backdrop,
notebook > stack:not(:only-child), notebook > stack:not(:only-child):backdrop {
  background-color: @aurora_win;
}
headerbar:backdrop, .titlebar:not(headerbar):backdrop, toolbar:backdrop, actionbar:backdrop,
menubar:backdrop, notebook > header:backdrop, treeview.view header button:backdrop {
  background-image: none;
  background-color: @aurora_titlebar;
}
textview text, textview text:backdrop, .view text, .view text:backdrop, textview border, textview border:backdrop,
.view:not(:selected), .view:not(:selected):backdrop,
list:backdrop, treeview.view:not(:selected):backdrop, iconview:not(:selected):backdrop,
entry:backdrop, spinbutton:not(.vertical), spinbutton:not(.vertical):backdrop {
  background-image: none;
  background-color: @aurora_field;
}
entry:disabled, entry:disabled:backdrop, spinbutton:disabled:not(.vertical),
spinbutton:disabled:not(.vertical):backdrop, textview text:disabled {
  background-image: none;
  background-color: @insensitive_base_color;
}
button:not(.flat):not(.suggested-action):not(.default):not(.destructive-action):backdrop {
  background-image: none;
  background-color: @aurora_raised;
}
button:disabled, button:disabled:checked, button:disabled:backdrop, switch:disabled, switch:disabled slider,
scale:disabled slider, scale:disabled trough {
  background-image: none;
  background-color: @insensitive_bg_color;
}
headerbar button:not(.suggested-action):backdrop, toolbar button:backdrop,
spinbutton:not(.vertical) button, spinbutton:not(.vertical) button:disabled,
spinbutton:not(.vertical) button:backdrop {
  background-image: none;
  background-color: transparent;
}
stackswitcher button:checked, headerbar stackswitcher button:checked {
  background-image: none;
  background-color: @aurora_raised_hover;
}
notebook > header > tabs > tab:checked { background-color: @aurora_raised_hover; }
notebook > header.top > tabs > tab:checked { box-shadow: inset 0 -3px @aurora_accent; }
notebook > header.bottom > tabs > tab:checked { box-shadow: inset 0 3px @aurora_accent; }
notebook > header.left > tabs > tab:checked { box-shadow: inset -3px 0 @aurora_accent; }
notebook > header.right > tabs > tab:checked { box-shadow: inset 3px 0 @aurora_accent; }
levelbar block.filled, levelbar block.filled:backdrop { background-color: @aurora_accent; border-color: @aurora_accent; }
levelbar trough, levelbar trough:backdrop { background-color: @aurora_field; }
check:checked, radio:checked, check:indeterminate, radio:indeterminate,
check:checked:backdrop, radio:checked:backdrop, check:indeterminate:backdrop, radio:indeterminate:backdrop,
check.view:checked:not(:selected), radio.view:checked:not(:selected),
check.view:checked:not(:selected):backdrop, radio.view:checked:not(:selected):backdrop {
  background-image: none;
  background-color: @aurora_accent;
  border-color: transparent;
  color: #04261A;
}
check:checked:disabled, radio:checked:disabled, check:indeterminate:disabled, radio:indeterminate:disabled,
check:checked:disabled:backdrop, radio:checked:disabled:backdrop,
check:indeterminate:disabled:backdrop, radio:indeterminate:disabled:backdrop {
  background-image: none;
  background-color: #2DB878;
}
check:backdrop:not(:checked):not(:indeterminate), radio:backdrop:not(:checked):not(:indeterminate),
switch:backdrop:not(:checked),
scale:not(.marks-before):not(.marks-after) slider:backdrop {
  background-image: none;
  background-color: @aurora_raised;
}
scale trough:backdrop, progressbar trough:backdrop { background-color: @aurora_raised; }
switch:backdrop slider { background-image: none; background-color: @aurora_text; opacity: 0.6; }
selection:backdrop, entry selection:backdrop, .view text selection:backdrop { color: @aurora_text; }
/* GtkMenuButton lleva la clase .popup: no es un menu, no lleva su sombra. */
button.popup { box-shadow: none; }
headerbar button.popup:not(:hover):not(:checked):not(:backdrop) { background-color: transparent; border-color: transparent; }
scale highlight:backdrop { background-color: @aurora_accent; }
"""


def dark(s):
    if "mas especificidad que los de Adwaita" not in s and "@define-color aurora_accent " in s:
        s = s.rstrip("\n") + "\n" + BACKDROP
    for a, b in ACCENT_MAP.items():
        s = s.replace(a, b).replace(a.lower(), b)
    s = flatten_gradients(s)
    s = re.sub(r"#[0-9A-Fa-f]{6}\b", lambda m: ink(m.group(0)), s)

    def on_accent(sel, body):
        if ACCENT_CTX.search(sel) and not sel.strip().startswith("@"):
            body = body.replace("color: #FFFFFF", "color: " + ON_ACCENT)
        return body
    s = recolor_rules(s, on_accent)
    s = s.replace("@define-color theme_selected_fg_color #FFFFFF;",
                  "@define-color theme_selected_fg_color " + ON_ACCENT + ";")
    s = s.replace("@define-color theme_unfocused_selected_fg_color #FFFFFF;",
                  "@define-color theme_unfocused_selected_fg_color " + ON_ACCENT + ";")
    s = s.replace("@define-color accent_fg_color #FFFFFF;",
                  "@define-color accent_fg_color " + ON_ACCENT + ";")
    return s


GTK3_LIGHT_DEFS = {
    "aurora_win": "#F5F7FF", "aurora_titlebar": "#E6EBFA", "aurora_card": "#FFFFFF",
    "aurora_field": "#FFFFFF", "aurora_raised": "#E8ECFA", "aurora_raised_hover": "#DCE2F4",
    "aurora_line": "rgba(0, 0, 0, 0.14)", "aurora_text": "#151B33",
    "aurora_text_2": "rgba(21, 27, 51, 0.80)", "aurora_text_3": "rgba(21, 27, 51, 0.60)",
    "aurora_accent_hover": "#1C8A5C",
    "theme_tooltip_bg_color": "#2E2E2E", "theme_tooltip_fg_color": "#FFFFFF",
    "theme_unfocused_selected_bg_color": "#2DB878",
    "insensitive_bg_color": "#E8ECFA", "insensitive_fg_color": "rgba(21, 27, 51, 0.35)",
    "insensitive_base_color": "#F1F4FD", "insensitive_base_fg_color": "rgba(21, 27, 51, 0.35)",
    "borders": "rgba(0, 0, 0, 0.14)", "unfocused_borders": "rgba(0, 0, 0, 0.10)",
}
LIGHT_LITERALS = {  # grises oscuros de los widgets -> claros
    ink("#3A3A3A"): "#C7CFE6", ink("#242424"): "#E8ECFA", ink("#2A2A2C"): "#FFFFFF",
    ink("#48484A"): "#FFFFFF", ink("#3A3A3C"): "#FFFFFF", ink("#545456"): "#EEF2FD",
    ink("#444446"): "#EEF2FD", ink("#303032"): "#DFE5F6",
    ink("#262628"): "#E8ECFA",
}


def wa(m):  # rgba(255,255,255,a) -> negro translucido
    a = float(m.group(1))
    return "rgba(0, 0, 0, %.2f)" % (a * 0.55)


def light_body(sel, body):
    if sel.strip().startswith("tooltip"):
        return body  # el tooltip sigue oscuro
    body = re.sub(r"rgba\(255, 255, 255, ([0-9.]+)\)", wa, body)
    body = re.sub(r"rgba\(0, 0, 0, 0\.(35|40|45)\)", "rgba(0, 0, 0, 0.16)", body)
    for a, b in LIGHT_LITERALS.items():
        body = body.replace(a, b)
    if "selection" in sel and "color: #FFFFFF" in body:
        body = body.replace("color: #FFFFFF", "color: " + ON_ACCENT)
    return body


def light3(s):
    s = s.replace("theme/Adwaita/gtk-dark.css", "theme/Adwaita/gtk.css")
    s = s.replace("Tema GTK3 de Aurora.", "Tema GTK3 de Aurora (claro).")
    for name, val in GTK3_LIGHT_DEFS.items():
        s = re.sub(r"(@define-color %s )[^;]+;" % name, r"\g<1>%s;" % val, s)
    s = recolor_rules(s, light_body)
    return s


GTK4_LIGHT_DEFS = {
    "window_bg_color": "#F5F7FF", "window_fg_color": "#151B33",
    "view_bg_color": "#FFFFFF", "view_fg_color": "#151B33",
    "headerbar_bg_color": "#E6EBFA", "headerbar_fg_color": "#151B33",
    "headerbar_border_color": "rgba(0, 0, 0, 0.14)", "headerbar_backdrop_color": "#EEF2FD",
    "headerbar_shade_color": "rgba(0, 0, 0, 0.14)",
    "card_bg_color": "#FFFFFF", "card_fg_color": "#151B33", "card_shade_color": "rgba(0, 0, 0, 0.10)",
    "dialog_bg_color": "#F5F7FF", "dialog_fg_color": "#151B33",
    "popover_bg_color": "#FFFFFF", "popover_fg_color": "#151B33",
    "popover_shade_color": "rgba(0, 0, 0, 0.10)",
    "sidebar_bg_color": "#EDF1FD", "sidebar_fg_color": "#151B33",
    "sidebar_backdrop_color": "#F1F4FE", "sidebar_shade_color": "rgba(0, 0, 0, 0.10)",
    "secondary_sidebar_bg_color": "#F1F4FE", "secondary_sidebar_fg_color": "#151B33",
    "thumbnail_bg_color": "#E8ECFA", "thumbnail_fg_color": "#151B33",
    "accent_color": "#1C8A5C",
}


def light4(s):
    for name, val in GTK4_LIGHT_DEFS.items():
        s = re.sub(r"(@define-color %s )[^;]+;" % name, r"\g<1>%s;" % val, s)
    s = recolor_rules(s, light_body)
    return s


def main():
    # GTK3
    p3 = os.path.join(TH, "Aurora/gtk-3.0/gtk.css")
    d3 = dark(read(p3))
    if "Superficies con gris fijo" in d3:  # se rehace entero: es el final del fichero
        d3 = d3[:d3.index("\n/* ---- Superficies con gris fijo")].rstrip("\n") + "\n"
    d3 += SURFACES3
    write(p3, d3)
    write(os.path.join(TH, "Aurora-light/gtk-3.0/gtk.css"), light3(d3))
    # GTK4
    p4 = os.path.join(TH, "Aurora/gtk-4.0/aurora.css")
    d4 = dark(read(p4))
    write(p4, d4)
    write(os.path.join(TH, "Aurora-light/gtk-4.0/aurora.css"), light4(d4))
    write(os.path.join(TH, "Aurora-light/gtk-4.0/gtk.css"),
          '/* Tema GTK4 de Aurora (claro). */\n'
          '@import url("resource:///org/gtk/libgtk/theme/Default/Default-light.css");\n'
          '@import url("file:///usr/share/themes/Aurora-light/gtk-4.0/aurora.css");\n')
    idx = read(os.path.join(TH, "Aurora/index.theme"))
    write(os.path.join(TH, "Aurora-light/index.theme"),
          idx.replace("Name=Aurora", "Name=Aurora-light").replace("GtkTheme=Aurora", "GtkTheme=Aurora-light"))
    # libadwaita lee $XDG_CONFIG_HOME/gtk-4.0/gtk.css: una por modo
    write(os.path.join(XDG, "gtk-4.0/gtk-light.css"),
          '/* Apps libadwaita en modo claro. */\n'
          '@import url("file:///usr/share/themes/Aurora-light/gtk-4.0/aurora.css");\n')
    print("OK: Aurora (oscuro) y Aurora-light")


main()
