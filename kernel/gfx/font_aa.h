#pragma once
#include "gfx.h"
#include <stdint.h>

typedef struct {
  uint8_t width;    // Ancho del glifo
  uint8_t height;   // Alto del glifo
  int8_t bearing_x; // Desplazamiento horizontal
  int8_t bearing_y; // Desplazamiento vertical
  uint8_t advance;  // Espaciado hacia el siguiente carácter
  const uint8_t
      *bitmap; // Mapa de opacidad de 8 bits (0 = transparente, 255 = opaco)
} glyph_aa_t;

typedef struct {
  uint8_t height; // En la práctica: distancia de la línea superior a la
                  // línea base (ascent). baseline = y + height.
  glyph_aa_t glyphs[128]; // Mapeo ASCII básico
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

// Dibuja una cadena UTF-8. Los caracteres Latin-1 habituales en español
// (á é í ó ú ü ñ ¿ ¡ y variantes) se componen en tiempo de ejecución a
// partir de glifos ASCII hasta que los headers de fuente se regeneren con
// el rango U+00A0..U+00FF.
void gfx_draw_string_aa(uint32_t *dst, int stride, rect_t clip, int x, int y,
                        const char *str, uint32_t color, const font_aa_t *font);

// Ancho en píxeles de una cadena UTF-8 (suma de avances).
int font_aa_text_width(const font_aa_t *font, const char *str);

// Altura de las mayúsculas (bearing_y de 'H').
int font_aa_cap_height(const font_aa_t *font);
