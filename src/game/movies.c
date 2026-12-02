/* movies.c - high-resolution cutscenes: finds out which frame of which animation the game is showing, so the
 * front end can show the same frame of an upscaled movie file in its place.
 *
 * The games' cutscenes and menu transitions are animation files (DATA\INTRO.DAT, MENDWIN.DAT, MMAP.DAT ...:
 * Autodesk FLC streams with a 12-byte header, see tools/fli.py) that the game opens right before it plays
 * them.  A movie folder may hold NAME.mp4 for NAME.DAT: the same frames in the same order, upscaled (each
 * source frame once, or each the same number of times).  Nothing in the game changes: it plays its animation
 * as always, with its sound, its timing and its keys.  Every picture it presents is compared with the frames
 * of the animation file opened last:
 *   - the same picture: the movie shows that frame;
 *   - the same but for the rows at the bottom, where the intro writes its text: that frame, and the game's
 *     pixels that differ from it (the text, in the language of the game) are kept on top of it;
 *   - neither, but most of the picture is still the frame shown last (a menu drawn over the last frame of its
 *     transition, the pointer): that frame stays, the game's own pixels on top.
 * The palette must be the animation's too; a palette darkened evenly (a fade) darkens the movie. */
#include "movies.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../rt/rt.h"
#include "../rt/vfs.h"

#define MW 320
#define MH 200
#define TOP_ROWS 182        /* the intro writes its text below this row */
#define STICKY_MAX 22400    /* 35% of the picture: more pixels than this differ and the movie is given up */

typedef struct Anim {
    char name[16];          /* "INTRO" */
    char movie[1100];       /* the movie file */
    uint8_t *data;
    size_t size;
    int count;              /* frames */
    uint32_t *offset;       /* of each frame in data */
    uint64_t *hash_full, *hash_top;
    int *map_full, *map_top; /* open addressing: hash -> the first frame with it */
    int map_size;
    /* the decoder: the picture and palette of frame `cur` (-1: before the first) */
    int cur;
    uint32_t next_pos;
    uint8_t pix[MW * MH];
    uint32_t pal[256];
    /* tracking */
    int shown;              /* the frame matched last, -1: none since the file was opened */
    int dropped;            /* the picture moved too far from the frame: nothing until the next exact match */
} Anim;

static char g_dir[1024];
static volatile int g_enabled = 1;
static Anim *g_anim;
static uint8_t g_keep[MW * MH];
static uint8_t g_last_pix[MW * MH];
static uint32_t g_last_pal[256];
static int g_last_valid;
static HostMovie g_movie, *g_last_result;

void movies_init(const char *dir)
{
    snprintf(g_dir, sizeof g_dir, "%s", dir != NULL ? dir : "");
    if (g_dir[0] && !host_is_dir(g_dir)) g_dir[0] = '\0';
    if (g_dir[0]) rt_log("movies: %s", g_dir);
}

void movies_set_enabled(int on)
{
    g_enabled = on;
}

int movies_available(void)
{
    return g_dir[0] != '\0';
}

/* ---- the animation decoder (as tools/fli.py) -------------------------------------------------------- */
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint32_t rd16(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

/* every reader checks its bounds: `p` moves through d[0..end) and a short chunk ends the decoding quietly */
#define NEED(n)            \
    do {                   \
        if (p + (n) > end) return; \
    } while (0)

static void chunk_colour(const uint8_t *p, const uint8_t *end, uint32_t *pal)
{
    uint32_t packets, i = 0, k, n;
    NEED(2);
    packets = rd16(p);
    p += 2;
    while (packets-- > 0) {
        NEED(2);
        i += p[0];
        n = p[1] ? p[1] : 256u;
        p += 2;
        NEED(3 * n);
        for (k = 0; k < n; k++, p += 3) {
            /* 6-bit VGA values, widened as vga.c does */
            uint32_t r = p[0] & 63u, g = p[1] & 63u, b = p[2] & 63u;
            pal[(i + k) & 255u] = (((r << 2) | (r >> 4)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((b << 2) | (b >> 4));
        }
        i += n;
    }
}

static void chunk_brun(const uint8_t *p, const uint8_t *end, uint8_t *pix)
{
    int y;
    for (y = 0; y < MH; y++) {
        int x = 0;
        NEED(1);
        p++; /* the packet count: not reliable, the line is decoded to its width */
        while (x < MW) {
            int n;
            NEED(2);
            n = (int8_t)*p++;
            if (n >= 0) {
                if (x + n > MW) return;
                memset(pix + y * MW + x, *p++, (size_t)n);
            } else {
                n = -n;
                if (x + n > MW) return;
                NEED(n);
                memcpy(pix + y * MW + x, p, (size_t)n);
                p += n;
            }
            x += n;
        }
    }
}

static void chunk_lc(const uint8_t *p, const uint8_t *end, uint8_t *pix)
{
    uint32_t y, lines;
    NEED(4);
    y = rd16(p);
    lines = rd16(p + 2);
    p += 4;
    for (; lines > 0; lines--, y++) {
        uint32_t packets, x = 0;
        NEED(1);
        packets = *p++;
        if (y >= MH) return;
        while (packets-- > 0) {
            int n;
            NEED(2);
            x += p[0];
            n = (int8_t)p[1];
            p += 2;
            if (n >= 0) {
                NEED(n);
                if (x + (uint32_t)n > MW) return;
                memcpy(pix + y * MW + x, p, (size_t)n);
                p += n;
            } else {
                n = -n;
                NEED(1);
                if (x + (uint32_t)n > MW) return;
                memset(pix + y * MW + x, *p++, (size_t)n);
            }
            x += (uint32_t)n;
        }
    }
}

static void chunk_ss2(const uint8_t *p, const uint8_t *end, uint8_t *pix)
{
    uint32_t lines, y = 0;
    NEED(2);
    lines = rd16(p);
    p += 2;
    while (lines > 0) {
        uint32_t op, x = 0;
        NEED(2);
        op = rd16(p);
        p += 2;
        if ((op & 0xC000u) == 0xC000u) { /* skip lines */
            y += 0x10000u - op;
            continue;
        }
        if (y >= MH) return;
        if ((op & 0xC000u) == 0x8000u) { /* the last pixel of the line */
            pix[y * MW + MW - 1] = (uint8_t)op;
            continue;
        }
        while (op-- > 0) {
            int n, k;
            NEED(2);
            x += p[0];
            n = (int8_t)p[1];
            p += 2;
            if (n >= 0) {
                NEED(2 * n);
                if (x + 2u * (uint32_t)n > MW) return;
                memcpy(pix + y * MW + x, p, (size_t)(2 * n));
                p += 2 * n;
            } else {
                n = -n;
                NEED(2);
                if (x + 2u * (uint32_t)n > MW) return;
                for (k = 0; k < n; k++) {
                    pix[y * MW + x + 2u * (uint32_t)k] = p[0];
                    pix[y * MW + x + 2u * (uint32_t)k + 1u] = p[1];
                }
                p += 2;
            }
            x += 2u * (uint32_t)n;
        }
        y++;
        lines--;
    }
}

/* decodes the frame at `pos` into pix/pal; returns the position of the next frame, 0 at the end or on damage */
static uint32_t decode_frame(const uint8_t *d, size_t size, uint32_t pos, uint8_t *pix, uint32_t *pal)
{
    uint32_t fsize, chunks, p;
    if ((size_t)pos + 16u > size) return 0;
    fsize = rd32(d + pos);
    if (rd16(d + pos + 4) != 0xF1FAu) return 0;
    chunks = rd16(d + pos + 6);
    p = pos + 16u;
    if (chunks == 0) return fsize >= 16u ? pos + fsize : 0;
    while (chunks-- > 0) {
        uint32_t csize, type;
        const uint8_t *body, *end;
        if ((size_t)p + 6u > size) return 0;
        csize = rd32(d + p);
        type = rd16(d + p + 4);
        if (csize < 6u || (size_t)p + csize > size) return 0;
        body = d + p + 6;
        end = d + p + csize;
        switch (type) {
        case 4:
        case 11: /* both hold 6-bit values in these files */
            chunk_colour(body, end, pal);
            break;
        case 7:
            chunk_ss2(body, end, pix);
            break;
        case 12:
            chunk_lc(body, end, pix);
            break;
        case 13:
            memset(pix, 0, MW * MH);
            break;
        case 15:
            chunk_brun(body, end, pix);
            break;
        case 16:
            if (csize >= 6u + MW * MH) memcpy(pix, body, MW * MH);
            break;
        default:
            break;
        }
        p += csize;
    }
    return p; /* the frame's own size field is not always right: the next frame follows its last chunk */
}

/* ---- the index ---------------------------------------------------------------------------------------- */
static uint64_t hash_bytes(const uint8_t *p, size_t n)
{
    uint64_t h = 0x9E3779B97F4A7C15ull;
    size_t i;
    for (i = 0; i + 8 <= n; i += 8) {
        uint64_t v;
        memcpy(&v, p + i, 8);
        h = (h ^ v) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 29;
    }
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h ^ (h >> 32);
}

static void map_put(int *map, int size, const uint64_t *hashes, int frame)
{
    unsigned k = (unsigned)(hashes[frame] % (uint64_t)size);
    while (map[k] >= 0) {
        if (hashes[map[k]] == hashes[frame]) return; /* the first frame with this picture stays */
        k = (k + 1u) % (unsigned)size;
    }
    map[k] = frame;
}

/* the frame at or after `from` with this hash, else the first one; -1: none */
static int map_find(const Anim *a, const int *map, const uint64_t *hashes, uint64_t h, int from)
{
    unsigned k = (unsigned)(h % (uint64_t)a->map_size);
    int first = -1, i;
    while (map[k] >= 0) {
        if (hashes[map[k]] == h) {
            first = map[k];
            break;
        }
        k = (k + 1u) % (unsigned)a->map_size;
    }
    if (first < 0 || first >= from) return first;
    /* the animation moves forward: the same picture may come again later (a loop, a still) */
    for (i = from; i < a->count && i < from + 64; i++)
        if (hashes[i] == h) return i;
    return first;
}

static void anim_free(Anim *a)
{
    if (a == NULL) return;
    free(a->data);
    free(a->offset);
    free(a->hash_full);
    free(a->hash_top);
    free(a->map_full);
    free(a->map_top);
    free(a);
}

static void anim_rewind(Anim *a)
{
    a->cur = -1;
    a->next_pos = a->count > 0 ? a->offset[0] : 0;
    memset(a->pix, 0, sizeof a->pix);
    memset(a->pal, 0, sizeof a->pal);
}

/* the decoder at frame `frame` */
static int anim_seek(Anim *a, int frame)
{
    if (frame < 0 || frame >= a->count) return 0;
    if (frame < a->cur) anim_rewind(a);
    while (a->cur < frame) {
        uint32_t next = decode_frame(a->data, a->size, a->offset[a->cur + 1], a->pix, a->pal);
        if (next == 0) return 0;
        a->cur++;
    }
    return 1;
}

static Anim *anim_load(const char *host_path, const char *name, const char *movie)
{
    Anim *a;
    VFile *f = vfs_open(host_path, "rb");
    long n;
    uint32_t pos;
    int i, count;
    if (f == NULL) return NULL;
    n = vfs_seek(f, 0, SEEK_END);
    vfs_seek(f, 0, SEEK_SET);
    a = (Anim *)calloc(1, sizeof *a);
    if (a == NULL || n < 28 || (a->data = (uint8_t *)malloc((size_t)n)) == NULL ||
        vfs_read(f, a->data, (size_t)n) != (size_t)n) {
        vfs_close(f);
        anim_free(a);
        return NULL;
    }
    vfs_close(f);
    a->size = (size_t)n;
    count = (int)rd16(a->data + 6);
    if (rd16(a->data + 4) != 0xAF12u || rd16(a->data + 8) != MW || rd16(a->data + 10) != MH || count < 1) {
        anim_free(a);
        return NULL;
    }
    snprintf(a->name, sizeof a->name, "%s", name);
    snprintf(a->movie, sizeof a->movie, "%s", movie);
    a->map_size = count * 2 + 1;
    a->offset = (uint32_t *)calloc((size_t)count, sizeof *a->offset);
    a->hash_full = (uint64_t *)calloc((size_t)count, sizeof *a->hash_full);
    a->hash_top = (uint64_t *)calloc((size_t)count, sizeof *a->hash_top);
    a->map_full = (int *)malloc((size_t)a->map_size * sizeof(int));
    a->map_top = (int *)malloc((size_t)a->map_size * sizeof(int));
    if (!a->offset || !a->hash_full || !a->hash_top || !a->map_full || !a->map_top) {
        anim_free(a);
        return NULL;
    }
    for (i = 0; i < a->map_size; i++) a->map_full[i] = a->map_top[i] = -1;
    pos = rd32(a->data);
    for (i = 0; i < count && pos != 0; i++) {
        a->offset[i] = pos;
        pos = decode_frame(a->data, a->size, pos, a->pix, a->pal);
        if (pos == 0) break;
        a->count = i + 1;
        a->hash_full[i] = hash_bytes(a->pix, MW * MH);
        a->hash_top[i] = hash_bytes(a->pix, MW * TOP_ROWS);
        map_put(a->map_full, a->map_size, a->hash_full, i);
        map_put(a->map_top, a->map_size, a->hash_top, i);
    }
    if (a->count < 1) {
        anim_free(a);
        return NULL;
    }
    anim_rewind(a);
    a->shown = -1;
    return a;
}

void movies_file_opened(const char *host_path)
{
    const char *base = host_path, *c;
    char name[16], file[32], real[260], movie[1100];
    size_t k;
    uint8_t head[12];
    VFile *f;
    if (!g_dir[0]) return;
    for (c = host_path; *c; c++)
        if (*c == '/' || *c == '\\') base = c + 1;
    for (k = 0; base[k] && base[k] != '.' && k + 1 < sizeof name; k++) name[k] = (char)toupper((unsigned char)base[k]);
    name[k] = '\0';
    if (base[k] != '.' || toupper((unsigned char)base[k + 1]) != 'D' || toupper((unsigned char)base[k + 2]) != 'A' ||
        toupper((unsigned char)base[k + 3]) != 'T' || base[k + 4] != '\0')
        return;
    /* only an animation file ends the animation before it: the game loads sprites and fonts in between */
    f = vfs_open(host_path, "rb");
    if (f == NULL) return;
    k = vfs_read(f, head, sizeof head);
    vfs_close(f);
    if (k != sizeof head || rd16(head + 4) != 0xAF12u) return;
    anim_free(g_anim);
    g_anim = NULL;
    g_last_valid = 0;
    /* American Revolt has its own versions of a few animations: NAME_AR.mp4 comes first for its files */
    real[0] = '\0';
    {
        char up[1100];
        size_t i;
        for (i = 0; host_path[i] && i + 1 < sizeof up; i++) up[i] = (char)toupper((unsigned char)host_path[i]);
        up[i] = '\0';
        if (strstr(up, "DATADISK") != NULL) {
            snprintf(file, sizeof file, "%s_AR.mp4", name);
            if (!host_find_name(g_dir, file, real, sizeof real)) real[0] = '\0';
        }
    }
    snprintf(file, sizeof file, "%s.mp4", name);
    if (real[0] == '\0' && !host_find_name(g_dir, file, real, sizeof real)) return;
    snprintf(movie, sizeof movie, "%s/%s", g_dir, real);
    g_anim = anim_load(host_path, name, movie);
    if (g_anim != NULL) {
        rt_log("movie: %s for %s (%d frames)", movie, name, g_anim->count);
        if (g_enabled) {
            /* the game plays it in a moment: the player opens the file and decodes the first frame now */
            HostMovie ahead;
            memset(&ahead, 0, sizeof ahead);
            ahead.path = g_anim->movie;
            ahead.name = g_anim->name;
            ahead.frame = -1;
            ahead.frames = g_anim->count;
            ahead.fade = 256;
            host_movie(&ahead);
        }
    }
}

/* ---- tracking ----------------------------------------------------------------------------------------- */
/* 256 when the game's colours are the frame's, less when they are the frame's darkened evenly, -1: other
 * colours.  Only the colours the picture uses count. */
static int palette_fade(const uint8_t *pix, const uint32_t *game, const uint32_t *anim)
{
    uint8_t used[256];
    uint32_t gs = 0, as = 0;
    int i, same = 1, fade;
    memset(used, 0, sizeof used);
    for (i = 0; i < MW * MH; i++) used[pix[i]] = 1;
    for (i = 0; i < 256; i++) {
        if (!used[i]) continue;
        if ((game[i] & 0xFFFFFFu) != (anim[i] & 0xFFFFFFu)) same = 0;
        gs += ((game[i] >> 16) & 255u) + ((game[i] >> 8) & 255u) + (game[i] & 255u);
        as += ((anim[i] >> 16) & 255u) + ((anim[i] >> 8) & 255u) + (anim[i] & 255u);
    }
    if (same) return 256;
    if (as == 0 || gs > as) return -1;
    fade = (int)((uint64_t)gs * 256u / as);
    for (i = 0; i < 256; i++) {
        int sh;
        if (!used[i]) continue;
        for (sh = 0; sh <= 16; sh += 8) {
            int g = (int)((game[i] >> sh) & 255u), a = (int)((anim[i] >> sh) & 255u) * fade / 256;
            if (g - a > 10 || a - g > 10) return -1;
        }
    }
    return fade;
}

const HostMovie *movies_track(const uint8_t *pixels, int w, int h, const uint32_t *palette)
{
    Anim *a = g_anim;
    int frame, exact = 1, fade, keep = 0, i;
    if (a == NULL || !g_enabled || w != MW || h != MH) {
        g_last_valid = 0;
        return NULL;
    }
    if (g_last_valid && memcmp(pixels, g_last_pix, MW * MH) == 0 && memcmp(palette, g_last_pal, sizeof g_last_pal) == 0)
        return g_last_result;
    memcpy(g_last_pix, pixels, MW * MH);
    memcpy(g_last_pal, palette, sizeof g_last_pal);
    g_last_valid = 1;
    g_last_result = NULL;

    frame = map_find(a, a->map_full, a->hash_full, hash_bytes(pixels, MW * MH), a->shown < 0 ? 0 : a->shown);
    if (frame < 0) {
        exact = 0;
        frame = map_find(a, a->map_top, a->hash_top, hash_bytes(pixels, MW * TOP_ROWS), a->shown < 0 ? 0 : a->shown);
    }
    if (frame < 0) {
        /* no frame of the animation: is it still mostly the frame shown last? */
        if (a->shown < 0 || a->dropped) return NULL;
        frame = a->shown;
    } else {
        a->dropped = 0;
    }
    if (!anim_seek(a, frame)) return NULL;
    if (!exact) {
        for (i = 0; i < MW * MH; i++) {
            g_keep[i] = (uint8_t)(pixels[i] != a->pix[i]);
            keep += g_keep[i];
        }
        if (keep > STICKY_MAX) {
            a->dropped = 1;
            return NULL;
        }
    }
    /* the colours of the frame's picture: the pixels the game drew over it may use others */
    fade = palette_fade(keep > 0 ? a->pix : pixels, palette, a->pal);
    if (fade < 0) {
        if (!exact && a->shown == frame) a->dropped = 1;
        return NULL;
    }
    a->shown = frame;
    g_movie.path = a->movie;
    g_movie.name = a->name;
    g_movie.frame = frame;
    g_movie.frames = a->count;
    g_movie.fade = fade;
    g_movie.keep = keep > 0 ? g_keep : NULL;
    g_movie.keep_count = keep;
    g_last_result = &g_movie;
    return g_last_result;
}
