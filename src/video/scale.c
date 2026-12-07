/* scale.c - resampling of a 32-bit picture to another size (portable, no OS calls; see scale.h). */
#include "scale.h"

#include <stdlib.h>
#include <string.h>

typedef struct Axis {
    int n;       /* output length */
    int area;    /* made for scale_prepare_pixels */
    int taps;    /* weights per output position */
    int *first;  /* first source index of each position */
    uint16_t *w; /* taps weights each, summing to 4096 */
} Axis;

struct Scaler {
    const uint32_t *src;
    int sw, sh, sstride, dw, dh, fade, area;
    Axis ax, ay;
    uint32_t *mid; /* dw x sh: the picture after the horizontal pass */
    size_t mid_cap;
};

static void axis_free(Axis *a)
{
    free(a->first);
    free(a->w);
    memset(a, 0, sizeof *a);
}

/* a triangle filter as wide as the scale needs: bilinear when enlarging, an average of the covered source
 * pixels when reducing */
static int axis_make(Axis *a, int src, int dst)
{
    double ratio = (double)src / dst, support = ratio > 1.0 ? ratio : 1.0;
    int taps = (int)(support * 2.0) + 2, i, k;
    if (taps > 64) taps = 64;
    if (a->n == dst && a->taps == taps && !a->area && a->first != NULL) return 1; /* callers reset the axis when src changes */
    axis_free(a);
    a->first = (int *)malloc((size_t)dst * sizeof(int));
    a->w = (uint16_t *)malloc((size_t)dst * (size_t)taps * sizeof(uint16_t));
    if (a->first == NULL || a->w == NULL) {
        axis_free(a);
        return 0;
    }
    a->n = dst;
    a->taps = taps;
    a->area = 0;
    for (i = 0; i < dst; i++) {
        double centre = (i + 0.5) * ratio - 0.5, sum = 0.0, wt[64];
        int f = (int)(centre - support + 1.0), total = 0, best = 0;
        if (centre - support + 1.0 < 0.0) f--;
        for (k = 0; k < taps; k++) {
            double d = (f + k - centre) / support;
            if (d < 0) d = -d;
            wt[k] = d < 1.0 ? 1.0 - d : 0.0;
            sum += wt[k];
        }
        a->first[i] = f;
        for (k = 0; k < taps; k++) {
            int v = (int)(wt[k] * 4096.0 / (sum > 0 ? sum : 1.0) + 0.5);
            a->w[(size_t)i * (size_t)a->taps + (size_t)k] = (uint16_t)v;
            total += v;
            if (wt[k] > wt[best]) best = k;
        }
        /* the rounding error goes to the largest weight, so a flat colour stays the same */
        a->w[(size_t)i * (size_t)a->taps + (size_t)best] = (uint16_t)(a->w[(size_t)i * (size_t)a->taps + (size_t)best] + 4096 - total);
    }
    return 1;
}

/* pixel art: each output pixel is the average of the source pixels it covers, by area.  Enlarging, every source
 * pixel becomes a block of the same size (to the output pixel) with only the output pixels on a boundary
 * mixed; at a whole multiple it is a plain enlargement. */
static int axis_make_area(Axis *a, int src, int dst)
{
    double ratio = (double)src / dst;
    int taps = (int)ratio + 2, i, k;
    if (taps > 64) taps = 64;
    if (a->n == dst && a->taps == taps && a->area && a->first != NULL) return 1;
    axis_free(a);
    a->first = (int *)malloc((size_t)dst * sizeof(int));
    a->w = (uint16_t *)malloc((size_t)dst * (size_t)taps * sizeof(uint16_t));
    if (a->first == NULL || a->w == NULL) {
        axis_free(a);
        return 0;
    }
    a->n = dst;
    a->taps = taps;
    a->area = 1;
    for (i = 0; i < dst; i++) {
        double lo = i * ratio, hi = (i + 1) * ratio;
        int f = (int)lo, total = 0, best = 0, v;
        uint16_t *w = a->w + (size_t)i * (size_t)taps;
        a->first[i] = f;
        for (k = 0; k < taps; k++) {
            double a0 = f + k > lo ? f + k : lo, a1 = f + k + 1 < hi ? f + k + 1 : hi;
            double cover = a1 > a0 ? (a1 - a0) / ratio : 0.0;
            v = (int)(cover * 4096.0 + 0.5);
            w[k] = (uint16_t)v;
            total += v;
            if (w[k] > w[best]) best = k;
        }
        w[best] = (uint16_t)(w[best] + 4096 - total);
    }
    return 1;
}

Scaler *scale_create(void)
{
    return (Scaler *)calloc(1, sizeof(Scaler));
}

void scale_destroy(Scaler *s)
{
    if (s == NULL) return;
    axis_free(&s->ax);
    axis_free(&s->ay);
    free(s->mid);
    free(s);
}

static int prepare(Scaler *s, const uint32_t *src, int sw, int sh, int sstride, int dw, int dh, int fade, int area)
{
    size_t need;
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return 0;
    if (sw != s->sw || sh != s->sh || area != s->area) {
        axis_free(&s->ax);
        axis_free(&s->ay);
    }
    s->src = src;
    s->sw = sw;
    s->sh = sh;
    s->sstride = sstride;
    s->dw = dw;
    s->dh = dh;
    s->fade = fade < 0 ? 0 : fade > 256 ? 256 : fade;
    s->area = area;
    if (sw == dw && sh == dh) return 1; /* a copy */
    if (area ? !axis_make_area(&s->ax, sw, dw) || !axis_make_area(&s->ay, sh, dh)
             : !axis_make(&s->ax, sw, dw) || !axis_make(&s->ay, sh, dh))
        return 0;
    need = (size_t)dw * (size_t)sh;
    if (need > s->mid_cap) {
        uint32_t *m = (uint32_t *)realloc(s->mid, need * sizeof *m);
        if (m == NULL) return 0;
        s->mid = m;
        s->mid_cap = need;
    }
    return 1;
}

int scale_prepare(Scaler *s, const uint32_t *src, int sw, int sh, int sstride, int dw, int dh, int fade)
{
    return prepare(s, src, sw, sh, sstride, dw, dh, fade, 0);
}

int scale_prepare_pixels(Scaler *s, const uint32_t *src, int sw, int sh, int sstride, int dw, int dh)
{
    return prepare(s, src, sw, sh, sstride, dw, dh, 256, 1);
}

int scale_passes(const Scaler *s)
{
    return s->sw == s->dw && s->sh == s->dh ? 1 : 2;
}

int scale_pass_rows(const Scaler *s, int pass)
{
    return (scale_passes(s) == 2 && pass == 0) ? s->sh : s->dh;
}

static uint32_t faded(uint32_t c, int fade)
{
    return ((((c >> 16) & 255u) * (uint32_t)fade >> 8) << 16) | ((((c >> 8) & 255u) * (uint32_t)fade >> 8) << 8) |
           ((c & 255u) * (uint32_t)fade >> 8);
}

void scale_run(const Scaler *s, int pass, int y0, int y1, uint32_t *dst, int dstride)
{
    int x, y, k;
    if (scale_passes(s) == 1) {
        for (y = y0; y < y1; y++) {
            const uint32_t *in = s->src + (size_t)y * (size_t)s->sstride;
            uint32_t *out = dst + (size_t)y * (size_t)dstride;
            if (s->fade >= 256) {
                memcpy(out, in, (size_t)s->dw * sizeof *out);
            } else {
                for (x = 0; x < s->dw; x++) out[x] = faded(in[x], s->fade);
            }
        }
        return;
    }
    if (pass == 0) { /* horizontal: source rows y0..y1 into mid */
        const Axis *a = &s->ax;
        for (y = y0; y < y1; y++) {
            const uint32_t *in = s->src + (size_t)y * (size_t)s->sstride;
            uint32_t *out = s->mid + (size_t)y * (size_t)s->dw;
            for (x = 0; x < s->dw; x++) {
                const uint16_t *w = a->w + (size_t)x * (size_t)a->taps;
                uint32_t r = 2048u, g = 2048u, b = 2048u;
                int f = a->first[x];
                for (k = 0; k < a->taps; k++) {
                    int sx = f + k;
                    uint32_t c;
                    if (w[k] == 0) continue;
                    c = in[sx < 0 ? 0 : sx >= s->sw ? s->sw - 1 : sx];
                    r += ((c >> 16) & 255u) * w[k];
                    g += ((c >> 8) & 255u) * w[k];
                    b += (c & 255u) * w[k];
                }
                out[x] = ((r >> 12) << 16) | ((g >> 12) << 8) | (b >> 12);
            }
        }
        return;
    }
    { /* vertical: output rows y0..y1 from mid */
        const Axis *a = &s->ay;
        uint32_t *acc = (uint32_t *)malloc((size_t)s->dw * 3u * sizeof *acc);
        if (acc == NULL) return;
        for (y = y0; y < y1; y++) {
            const uint16_t *w = a->w + (size_t)y * (size_t)a->taps;
            uint32_t *out = dst + (size_t)y * (size_t)dstride;
            int f = a->first[y];
            for (x = 0; x < s->dw * 3; x++) acc[x] = 2048u;
            for (k = 0; k < a->taps; k++) {
                int sy = f + k;
                const uint32_t *in;
                uint32_t wk = w[k];
                if (wk == 0) continue;
                in = s->mid + (size_t)(sy < 0 ? 0 : sy >= s->sh ? s->sh - 1 : sy) * (size_t)s->dw;
                for (x = 0; x < s->dw; x++) {
                    uint32_t c = in[x];
                    acc[3 * x] += ((c >> 16) & 255u) * wk;
                    acc[3 * x + 1] += ((c >> 8) & 255u) * wk;
                    acc[3 * x + 2] += (c & 255u) * wk;
                }
            }
            if (s->fade >= 256) {
                for (x = 0; x < s->dw; x++)
                    out[x] = ((acc[3 * x] >> 12) << 16) | ((acc[3 * x + 1] >> 12) << 8) | (acc[3 * x + 2] >> 12);
            } else {
                uint32_t fd = (uint32_t)s->fade;
                for (x = 0; x < s->dw; x++)
                    out[x] = (((acc[3 * x] >> 12) * fd >> 8) << 16) | (((acc[3 * x + 1] >> 12) * fd >> 8) << 8) |
                             ((acc[3 * x + 2] >> 12) * fd >> 8);
            }
        }
        free(acc);
    }
}
