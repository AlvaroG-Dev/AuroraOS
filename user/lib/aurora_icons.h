// user/lib/aurora_icons.h — iconos del sistema para las apps nativas.
//
// Los iconos NO se dibujan en las apps: son PNG del tema (Adwaita/Aurora)
// rasterizados al construir (tools/gen_ui_icons.sh) y guardados en el initrd,
// en /system/icons/ui/:
//   NAME.png      icono a todo color (carpeta, fichero, imagen...)
//   sim-NAME.png  simbólico: solo cuenta el alfa y la app lo tiñe con su tema
//
//   aic_draw(&cv, "sim-edit-delete", x, y, 18, P->text);   // simbólico teñido
//   aic_draw(&cv, "folder", x, y, 64, 0);                  // a todo color
//
// Escala con promedio de área (nítido al reducir) y guarda en caché el
// resultado por (nombre, tamaño). Si el PNG falta no dibuja nada.
// Requiere aurora_ui.h e image_dec.h incluidos antes.
#pragma once
#include "image_dec.h"
#include <stdio.h>

#define AIC_DIR "/system/icons/ui/"
#define AIC_MAX 160

typedef struct {
  char name[64];
  int size;      // 0 = original sin escalar
  int w, h;
  uint32_t *px;  // 0xAARRGGBB (alfa recto)
} aic_entry_t;

static aic_entry_t g_aic[AIC_MAX] __attribute__((unused));
static int g_naic __attribute__((unused));

static inline uint32_t *aic_read(const char *name, int *w, int *h) {
  char path[96];
  if (name[0] == '/') // ruta absoluta (p. ej. /system/icons/app-notas.bmp)
    snprintf(path, sizeof(path), "%s", name);
  else
    snprintf(path, sizeof(path), AIC_DIR "%s.png", name);
  FILE *f = fopen(path, "rb");
  if (!f)
    return NULL;
  size_t cap = 1 << 16, n = 0;
  uint8_t *b = (uint8_t *)malloc(cap);
  while (b) {
    if (n == cap) {
      cap *= 2;
      uint8_t *nb = (uint8_t *)realloc(b, cap);
      if (!nb) {
        free(b);
        b = NULL;
        break;
      }
      b = nb;
    }
    size_t r = fread(b + n, 1, cap - n, f);
    if (r == 0)
      break;
    n += r;
  }
  fclose(f);
  if (!b)
    return NULL;
  uint32_t *px = img_decode(b, n, w, h);
  free(b);
  return px;
}

// Escala `src` (sw×sh) a size×size cuadrado con promedio de área y alfa
// premultiplicado; devuelve el búfer en alfa recto.
static inline uint32_t *aic_scale(const uint32_t *src, int sw, int sh, int size) {
  uint32_t *out = (uint32_t *)malloc((size_t)size * size * 4);
  if (!out)
    return NULL;
  for (int j = 0; j < size; j++) {
    int y0 = j * sh / size, y1 = (j + 1) * sh / size;
    if (y1 <= y0)
      y1 = y0 + 1;
    for (int i = 0; i < size; i++) {
      int x0 = i * sw / size, x1 = (i + 1) * sw / size;
      if (x1 <= x0)
        x1 = x0 + 1;
      uint64_t a = 0, r = 0, g = 0, bl = 0;
      uint32_t cnt = 0;
      for (int y = y0; y < y1 && y < sh; y++)
        for (int x = x0; x < x1 && x < sw; x++) {
          uint32_t p = src[(size_t)y * sw + x];
          uint32_t pa = p >> 24;
          a += pa;
          r += ((p >> 16) & 0xFF) * pa;
          g += ((p >> 8) & 0xFF) * pa;
          bl += (p & 0xFF) * pa;
          cnt++;
        }
      if (!cnt || !a) {
        out[j * size + i] = 0;
        continue;
      }
      uint32_t oa = (uint32_t)(a / cnt);
      out[j * size + i] = (oa << 24) | ((uint32_t)(r / a) << 16) |
                          ((uint32_t)(g / a) << 8) | (uint32_t)(bl / a);
    }
  }
  return out;
}

static inline const aic_entry_t *aic_get(const char *name, int size) {
  for (int i = 0; i < g_naic; i++)
    if (g_aic[i].size == size && !strcmp(g_aic[i].name, name))
      return g_aic[i].px ? &g_aic[i] : NULL;
  if (g_naic >= AIC_MAX)
    return NULL;
  aic_entry_t *e = &g_aic[g_naic++];
  memset(e, 0, sizeof(*e));
  snprintf(e->name, sizeof(e->name), "%s", name);
  e->size = size;
  // Reutiliza el original si ya está cargado.
  const aic_entry_t *orig = NULL;
  for (int i = 0; i < g_naic - 1; i++)
    if (g_aic[i].size == 0 && !strcmp(g_aic[i].name, name))
      orig = &g_aic[i];
  int w, h;
  uint32_t *src = orig ? orig->px : aic_read(name, &w, &h);
  if (orig) {
    w = orig->w;
    h = orig->h;
  }
  if (!src)
    return NULL;
  e->w = e->h = size;
  e->px = aic_scale(src, w, h, size);
  if (!orig)
    free(src);
  return e->px ? e : NULL;
}

// Dibuja el icono en (x, y) con lado `size`. tint = 0: a todo color;
// tint != 0: solo el alfa del icono, con el color 0xRRGGBB de `tint`.
static inline void aic_draw(aui_canvas_t *c, const char *name, int x, int y,
                            int size, uint32_t tint) {
  const aic_entry_t *e = aic_get(name, size);
  if (!e)
    return;
  for (int j = 0; j < size; j++)
    for (int i = 0; i < size; i++) {
      uint32_t p = e->px[j * size + i];
      uint32_t a = p >> 24;
      if (a)
        aui_blend(c, x + i, y + j, tint ? tint : p, a);
    }
}
