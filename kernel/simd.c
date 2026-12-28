// kernel/simd.c
//
// Implementaciones SIMD de los kernels calientes + dispatch automático.
// Usa __attribute__((target(...))) para compilar todas las variantes en
// un mismo .o sin necesidad de -mavx2 global (que rompería el boot).
//
#include "simd.h"
#include "cpu.h"
#include "gfx/gfx.h"
#include "klog.h"
#include <string.h>

#if defined(__x86_64__) || defined(__amd64__)
#include "x86_intrin.h"
#define HAVE_X86_SIMD 1
#else
#define HAVE_X86_SIMD 0
#endif

// ============================================================================
// Function-pointer dispatch
// ============================================================================
typedef void (*row_blend_fn_t)(uint32_t *, const uint32_t *, int);
typedef void (*row_copy_fn_t)(uint32_t *, const uint32_t *, size_t);
typedef void (*row_fill_fn_t)(uint32_t *, uint32_t, size_t);

static row_blend_fn_t s_blend = NULL;
static row_copy_fn_t s_copy_vram = NULL;
static row_copy_fn_t s_copy_norm = NULL;
static row_fill_fn_t s_fill = NULL;
static void (*s_blur_h)(uint32_t *, const uint32_t *, int, int, int, int, int, uint32_t) = NULL;
static void (*s_blur_acc)(uint16_t *, const uint32_t *, const uint32_t *, int) = NULL;
static void (*s_blur_out)(uint32_t *, const uint16_t *, int, uint32_t, int) = NULL;

// ============================================================================
// SCALAR implementations (baseline, siempre disponibles)
// ============================================================================
static void blend_scalar(uint32_t *dst, const uint32_t *src, int n) {
  for (int i = 0; i < n; i++)
    dst[i] = blend_pixel_fast(src[i], dst[i]);
}

static void copy_scalar(uint32_t *dst, const uint32_t *src, size_t n) {
  for (size_t i = 0; i < n; i++)
    dst[i] = src[i];
}

static void fill_scalar(uint32_t *dst, uint32_t color, size_t n) {
  for (size_t i = 0; i < n; i++)
    dst[i] = color;
}

#if HAVE_X86_SIMD

// ============================================================================
// Helper: división por 255 (aproximada) en 16-bit lanes.
//   (x + 128 + ((x + 128) >> 8)) >> 8
// Resultado idéntico a (x + 127) / 255 para x en 0..65535.
// ============================================================================
#define DIV255_16(x, c128)                                                     \
  _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16((x), (c128)),                     \
                               _mm_srli_epi16(_mm_add_epi16((x), (c128)), 8)), \
                 8)

// ============================================================================
// SSE2 blend (4 px por iteración)
// ============================================================================
__attribute__((target("sse2"), optimize("O2"))) static void
blend_sse2(uint32_t *dst, const uint32_t *src, int n) {
  const __m128i zero = _mm_setzero_si128();
  const __m128i c255 = _mm_set1_epi32(255);
  const __m128i c128 = _mm_set1_epi16(128);
  const __m128i cff = _mm_set1_epi8((char)0xFF);
  const __m128i alpha_mask = _mm_set1_epi32((int)0xFF000000);

  int i = 0;
  for (; i + 4 <= n; i += 4) {
    __m128i s = _mm_loadu_si128((const __m128i *)&src[i]);
    __m128i d = _mm_loadu_si128((const __m128i *)&dst[i]);
    __m128i sa = _mm_srli_epi32(s, 24);

    if (_mm_movemask_epi8(_mm_cmpeq_epi32(sa, zero)) == 0xFFFF)
      continue;
    if (_mm_movemask_epi8(_mm_cmpeq_epi32(sa, c255)) == 0xFFFF) {
      _mm_storeu_si128((__m128i *)&dst[i], s);
      continue;
    }

    // Broadcast alpha to all 4 bytes per dword
    __m128i sa2 = _mm_or_si128(sa, _mm_slli_epi32(sa, 8));
    __m128i sa4 = _mm_or_si128(sa2, _mm_slli_epi32(sa2, 16));
    __m128i ia4 = _mm_sub_epi8(cff, sa4);

    __m128i s_lo = _mm_unpacklo_epi8(s, zero);
    __m128i s_hi = _mm_unpackhi_epi8(s, zero);
    __m128i d_lo = _mm_unpacklo_epi8(d, zero);
    __m128i d_hi = _mm_unpackhi_epi8(d, zero);
    __m128i a_lo = _mm_unpacklo_epi8(sa4, zero);
    __m128i a_hi = _mm_unpackhi_epi8(sa4, zero);
    __m128i ia_lo = _mm_unpacklo_epi8(ia4, zero);
    __m128i ia_hi = _mm_unpackhi_epi8(ia4, zero);

    __m128i sa_lo = DIV255_16(_mm_mullo_epi16(s_lo, a_lo), c128);
    __m128i sa_hi = DIV255_16(_mm_mullo_epi16(s_hi, a_hi), c128);
    __m128i dia_lo = DIV255_16(_mm_mullo_epi16(d_lo, ia_lo), c128);
    __m128i dia_hi = DIV255_16(_mm_mullo_epi16(d_hi, ia_hi), c128);

    __m128i r_lo = _mm_add_epi16(sa_lo, dia_lo);
    __m128i r_hi = _mm_add_epi16(sa_hi, dia_hi);

    __m128i res = _mm_packus_epi16(r_lo, r_hi);
    res = _mm_or_si128(res, alpha_mask);

    _mm_storeu_si128((__m128i *)&dst[i], res);
  }
  for (; i < n; i++)
    dst[i] = blend_pixel_fast(src[i], dst[i]);
}

// ============================================================================
// SSE4.1 blend (4 px). Usa _mm_blendv_epi8 y _mm_mullo_epi32
// ============================================================================
__attribute__((target("sse4.1"))) static void
blend_sse41(uint32_t *dst, const uint32_t *src, int n) {
  blend_sse2(dst, src, n); // por ahora reutiliza SSE2
}

// ============================================================================
// AVX2 blend (8 px por iteración)
// ============================================================================
#pragma GCC push_options
#pragma GCC target("avx2")
#pragma GCC optimize("O2")
static void
blend_avx2(uint32_t *dst, const uint32_t *src, int n) {
  const __m256i zero = _mm256_setzero_si256();
  const __m256i c255 = _mm256_set1_epi32(255);
  const __m256i c128 = _mm256_set1_epi16(128);
  const __m256i cff = _mm256_set1_epi8((char)0xFF);
  const __m256i alpha_mask = _mm256_set1_epi32((int)0xFF000000);

  int i = 0;
  for (; i + 8 <= n; i += 8) {
    __m256i s = _mm256_loadu_si256((const __m256i *)&src[i]);
    __m256i d = _mm256_loadu_si256((const __m256i *)&dst[i]);
    __m256i sa = _mm256_srli_epi32(s, 24);

    if (_mm256_movemask_epi8(_mm256_cmpeq_epi32(sa, zero)) == -1)
      continue;
    if (_mm256_movemask_epi8(_mm256_cmpeq_epi32(sa, c255)) == -1) {
      _mm256_storeu_si256((__m256i *)&dst[i], s);
      continue;
    }

    __m256i sa2 = _mm256_or_si256(sa, _mm256_slli_epi32(sa, 8));
    __m256i sa4 = _mm256_or_si256(sa2, _mm256_slli_epi32(sa2, 16));
    __m256i ia4 = _mm256_sub_epi8(cff, sa4);

    // Unpack 8 x 32-bit to two 8 x 16-bit halves
    __m256i s_lo = _mm256_unpacklo_epi8(s, zero);
    __m256i s_hi = _mm256_unpackhi_epi8(s, zero);
    __m256i d_lo = _mm256_unpacklo_epi8(d, zero);
    __m256i d_hi = _mm256_unpackhi_epi8(d, zero);
    __m256i a_lo = _mm256_unpacklo_epi8(sa4, zero);
    __m256i a_hi = _mm256_unpackhi_epi8(sa4, zero);
    __m256i ia_lo = _mm256_unpacklo_epi8(ia4, zero);
    __m256i ia_hi = _mm256_unpackhi_epi8(ia4, zero);

// Divide by 255
#define DIV255_256(x)                                                          \
  _mm256_srli_epi16(                                                           \
      _mm256_add_epi16(_mm256_add_epi16((x), c128),                            \
                       _mm256_srli_epi16(_mm256_add_epi16((x), c128), 8)),     \
      8)

    __m256i sa_lo = DIV255_256(_mm256_mullo_epi16(s_lo, a_lo));
    __m256i sa_hi = DIV255_256(_mm256_mullo_epi16(s_hi, a_hi));
    __m256i dia_lo = DIV255_256(_mm256_mullo_epi16(d_lo, ia_lo));
    __m256i dia_hi = DIV255_256(_mm256_mullo_epi16(d_hi, ia_hi));

    __m256i r_lo = _mm256_add_epi16(sa_lo, dia_lo);
    __m256i r_hi = _mm256_add_epi16(sa_hi, dia_hi);

    // packus_epi16 opera por-lane de 128 bits: para cada lane, empaqueta
    // (r_lo.lane, r_hi.lane). Como r_lo = unpacklo(s,0) contiene los
    // pixeles {0,1|4,5} de ese lane y r_hi = unpackhi(s,0) contiene {2,3|6,7},
    // packus(r_lo,r_hi) reconstruye {0,1,2,3|4,5,6,7} = EL ORDEN ORIGINAL,
    // sin necesitar ningun shuffle/permute adicional.
    //
    // El permute4x64_epi64(res, 0xD8) que habia aqui intercambiaba los
    // qwords 1 y 2 del resultado (bytes 8-15 con 16-23), es decir, los
    // pixeles 2-3 con los pixeles 4-5 de cada bloque de 8. Eso rompia el
    // orden correcto y producia el efecto de "doble imagen"/bandas cada
    // 8 pixeles en TODO lo que pasara por blend con alpha parcial: iconos,
    // el surface completo de la ventana (blit en window_render_frame) y,
    // sobre todo, la sombra Aurora (100% translucida => siempre toma esta
    // ruta), que se veia como rayas en vez de un degradado liso.
    __m256i res = _mm256_packus_epi16(r_lo, r_hi);
    res = _mm256_or_si256(res, alpha_mask);

    _mm256_storeu_si256((__m256i *)&dst[i], res);
  }
  for (; i < n; i++)
    dst[i] = blend_pixel_fast(src[i], dst[i]);
}
#pragma GCC pop_options

// ============================================================================
// SSE2/AVX2/AVX-512 copies
// ============================================================================
__attribute__((target("sse2"))) static void
copy_sse2(uint32_t *dst, const uint32_t *src, size_t n) {
  size_t i = 0;
  for (; i + 4 <= n; i += 4) {
    __m128i v = _mm_loadu_si128((const __m128i *)&src[i]);
    _mm_storeu_si128((__m128i *)&dst[i], v);
  }
  for (; i < n; i++)
    dst[i] = src[i];
}

__attribute__((target("avx2"))) static void
copy_avx2(uint32_t *dst, const uint32_t *src, size_t n) {
  size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    __m256i v = _mm256_loadu_si256((const __m256i *)&src[i]);
    _mm256_storeu_si256((__m256i *)&dst[i], v);
  }
  for (; i < n; i++)
    dst[i] = src[i];
}

__attribute__((target("avx512f"))) static void
copy_avx512(uint32_t *dst, const uint32_t *src, size_t n) {
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
    __m512i v = _mm512_loadu_si512((const void *)&src[i]);
    _mm512_storeu_si512((void *)&dst[i], v);
  }
  for (; i < n; i++)
    dst[i] = src[i];
}

// Non-temporal (streaming) copies for VRAM
__attribute__((target("sse2"))) static void
copy_nt_sse2(uint32_t *dst, const uint32_t *src, size_t n) {
  size_t i = 0;
  // Align dst to 16 bytes
  while (i < n && (((uintptr_t)&dst[i]) & 15) != 0) {
    dst[i] = src[i];
    i++;
  }
  for (; i + 4 <= n; i += 4) {
    __m128i v = _mm_loadu_si128((const __m128i *)&src[i]);
    _mm_stream_si128((__m128i *)&dst[i], v);
  }
  for (; i < n; i++)
    dst[i] = src[i];
  /* El sfence va DESPUES de la cola escalar: los stores normales a VRAM (WC)
   * tambien quedan en los buffers de combinacion hasta que algo los desaloja;
   * con rectangulos pequenos (cursor) todo es cola y el ultimo trozo
   * tardaba en llegar a la pantalla. */
  _mm_sfence();
}

__attribute__((target("avx2"))) static void
copy_nt_avx2(uint32_t *dst, const uint32_t *src, size_t n) {
  size_t i = 0;
  while (i < n && (((uintptr_t)&dst[i]) & 31) != 0) {
    dst[i] = src[i];
    i++;
  }
  for (; i + 8 <= n; i += 8) {
    __m256i v = _mm256_loadu_si256((const __m256i *)&src[i]);
    _mm256_stream_si256((__m256i *)&dst[i], v);
  }
  for (; i < n; i++)
    dst[i] = src[i];
  /* El sfence va DESPUES de la cola escalar: los stores normales a VRAM (WC)
   * tambien quedan en los buffers de combinacion hasta que algo los desaloja;
   * con rectangulos pequenos (cursor) todo es cola y el ultimo trozo
   * tardaba en llegar a la pantalla. */
  _mm_sfence();
}

__attribute__((target("avx512f"))) static void
copy_nt_avx512(uint32_t *dst, const uint32_t *src, size_t n) {
  size_t i = 0;
  while (i < n && (((uintptr_t)&dst[i]) & 63) != 0) {
    dst[i] = src[i];
    i++;
  }
  for (; i + 16 <= n; i += 16) {
    __m512i v = _mm512_loadu_si512((const void *)&src[i]);
    _mm512_stream_si512((void *)&dst[i], v);
  }
  for (; i < n; i++)
    dst[i] = src[i];
  /* El sfence va DESPUES de la cola escalar: los stores normales a VRAM (WC)
   * tambien quedan en los buffers de combinacion hasta que algo los desaloja;
   * con rectangulos pequenos (cursor) todo es cola y el ultimo trozo
   * tardaba en llegar a la pantalla. */
  _mm_sfence();
}

// ============================================================================
// Fills
// ============================================================================
__attribute__((target("sse2"))) static void
fill_sse2(uint32_t *dst, uint32_t color, size_t n) {
  __m128i v = _mm_set1_epi32((int)color);
  size_t i = 0;
  for (; i + 4 <= n; i += 4)
    _mm_storeu_si128((__m128i *)&dst[i], v);
  for (; i < n; i++)
    dst[i] = color;
}

__attribute__((target("avx2"))) static void
fill_avx2(uint32_t *dst, uint32_t color, size_t n) {
  __m256i v = _mm256_set1_epi32((int)color);
  size_t i = 0;
  for (; i + 8 <= n; i += 8)
    _mm256_storeu_si256((__m256i *)&dst[i], v);
  for (; i < n; i++)
    dst[i] = color;
}

__attribute__((target("avx512f"))) static void
fill_avx512(uint32_t *dst, uint32_t color, size_t n) {
  __m512i v = _mm512_set1_epi32((int)color);
  size_t i = 0;
  for (; i + 16 <= n; i += 16)
    _mm512_storeu_si512((void *)&dst[i], v);
  for (; i < n; i++)
    dst[i] = color;
}

// ============================================================================
// Desenfoque (box blur separable) con sumas de 16 bits por canal.
// Con radio <= 128 la suma de 2r+1 bytes cabe en 16 bits, y
// mulhi_epu16(suma, 65536/(2r+1)) es exactamente (suma * mul) >> 16: mismo
// resultado, bit a bit, que la version escalar de gfx.c.
// ============================================================================
#define PX_LOAD(p)                                                             \
  _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)(p)), _mm_setzero_si128())

__attribute__((target("sse2"), optimize("O2"))) static void
blur_h_sse2(uint32_t *out, const uint32_t *row, int ox, int ow, int xl, int xr,
            int br, uint32_t mul) {
#define CL(v) ((v) < xl ? xl : ((v) > xr ? xr : (v)))
  const __m128i m = _mm_set1_epi16((short)mul);
  const uint32_t ff = 0xFF000000u;
  __m128i s = _mm_setzero_si128();
  for (int i = -br; i <= br; i++)
    s = _mm_add_epi16(s, PX_LOAD(row[CL(ox + i)]));
  /* [a, b): columnas en las que ni el pixel que entra ni el que sale se
   * salen del panel, y no hace falta acotar los indices. */
  int a = xl - ox + br, b = xr - ox - br;
  a = a < 0 ? 0 : (a > ow ? ow : a);
  b = b < a ? a : (b > ow ? ow : b);
  int x = 0;
#define EDGE(lim)                                                              \
  for (; x < (lim); x++) {                                                     \
    __m128i o = _mm_mulhi_epu16(s, m);                                         \
    out[x] = (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(o, o)) | ff;         \
    s = _mm_sub_epi16(_mm_add_epi16(s, PX_LOAD(row[CL(ox + x + br + 1)])),     \
                      PX_LOAD(row[CL(ox + x - br)]));                          \
  }
  EDGE(a)
  const uint32_t *pa = &row[ox + br + 1], *ps = &row[ox - br];
  const __m128i z = _mm_setzero_si128(), vff = _mm_set1_epi32((int)ff);
  for (; x + 4 <= b; x += 4) {
    __m128i va = _mm_loadu_si128((const __m128i *)&pa[x]);
    __m128i vs = _mm_loadu_si128((const __m128i *)&ps[x]);
    __m128i d0 = _mm_sub_epi16(_mm_unpacklo_epi8(va, z), _mm_unpacklo_epi8(vs, z));
    __m128i d1 = _mm_sub_epi16(_mm_unpackhi_epi8(va, z), _mm_unpackhi_epi8(vs, z));
    /* sumas de los pixeles x..x+3 y la de x+4 para la siguiente vuelta */
    __m128i s1 = _mm_add_epi16(s, d0);
    __m128i s2 = _mm_add_epi16(s1, _mm_unpackhi_epi64(d0, d0));
    __m128i s3 = _mm_add_epi16(s2, d1);
    __m128i o0 = _mm_mulhi_epu16(_mm_unpacklo_epi64(s, s1), m);
    __m128i o1 = _mm_mulhi_epu16(_mm_unpacklo_epi64(s2, s3), m);
    _mm_storeu_si128((__m128i *)&out[x], _mm_or_si128(_mm_packus_epi16(o0, o1), vff));
    s = _mm_add_epi16(s3, _mm_unpackhi_epi64(d1, d1));
  }
  EDGE(ow)
#undef EDGE
#undef CL
}

/* sum[4*i + canal] += a[i] - b[i] (b == NULL: solo suma) */
__attribute__((target("sse2"), optimize("O2"))) static void
blur_acc_sse2(uint16_t *sum, const uint32_t *a, const uint32_t *b, int n) {
  const __m128i z = _mm_setzero_si128();
  int i = 0;
  for (; i + 4 <= n; i += 4) {
    __m128i va = _mm_loadu_si128((const __m128i *)&a[i]);
    __m128i vb = b ? _mm_loadu_si128((const __m128i *)&b[i]) : z;
    __m128i *p = (__m128i *)&sum[4 * i];
    _mm_storeu_si128(p, _mm_sub_epi16(_mm_add_epi16(_mm_loadu_si128(p), _mm_unpacklo_epi8(va, z)),
                                      _mm_unpacklo_epi8(vb, z)));
    _mm_storeu_si128(p + 1,
                     _mm_sub_epi16(_mm_add_epi16(_mm_loadu_si128(p + 1), _mm_unpackhi_epi8(va, z)),
                                   _mm_unpackhi_epi8(vb, z)));
  }
  for (; i < n; i++)
    for (int c = 0; c < 4; c++)
      sum[4 * i + c] = (uint16_t)(sum[4 * i + c] + ((a[i] >> (8 * c)) & 0xFF) -
                                  (b ? (b[i] >> (8 * c)) & 0xFF : 0));
}

__attribute__((target("avx2"), optimize("O2"))) static void
blur_acc_avx2(uint16_t *sum, const uint32_t *a, const uint32_t *b, int n) {
  int i = 0;
  if (b)
    for (; i + 4 <= n; i += 4) {
      __m256i va = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)&a[i]));
      __m256i vb = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i *)&b[i]));
      __m256i *p = (__m256i *)&sum[4 * i];
      _mm256_storeu_si256(
          p, _mm256_sub_epi16(_mm256_add_epi16(_mm256_loadu_si256(p), va), vb));
    }
  if (i < n)
    blur_acc_sse2(&sum[4 * i], &a[i], b ? &b[i] : NULL, n - i);
}

/* Un pixel de la salida vertical (colas): igual que blur_pack de gfx.c. */
static inline uint32_t blur_out_px(const uint16_t *s, uint32_t mul, int sat256) {
  int b = (int)((s[0] * mul) >> 16), g = (int)((s[1] * mul) >> 16),
      r = (int)((s[2] * mul) >> 16);
  if (sat256 != 256) {
    int lum = (77 * r + 150 * g + 29 * b) >> 8;
    r = lum + ((r - lum) * sat256) / 256;
    g = lum + ((g - lum) * sat256) / 256;
    b = lum + ((b - lum) * sat256) / 256;
    r = r < 0 ? 0 : (r > 255 ? 255 : r);
    g = g < 0 ? 0 : (g > 255 ? 255 : g);
    b = b < 0 ? 0 : (b > 255 ? 255 : b);
  }
  return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

__attribute__((target("sse2"), optimize("O2"))) static void
blur_out_sse2(uint32_t *out, const uint16_t *sum, int n, uint32_t mul, int sat256) {
  int i = 0;
  if (sat256 == 256) {
    const __m128i m = _mm_set1_epi16((short)mul), ff = _mm_set1_epi32((int)0xFF000000);
    for (; i + 4 <= n; i += 4) {
      const __m128i *p = (const __m128i *)&sum[4 * i];
      __m128i o = _mm_packus_epi16(_mm_mulhi_epu16(_mm_loadu_si128(p), m),
                                   _mm_mulhi_epu16(_mm_loadu_si128(p + 1), m));
      _mm_storeu_si128((__m128i *)&out[i], _mm_or_si128(o, ff));
    }
  }
  for (; i < n; i++)
    out[i] = blur_out_px(&sum[4 * i], mul, sat256);
}

/* Saturacion: v' = lum + (v - lum) * sat / 256 truncando hacia cero; se hace
 * con |v - lum| y se repone el signo. */
__attribute__((target("avx2"), optimize("O2"))) static inline __m256i
blur_sat_avx2(__m256i v, __m256i sat) {
  const __m256i w = _mm256_setr_epi16(29, 150, 77, 0, 29, 150, 77, 0, 29, 150, 77, 0,
                                      29, 150, 77, 0);
  __m256i t = _mm256_madd_epi16(v, w); /* b*29+g*150 | r*77 (32 bits) */
  t = _mm256_srli_epi32(_mm256_add_epi32(t, _mm256_srli_epi64(t, 32)), 8);
  __m256i lum = _mm256_shufflehi_epi16(_mm256_shufflelo_epi16(t, 0), 0);
  __m256i d = _mm256_sub_epi16(v, lum);
  __m256i q = _mm256_mulhi_epu16(_mm256_slli_epi16(_mm256_abs_epi16(d), 8), sat);
  return _mm256_add_epi16(lum, _mm256_sign_epi16(q, d));
}

__attribute__((target("avx2"), optimize("O2"))) static void
blur_out_avx2(uint32_t *out, const uint16_t *sum, int n, uint32_t mul, int sat256) {
  const __m256i m = _mm256_set1_epi16((short)mul), ff = _mm256_set1_epi32((int)0xFF000000);
  const __m256i sat = _mm256_set1_epi16((short)sat256);
  int i = 0;
  /* sat256 <= 1024: |d| * sat / 256 <= 1020, lejos de desbordar 16 bits */
  if (sat256 >= 0 && sat256 <= 1024)
    for (; i + 8 <= n; i += 8) {
      const __m256i *p = (const __m256i *)&sum[4 * i];
      __m256i a = _mm256_mulhi_epu16(_mm256_loadu_si256(p), m);
      __m256i b = _mm256_mulhi_epu16(_mm256_loadu_si256(p + 1), m);
      if (sat256 != 256) {
        a = blur_sat_avx2(a, sat);
        b = blur_sat_avx2(b, sat);
      }
      __m256i o = _mm256_permute4x64_epi64(_mm256_packus_epi16(a, b), 0xD8);
      _mm256_storeu_si256((__m256i *)&out[i], _mm256_or_si256(o, ff));
    }
  if (i < n)
    blur_out_sse2(&out[i], &sum[4 * i], n - i, mul, sat256);
}

#endif // HAVE_X86_SIMD

// ============================================================================
// Init: elige la mejor implementación
// ============================================================================
void simd_init(void) {
#if HAVE_X86_SIMD
  switch (g_cpu_features.level) {
  case CPU_SIMD_AVX512:
    s_blend = blend_avx2; // reutilizamos AVX2 por ahora para blend
    s_copy_vram = copy_nt_avx512;
    s_copy_norm = copy_avx512;
    s_fill = fill_avx512;
    s_blur_h = blur_h_sse2;
    s_blur_acc = blur_acc_avx2;
    s_blur_out = blur_out_avx2;
    break;
  case CPU_SIMD_AVX2:
    s_blend = blend_avx2;
    s_copy_vram = copy_nt_avx2;
    s_copy_norm = copy_avx2;
    s_fill = fill_avx2;
    s_blur_h = blur_h_sse2;
    s_blur_acc = blur_acc_avx2;
    s_blur_out = blur_out_avx2;
    break;
  case CPU_SIMD_SSE41:
    s_blend = blend_sse41;
    s_copy_vram = copy_nt_sse2;
    s_copy_norm = copy_sse2;
    s_fill = fill_sse2;
    s_blur_h = blur_h_sse2;
    s_blur_acc = blur_acc_sse2;
    s_blur_out = blur_out_sse2;
    break;
  case CPU_SIMD_SSE2:
    s_blend = blend_sse2;
    s_copy_vram = copy_nt_sse2;
    s_copy_norm = copy_sse2;
    s_fill = fill_sse2;
    s_blur_h = blur_h_sse2;
    s_blur_acc = blur_acc_sse2;
    s_blur_out = blur_out_sse2;
    break;
  default:
    s_blend = blend_scalar;
    s_copy_vram = copy_scalar;
    s_copy_norm = copy_scalar;
    s_fill = fill_scalar;
    break;
  }
#else
  s_blend = blend_scalar;
  s_copy_vram = copy_scalar;
  s_copy_norm = copy_scalar;
  s_fill = fill_scalar;
#endif
  LOG_INFO("[SIMD] Dispatch inicializado (blend/copy_nt/copy/fill)");
}

// ============================================================================
// Public API
// ============================================================================
void simd_blit_row(uint32_t *dst, const uint32_t *src, int n) {
  if (n <= 0)
    return;
  s_blend(dst, src, n);
}

void simd_copy_to_vram(uint32_t *dst, const uint32_t *src, size_t n) {
  if (n == 0)
    return;
  s_copy_vram(dst, src, n);
  _mm_sfence(); /* tambien en la variante escalar */
}

void simd_copy_normal(uint32_t *dst, const uint32_t *src, size_t n) {
  if (n == 0)
    return;
  s_copy_norm(dst, src, n);
}

void simd_fill_row(uint32_t *dst, uint32_t color, size_t n) {
  if (n == 0)
    return;
  s_fill(dst, color, n);
}

int simd_blur_ok(int radius) { return s_blur_h && radius >= 1 && radius <= 128; }

void simd_blur_h(uint32_t *out, const uint32_t *row, int ox, int ow, int xl, int xr,
                 int radius, uint32_t mul) {
  s_blur_h(out, row, ox, ow, xl, xr, radius, mul);
}

void simd_blur_acc(uint16_t *sum, const uint32_t *add, const uint32_t *sub, int n) {
  s_blur_acc(sum, add, sub, n);
}

void simd_blur_out(uint32_t *out, const uint16_t *sum, int n, uint32_t mul, int sat256) {
  s_blur_out(out, sum, n, mul, sat256);
}
