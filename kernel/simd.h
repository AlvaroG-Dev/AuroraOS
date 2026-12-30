// kernel/simd.h
#ifndef KERNEL_SIMD_H
#define KERNEL_SIMD_H

#include <stddef.h>
#include <stdint.h>

/* Blend src row sobre dst row, píxeles BGRA (uint32_t).
 * Asume dst=backbuffer (normalmente opaco); si dst tiene alpha mixto
 * cae a escalar automáticamente. */
void simd_blit_row(uint32_t *dst, const uint32_t *src, int n);

/* Copia un row a VRAM. Usa non-temporal stores cuando están disponibles
 * (evita contaminar la caché con el framebuffer). */
void simd_copy_to_vram(uint32_t *dst, const uint32_t *src, size_t n);

/* Copia un row a memoria normal (backbuffer → backbuffer, etc.). */
void simd_copy_normal(uint32_t *dst, const uint32_t *src, size_t n);

/* Rellena un row con un color sólido. */
void simd_fill_row(uint32_t *dst, uint32_t color, size_t n);

/* Box blur de gfx.c por filas. simd_blur_ok() dice si hay version vectorial para
 * ese radio. h: pasada horizontal de [ox, ox+ow) con los bordes [xl, xr]
 * replicados. acc: suma/resta una fila a las sumas por columna (4 canales de
 * 16 bits por pixel; sub puede ser NULL). out: sumas -> pixeles, con
 * saturacion sat256 (256 = igual). mul = 65536 / (2 * radio + 1). */
int simd_blur_ok(int radius);
void simd_blur_h(uint32_t *out, const uint32_t *row, int ox, int ow, int xl, int xr,
                 int radius, uint32_t mul);
void simd_blur_acc(uint16_t *sum, const uint32_t *add, const uint32_t *sub, int n);
void simd_blur_out(uint32_t *out, const uint16_t *sum, int n, uint32_t mul, int sat256);

/* Inicializa el dispatch. Llamar DESPUÉS de cpu_simd_init(). */
void simd_init(void);

#endif