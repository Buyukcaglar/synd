/* wide.c - the widescreen mission view.
 *
 * A mission is drawn 640x400 (shown in the 640x480 screen with 40 empty lines above and below): the agents'
 * panel, 128 pixels, and the view of the city, 512 pixels: 16 x 25 cells of 32 x 16 pixels.  The game's drawing
 * code is written for exactly that size (a tile cache of 16 x 25 cells, rows of 80 bytes, unrolled copies), so
 * it cannot simply be told to draw more.  Instead the game draws more than once:
 *
 *   - Every frame, when the game has finished its picture in its off-screen buffer and is about to copy it to
 *     the screen (hook 1), the game's own functions draw the view again with the camera some cells to the
 *     left and to the right: the tiles, the people and things, and the numbers over the player's agents (with
 *     the arguments the game gave that function itself, hook 3).  From those pictures only the columns beside the game's view are kept: the
 *     "strips".  Before that the program's memory and registers are saved, and afterwards put back, with the
 *     interrupts held off meanwhile: for the game these extra pictures never happened.
 *   - The picture presented is panel + left strip + the game's own view (taken from the screen, so with its
 *     pointer and everything else it draws there) + right strip, without the empty lines: (640 + 32 * extra)
 *     x 400 square pixels.
 *   - The game still believes in a view 512 pixels wide: its "window" lies somewhere in the wide view, `g_s`
 *     cells from the left.  The pointer is mapped into that window.  When the pointer leaves the window, the
 *     window follows: the game's camera is moved by whole cells (hook 2, between two frames), and since the
 *     strips move the other way the picture stays where it is.  At the right edge of the wide view the
 *     pointer is at the right edge of the window, so the game scrolls as always.
 *
 * The camera is two map coordinates in half tiles; one cell to the right is x + 1, y - 1.
 *
 * The functions and variables are those of SYNDICAT/MAIN.EXE; tools/find_wide.py finds them in the other
 * programs and prints the table below and the --hook options of tools/gen_all.py. */
#include "wide.h"

#include <stdlib.h>
#include <string.h>

#include "../rt/rt.h"

#define CELL 32         /* a cell is 32 x 16 pixels */
#define PANEL_W 128
#define VIEW_W 512      /* 16 cells */
#define VIEW_CELLS 16
#define VIEW_ROWS 25
#define ROWS 400
#define TOP 40          /* the picture's first line on the 640x480 screen */
#define STRIDE 80       /* bytes in a line of the off-screen buffer (4 planes, one after the other) */
#define PLANE 0x7d00u   /* STRIDE * ROWS */
#define MAX_EXTRA 16    /* cells added: one more picture on each side gives at most a whole view */
#define IMAGE_BASE 0x00400000u
#define MARGIN 256u     /* saved around the buffer and the cache: the game's drawing writes a few bytes past them */
#define SAVED (4u * PLANE + 2u * MARGIN)

typedef struct WideMap {
    const RtModuleDef *def;
    RtFn cells;   /* copies the changed cells of the tile cache to the buffer */
    RtFn sprites; /* draws the people, vehicles and objects into the buffer */
    RtFn row;     /* (x, y, cells, ring x, row): draws one row of the tile cache */
    RtFn dirty;   /* marks every cell as changed */
    RtFn labels;  /* (first agent, chosen agent): draws the numbers over the player's agents */
    uint32_t cam_x, cam_y;   /* words: the map position of the view's top corner */
    uint32_t ring_x, ring_y; /* where the tile cache starts (it is scrolled as a ring) */
    uint32_t buffer, cache;  /* pointers to the off-screen buffer and the tile cache */
    uint32_t min_x, min_y, max_x, max_y; /* words: how far the camera may go */
} WideMap;

#define MODULE(m, a, b, c, d, e) \
    extern const RtModuleDef m##_module; \
    void m##_##a(void); \
    void m##_##b(void); \
    void m##_##c(void); \
    void m##_##d(void); \
    void m##_##e(void);
MODULE(syn_main, 40df10, 40d450, 438842, 40d180, 40dcb0)
MODULE(syn_smain, 40df00, 40d440, 438732, 40d170, 40dca0)
MODULE(syn_gmain, 40df00, 40d440, 438732, 40d170, 40dca0)
MODULE(ar_main, 40de90, 40d4c0, 43a042, 40d1b0, 40dc30)
MODULE(ar_smain, 40dea0, 40d4d0, 439fc2, 40d1c0, 40dc40)
MODULE(ar_gmain, 40dea0, 40d4d0, 439fc2, 40d1c0, 40dc40)

static const WideMap MAPS[] = {
    {&syn_main_module, syn_main_40df10, syn_main_40d450, syn_main_438842, syn_main_40d180, syn_main_40dcb0,
     0x470000u, 0x470002u, 0x450ab8u, 0x450ab4u, 0x445368u, 0x445370u, 0x48be32u, 0x48be34u, 0x48be36u, 0x48be38u},
    {&syn_smain_module, syn_smain_40df00, syn_smain_40d440, syn_smain_438732, syn_smain_40d170, syn_smain_40dca0,
     0x470000u, 0x470002u, 0x44e2b0u, 0x44e2acu, 0x442b60u, 0x442b68u, 0x48be32u, 0x48be34u, 0x48be36u, 0x48be38u},
    {&syn_gmain_module, syn_gmain_40df00, syn_gmain_40d440, syn_gmain_438732, syn_gmain_40d170, syn_gmain_40dca0,
     0x470000u, 0x470002u, 0x44e314u, 0x44e310u, 0x442bc4u, 0x442bccu, 0x48be32u, 0x48be34u, 0x48be36u, 0x48be38u},
    {&ar_main_module, ar_main_40de90, ar_main_40d4c0, ar_main_43a042, ar_main_40d1b0, ar_main_40dc30,
     0x480000u, 0x480002u, 0x463ba0u, 0x463b9cu, 0x455338u, 0x455340u, 0x49be32u, 0x49be34u, 0x49be36u, 0x49be38u},
    {&ar_smain_module, ar_smain_40dea0, ar_smain_40d4d0, ar_smain_439fc2, ar_smain_40d1c0, ar_smain_40dc40,
     0x480000u, 0x480002u, 0x461290u, 0x46128cu, 0x452a28u, 0x452a30u, 0x49be32u, 0x49be34u, 0x49be36u, 0x49be38u},
    {&ar_gmain_module, ar_gmain_40dea0, ar_gmain_40d4d0, ar_gmain_439fc2, ar_gmain_40d1c0, ar_gmain_40dc40,
     0x480000u, 0x480002u, 0x4612f8u, 0x4612f4u, 0x452a90u, 0x452a98u, 0x49be32u, 0x49be34u, 0x49be36u, 0x49be38u},
};

/* the columns beside the game's view, as the 16 colours of the planar screen */
typedef struct Strips {
    int extra, s; /* the picture is 640 + 32 * extra wide; the game's view starts s cells into the wide view */
    /* the left one has 8 more columns: the first is put over the first column of the game's view, where the
     * game draws the black line that ends the panel */
    uint8_t left[(MAX_EXTRA * CELL + 8) * ROWS], right[MAX_EXTRA * CELL * ROWS];
} Strips;

static volatile int g_aw, g_ah; /* the shape wanted (rt_set_wide); 0: off */
static volatile int g_fx = 32768; /* the pointer, as the front end gave it */
static volatile int g_active;   /* a mission is presented wide */
static volatile int g_extra, g_s;
static Strips g_strips[2];
static int g_shown;     /* which of them belongs to the picture on the screen */
static int g_have_next; /* the other one belongs to the picture the game is copying to the screen */
static int g_pending;   /* cells to move the game's window by, at hook 2 */
static int g_busy;      /* drawing a strip: the hooks are the game's own functions, called by this file */
static uint8_t g_out[HOST_WIDE_MAX_W * ROWS];

static uint32_t g_label_args[2]; /* what the game gave its agent numbers function last (hook 3) */
static int g_label_known;

static uint8_t *g_save;
static uint32_t g_save_size;
static Cpu g_save_regs;
static int g_save_irq;

/* ---- the extra pictures ---------------------------------------------------------------------------------- */

static int extra_wanted(void)
{
    int aw = g_aw, ah = g_ah, w, extra;
    if (aw <= 0 || ah <= 0) return -1;
    w = (int)((long long)ROWS * aw / ah);
    extra = (w - 640) / CELL; /* never wider than the shape: it is filled top to bottom */
    if (extra < 0) extra = 0;
    if (extra > MAX_EXTRA) extra = MAX_EXTRA;
    return extra;
}

static int buffers_ok(const WideMap *m)
{
    uint32_t b = RD32(m->buffer), c = RD32(m->cache), top = rt_image_top();
    return top > IMAGE_BASE && top - IMAGE_BASE <= (16u << 20) && b >= 0x1000u && c >= 0x1000u &&
           b <= RT_MEM_SIZE - SAVED && c <= RT_MEM_SIZE - SAVED;
}

/* what the game's drawing functions change: the program's own memory (its variables and stack), the buffer
 * and the tile cache, and the registers */
static int save_state(const WideMap *m)
{
    uint32_t image = rt_image_top() - IMAGE_BASE, size = image + 2u * SAVED;
    if (g_save_size != size) {
        uint8_t *p = (uint8_t *)realloc(g_save, size);
        if (p == NULL) return 0;
        g_save = p;
        g_save_size = size;
    }
    memcpy(g_save, M + IMAGE_BASE, image);
    memcpy(g_save + image, M + RD32(m->buffer) - MARGIN, SAVED);
    memcpy(g_save + image + SAVED, M + RD32(m->cache) - MARGIN, SAVED);
    g_save_regs = R;
    g_save_irq = rt_in_irq;
    rt_in_irq = 1; /* no interrupt handler of the game runs meanwhile (rt_poll) */
    g_busy = 1;
    return 1;
}

static void restore_state(const WideMap *m)
{
    uint32_t image = g_save_size - 2u * SAVED;
    memcpy(M + IMAGE_BASE, g_save, image); /* first: the two pointers are in it */
    memcpy(M + RD32(m->buffer) - MARGIN, g_save + image, SAVED);
    memcpy(M + RD32(m->cache) - MARGIN, g_save + image + SAVED, SAVED);
    R = g_save_regs;
    rt_in_irq = g_save_irq;
    g_busy = 0;
}

static void call(RtFn fn)
{
    PUSH32(0u); /* the return address, which the function takes off again */
    fn();
}

/* whether a view there stays inside the map's tables (the game's own limits are much narrower) */
static int map_ok(int x, int y)
{
    return x >= 0 && y >= 0 && x <= 200 && y <= 200;
}

/* moves the camera `d` cells to the right and draws the tile cache for it, as the game does when it jumps
 * to a place */
static void move_camera(const WideMap *m, int d)
{
    int x = (int16_t)RD16(m->cam_x) + d, y = (int16_t)RD16(m->cam_y) - d, i;
    WR16(m->cam_x, (uint32_t)x & 0xFFFFu);
    WR16(m->cam_y, (uint32_t)y & 0xFFFFu);
    WR32(m->ring_x, 0u);
    WR32(m->ring_y, 0u);
    for (i = 0; i < VIEW_ROWS; i++) {
        PUSH32((uint32_t)i);
        PUSH32(0u);
        PUSH32(VIEW_CELLS);
        PUSH32((uint32_t)(y + i));
        PUSH32((uint32_t)(x + i));
        call(m->row);
        R.esp += 20u;
    }
    call(m->dirty);
}

/* the view's cells first .. first + count - 1 of the buffer and `more` bytes (8 columns each), as colours */
static void grab(const WideMap *m, int first, int count, int more, uint8_t *out)
{
    const uint8_t *p = M + RD32(m->buffer);
    int y, b, bit, bytes = count * (CELL / 8) + more;
    for (y = 0; y < ROWS; y++) {
        const uint8_t *row = p + y * STRIDE + PANEL_W / 8 + first * (CELL / 8);
        for (b = 0; b < bytes; b++) {
            unsigned p0 = row[b], p1 = row[b + PLANE], p2 = row[b + 2u * PLANE], p3 = row[b + 3u * PLANE];
            for (bit = 7; bit >= 0; bit--)
                *out++ = (uint8_t)(((p0 >> bit) & 1u) | (((p1 >> bit) & 1u) << 1) | (((p2 >> bit) & 1u) << 2) |
                                   (((p3 >> bit) & 1u) << 3));
        }
    }
}

/* the view `d` cells to the right of the game's, of which cells first.. are kept */
static void strip(const WideMap *m, int d, int first, int count, int more, uint8_t *out)
{
    int x = (int16_t)RD16(m->cam_x) + d, y = (int16_t)RD16(m->cam_y) - d;
    if (!map_ok(x, y) || !save_state(m)) {
        memset(out, 0, (size_t)(count * CELL + more * 8) * ROWS);
        return;
    }
    move_camera(m, d);
    call(m->cells);
    call(m->sprites);
    if (g_label_known) {
        PUSH32(g_label_args[1]);
        PUSH32(g_label_args[0]);
        call(m->labels);
        R.esp += 8u;
    }
    grab(m, first, count, more, out);
    restore_state(m);
}

#ifdef RT_TRACE_CALLS
/* development: SYN_WIDE_CHECK=1 compares the whole guest memory before and after the extra pictures */
static uint8_t *g_check;
static void check_begin(void)
{
    static int on = -1;
    if (on < 0) on = getenv("SYN_WIDE_CHECK") != NULL;
    if (!on) return;
    if (g_check == NULL) g_check = (uint8_t *)malloc(RT_MEM_SIZE);
    if (g_check != NULL) memcpy(g_check, M, RT_MEM_SIZE);
}
static void check_end(void)
{
    static int reported;
    uint32_t a, n = 0, first = 0, last = 0;
    if (g_check == NULL) return;
    if (memcmp(g_check, M, RT_MEM_SIZE) == 0) return;
    for (a = 0; a < RT_MEM_SIZE; a++)
        if (g_check[a] != M[a]) {
            if (n++ == 0) first = a;
            last = a;
        }
    if (reported++ < 20)
        rt_log("wide: %u bytes of memory changed by the extra pictures, %08x to %08x (the image ends at %08x)", n,
               first, last, rt_image_top());
}
#else
#define check_begin() ((void)0)
#define check_end() ((void)0)
#endif

static void flip(void)
{
    if (g_have_next) {
        g_shown = !g_shown;
        g_have_next = 0;
    }
}

/* hook 1: the buffer holds the finished picture; the game is about to copy it to the screen */
static void on_update(const WideMap *m)
{
    int extra = extra_wanted(), s = g_s;
    Strips *n;
    if (extra < 0 || !buffers_ok(m)) {
        g_active = 0;
        g_have_next = 0;
        g_pending = 0;
        return;
    }
    if (!g_active) {
        s = extra / 2; /* the game's view in the middle: what it centres is in the middle */
    } else if (extra != g_extra) {
        s += (extra - g_extra) / 2;
        if (s < 0) s = 0;
        if (s > extra) s = extra;
    }
    g_extra = extra;
    g_s = s;
    if (rt_verbose >= 2) {
        static int lx, ly, ls;
        int x = (int16_t)RD16(m->cam_x), y = (int16_t)RD16(m->cam_y);
        if (x != lx || y != ly || s != ls)
            rt_log("wide: camera %d,%d (limits %d,%d to %d,%d), window at cell %d of %d, pointer %d", x, y,
                   (int16_t)RD16(m->min_x), (int16_t)RD16(m->min_y), (int16_t)RD16(m->max_x), (int16_t)RD16(m->max_y),
                   s, extra, (int)((long long)g_fx * (640 + CELL * extra) >> 16));
        lx = x, ly = y, ls = s;
    }
    flip(); /* the picture before never came to hook 2 */
    n = &g_strips[!g_shown];
    n->extra = extra;
    n->s = s;
    check_begin();
    if (s > 0) strip(m, -s, 0, s, 1, n->left);
    if (extra > s) strip(m, extra - s, VIEW_CELLS - (extra - s), extra - s, 0, n->right);
    check_end();
    g_have_next = 1;
    if (!g_active) {
        flip();
        g_active = 1;
        rt_log("wide: the mission view is %d x %d", 640 + CELL * extra, ROWS);
    }

    /* the window follows the pointer, which stays a cell away from the window's sides while it can: at a
     * side the game scrolls */
    g_pending = 0;
    if (extra > 0) {
        int px = (int)((long long)g_fx * (640 + CELL * extra) >> 16), v = px - PANEL_W, s2 = s, d;
        if (v >= 0) {
            if (v < CELL * s + CELL) s2 = v / CELL - 1;
            else if (v >= CELL * s + VIEW_W - CELL) s2 = (v - VIEW_W) / CELL + 2;
            if (s2 < 0) s2 = 0;
            if (s2 > extra) s2 = extra;
        }
        d = s2 - s;
        /* This may take the game's camera past the limits the game scrolls to, by at most `extra` cells: the
         * game's scrolling only compares with them, so from there it scrolls back in but not further out. */
        while (d != 0 && !map_ok((int16_t)RD16(m->cam_x) + d, (int16_t)RD16(m->cam_y) - d)) d += d > 0 ? -1 : 1;
        g_pending = d;
    }
}

/* hook 2: the picture is on the screen; the game begins to draw the next one */
static void on_cells(const WideMap *m)
{
    flip();
    if (g_active && g_pending != 0 && buffers_ok(m)) {
        Cpu regs = R;
        int irq = rt_in_irq;
        rt_in_irq = 1;
        g_busy = 1;
        move_camera(m, g_pending);
        g_busy = 0;
        rt_in_irq = irq;
        R = regs;
        g_s += g_pending;
    }
    g_pending = 0;
}

void rt_hook(int id)
{
    static const RtModuleDef *def;
    static const WideMap *map;
    const RtModuleDef *cur;
    if (g_busy) return;
    cur = rt_current_module();
    if (cur != def) {
        size_t i;
        def = cur;
        map = NULL;
        for (i = 0; i < sizeof MAPS / sizeof MAPS[0]; i++)
            if (MAPS[i].def == cur) map = &MAPS[i];
        g_active = 0;
        g_have_next = 0;
        g_pending = 0;
        g_label_known = 0;
    }
    if (map == NULL) return;
    if (id == 1) {
        on_update(map);
    } else if (id == 2) {
        on_cells(map);
    } else if (id == 3) { /* the agent numbers: its arguments, for the extra pictures */
        g_label_args[0] = RD32(R.esp + 4u);
        g_label_args[1] = RD32(R.esp + 8u);
        g_label_known = 1;
    }
}

/* ---- the picture and the pointer ------------------------------------------------------------------------- */

const uint8_t *wide_frame(const uint8_t *pixels, int *w, int *h)
{
    const Strips *st;
    uint8_t idx[16];
    int y, i, W, lw, rw;
    if (!g_active) return pixels;
    if (*w != 640 || *h != 480 || g_aw <= 0) { /* the mission is over, or the view was switched off */
        g_active = 0;
        g_have_next = 0;
        return pixels;
    }
    st = &g_strips[g_shown];
    W = 640 + CELL * st->extra;
    lw = CELL * st->s;
    rw = CELL * (st->extra - st->s);
    vga_colour_indices(idx);
    for (y = 0; y < ROWS; y++) {
        const uint8_t *src = pixels + (y + TOP) * 640, *l = st->left + y * (lw + 8), *r = st->right + y * rw;
        uint8_t *dst = g_out + y * W;
        memcpy(dst, src, PANEL_W);
        dst += PANEL_W;
        for (i = 0; i < lw; i++) dst[i] = idx[l[i]];
        memcpy(dst + lw, src + PANEL_W, VIEW_W);
        if (lw > 0) dst[lw] = idx[l[lw]];
        dst += lw + VIEW_W;
        for (i = 0; i < rw; i++) dst[i] = idx[r[i]];
    }
    *w = W;
    *h = ROWS;
    return g_out;
}

/* the pointer's x for the game: in the panel as it is, in the view inside the game's window */
static int map_x(int fx, int x)
{
    int px;
    g_fx = fx;
    if (!g_active) return x;
    px = (int)((long long)fx * (640 + CELL * g_extra) >> 16);
    if (px < PANEL_W) return px;
    x = px - CELL * g_s;
    if (x < PANEL_W) x = PANEL_W;
    /* at the game's right edge the game scrolls: only when the pointer is at the wide view's right edge, not
     * while the window is still on its way to the pointer */
    if (px < 638 + CELL * g_extra) {
        if (x > 637) x = 637;
    } else if (x > 639) {
        x = 639;
    }
    return x;
}

void rt_set_wide(int aw, int ah)
{
    if (aw <= 0 || ah <= 0) aw = ah = 0;
    g_ah = ah;
    g_aw = aw;
}

void wide_init(void)
{
    rt_mouse_map_x = map_x;
}
