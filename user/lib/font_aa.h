// user/lib/font_aa.h
#pragma once
#include <stdint.h>

// Glifo antialiased: 8 bits por píxel (0 = transparente, 255 = opaco).
// `bearing_x` es el desplazamiento horizontal desde el origen del
// cursor. `bearing_y` es la distancia desde el FONDO de la celda hasta
// el FONDO del glyph (cuenta hacia arriba: para una 'g' con descendente
// vale menos que para una 'A' que apoya en la baseline).
typedef struct {
  uint8_t width;
  uint8_t height;
  int8_t bearing_x;
  int8_t bearing_y;
  uint8_t advance;
  const uint8_t *bitmap;
} glyph_aa_t;

typedef struct {
  uint8_t height;
  glyph_aa_t glyphs[128];
  // Tabla ampliada (convert-font.py): `count` glifos por cada una de las
  // `phases` posiciones subpíxel. Índices: ASCII, U+00A0..U+00FF y `extra`.
  // Las fuentes antiguas la dejan a cero y se usa solo `glyphs`.
  uint8_t phases;
  uint16_t count, nextra;
  const uint16_t *extra; // codepoints ordenados
  const uint16_t *adv64; // avance en 1/64 px
  const glyph_aa_t *ext;
} font_aa_t;

// Índice de `cp` en la tabla ampliada, o -1 si la fuente no lo tiene.
static inline int font_aa_index(const font_aa_t *f, uint32_t cp) {
  if (cp < 128)
    return (int)cp;
  if (!f->ext)
    return -1;
  if (cp >= 0xA0 && cp < 0x100)
    return 128 + (int)(cp - 0xA0);
  int lo = 0, hi = f->nextra - 1;
  while (lo <= hi) {
    int m = (lo + hi) / 2;
    if (f->extra[m] == cp)
      return 224 + m;
    if (f->extra[m] < cp)
      lo = m + 1;
    else
      hi = m - 1;
  }
  return -1;
}
