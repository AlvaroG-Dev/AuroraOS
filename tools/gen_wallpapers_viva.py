#!/usr/bin/env python3
"""Fondos por defecto de AuroraOS: aurora-viva (oscuro) y aurora-amanecer (claro).

La misma composicion de ondas amplias de Sereno/Claro, sin estrellas ni detalles
sueltos, con los colores de una aurora de verdad: indigo, violeta, azul, turquesa
y verde aurora. Uso: gen_wallpapers_viva.py [directorio_salida]"""
import sys
from pathlib import Path
import numpy as np
from PIL import Image

W, H = 1280, 720  # el kernel los escala (como los demas fondos)
OUT = Path(sys.argv[1] if len(sys.argv) > 1 else "assets/system/wallpapers")
y, x = np.mgrid[0:H, 0:W].astype(np.float32)
u, v = x / W, y / H


def rgb(h):  # a luz lineal: las mezclas entre tonos no se ensucian de gris
    return (np.array([int(h[i:i + 2], 16) for i in (1, 3, 5)], np.float32) / 255) ** 2.2


def ramp(t, stops):
    """Color a lo largo de t (0..1) pasando por los tonos de `stops`."""
    c = np.stack([rgb(s) for s in stops])
    k = np.linspace(0, 1, len(stops))
    t = np.clip(t, 0, 1)
    return np.stack([np.interp(t, k, c[:, i]) for i in range(3)], -1)


def sstep(a, b, t):
    t = np.clip((t - a) / (b - a), 0, 1)
    return t * t * (3 - 2 * t)


def glow(col, cx, cy, rx, ry, c, a):
    d2 = ((u - cx) / rx) ** 2 + ((v - cy) / ry) ** 2
    m = (np.exp(-d2 * 2.2) * a)[..., None]
    return col * (1 - m) + rgb(c) * m


def wave(col, base, amp, f, ph, tilt, crest, deep, rim, rim_a, shadow):
    e = base + tilt * (u - 0.5) + amp * np.sin(2 * np.pi * (u * f + ph))
    d = v - e
    # sombra de la capa sobre la que tiene detras
    sh = np.where(d < 0, np.exp(np.minimum(d, 0) / 0.045) * shadow, 0)[..., None]
    col = col * (1 - sh)
    m = sstep(-0.0010, 0.0010, d)[..., None]
    t = (1 - np.exp(-np.clip(d, 0, None) / 0.17))[..., None]
    body = ramp(u, crest) * (1 - t) + ramp(u, deep) * t
    col = col * (1 - m) + body * m
    r = (np.exp(-(np.clip(d, 0, None) / 0.0035)) * rim_a)[..., None] * m
    return col * (1 - r) + ramp(u, rim) * r


def finish(col, name):
    c = np.clip(col, 0, 1) ** (1 / 2.2) * 255
    c += (np.random.RandomState(3).rand(H, W, 1) - 0.5) * 1.6  # sin bandas
    Image.fromarray(np.clip(c, 0, 255).astype(np.uint8), "RGB").save(OUT / f"{name}.bmp")


WAVES = [(0.30, 0.10, 0.42, 0.05, -0.20), (0.50, 0.09, 0.50, 0.40, -0.16),
         (0.68, 0.08, 0.46, 0.75, -0.10), (0.86, 0.06, 0.55, 0.20, -0.04)]


def build(sky, glows, layers, shadow):
    col = ramp(v * 1.3, sky)
    for g in glows:
        col = glow(col, *g)
    for geo, (crest, deep, rim, ra) in zip(WAVES, layers):
        col = wave(col, *geo, crest, deep, rim, ra, shadow)
    return col


OUT.mkdir(parents=True, exist_ok=True)
finish(build(
    ["#141046", "#1F1C74"],
    [(0.84, 0.02, 0.55, 0.50, "#6A3FE0", 0.75), (0.15, 0.10, 0.45, 0.40, "#1B3FA8", 0.60)],
    [(["#2B3FC4", "#5B46E0", "#8A4BE8"], ["#171C6B", "#221C7A", "#331E86"], ["#7FA0FF", "#B79BFF"], 0.55),
     (["#0E86D4", "#2B6BE6", "#4A56E6"], ["#0B2F78", "#12297F", "#1A2382"], ["#7FD8FF", "#8FB4FF"], 0.60),
     (["#12C2A4", "#0FAFC0", "#1590DC"], ["#07505F", "#084A70", "#0B3B7C"], ["#8CFFD9", "#86E6FF"], 0.65),
     (["#2FD98C", "#14BFA0", "#0E9DB4"], ["#07594F", "#064A56", "#063C5A"], ["#B4FFD0", "#8CF7E6"], 0.60)],
    0.40), "aurora-viva")
finish(build(
    ["#D9E4FF", "#EADFFF"],
    [(0.84, 0.02, 0.55, 0.50, "#FFD3E4", 0.80), (0.15, 0.08, 0.45, 0.40, "#C4DCFF", 0.70)],
    [(["#B9CCFF", "#CBC0FF", "#E3BEFA"], ["#CFDBFF", "#DAD2FF", "#EAD4FC"], ["#FFFFFF"] * 2, 0.75),
     (["#8CCBFF", "#9DBBFF", "#B3B0FF"], ["#B4DDFF", "#BCD0FF", "#C9C8FF"], ["#FFFFFF"] * 2, 0.75),
     (["#6FE3CF", "#6CD6E6", "#7CC4FA"], ["#A3EEDF", "#A0E5EF", "#A9D9FC"], ["#FFFFFF"] * 2, 0.75),
     (["#6BE8A8", "#58DDBE", "#55CCD8"], ["#98F0C2", "#8AE8D2", "#88DDE5"], ["#FFFFFF"] * 2, 0.75)],
    0.10), "aurora-amanecer")
