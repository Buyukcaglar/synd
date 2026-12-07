/* scale.h - resampling of a 32-bit picture (0x00RRGGBB) to another size, for the high-resolution movie
 * frames (portable, no OS calls; the front ends share it).
 *
 * Reducing averages the source pixels each output pixel covers, enlarging is bilinear; the same size is a
 * copy.  The work is split into passes over row ranges, so a front end can spread it over threads:
 *
 *     scale_prepare(s, src, sw, sh, stride, dw, dh, fade);
 *     for (pass = 0; pass < scale_passes(s); pass++)
 *         scale_run(s, pass, y0, y1, dst, dstride) for disjoint ranges that cover 0..scale_pass_rows(s, pass)
 *
 * A pass must be complete before the next one starts. */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Scaler Scaler;

Scaler *scale_create(void);
void scale_destroy(Scaler *s);

/* `src` (row stride `sstride` pixels) must stay valid until the last scale_run.  `fade`: 256 as it is, less
 * darkens the output by fade/256.  Returns 0 when out of memory. */
int scale_prepare(Scaler *s, const uint32_t *src, int sw, int sh, int sstride, int dw, int dh, int fade);
/* the same for a pixel-art picture (the game's): sharp at any size, see axis_make_area() in scale.c */
int scale_prepare_pixels(Scaler *s, const uint32_t *src, int sw, int sh, int sstride, int dw, int dh);
int scale_passes(const Scaler *s);
int scale_pass_rows(const Scaler *s, int pass);
/* rows y0 <= y < y1 of a pass; `dst` is the whole output picture (row stride `dstride` pixels) */
void scale_run(const Scaler *s, int pass, int y0, int y1, uint32_t *dst, int dstride);

#ifdef __cplusplus
}
#endif
