/* wide.c - the widescreen and zoomed mission view.
 *
 * A mission is drawn 640x400 (shown in the 640x480 screen with 40 empty lines above and below): the agents'
 * panel, 128 pixels, and the view of the city, 512 pixels: 16 x 25 cells of 32 x 16 pixels.  The game's drawing
 * code is written for exactly that size (a tile cache of 16 x 25 cells, rows of 80 bytes, unrolled copies), so
 * it cannot simply be told to draw more.  Instead the game draws more than once:
 *
 *   - The front end says how much city it can show, in game pixels (rt_set_view: the space beside the panel
 *     divided by the zoom's pixel size).  The city view is then that size, in whole cells and rows of cells
 *     where it is larger than the game's view; where it is smaller (zoomed in) it is a part of the game's view.
 *   - Every frame, when the game has finished its picture in its off-screen buffer and is about to copy it to
 *     the screen (hook 1), the game's own functions draw the view again with the camera a whole view (16 cells,
 *     or 25 rows) or more to each side, as many times as the city view needs: the tiles, the people and things,
 *     and the numbers over the player's agents (with the arguments the game gave that function itself, hook 3).
 *     (With smooth motion this is done at hook 4 instead, after the game has drawn its picture: see below.)
 *     From those pictures the parts around the game's view are kept: the "strips".  Before that the program's
 *     memory and registers are saved, and after each picture put back, with the interrupts held off meanwhile:
 *     for the game these extra pictures never happened.
 *   - The picture presented is the panel (128 x 400) beside the city view: the strips around the game's own
 *     view, which is taken from the screen (so with its pointer and everything else it draws there).  Its first
 *     column, where the game draws the black line that ends the panel, comes from the view drawn to the left
 *     of it when the city view goes on there (that view is drawn far enough right to have it).
 *   - The game still believes in a view 512 x 400: its "window" lies somewhere in the city view, `g_s` cells
 *     from the left and `g_t` rows from the top.  The pointer is mapped into that window.  When the pointer
 *     leaves the window, the window follows: the game's camera is moved by whole cells and rows (hook 2, between
 *     two frames), and since the strips move the other way the picture stays where it is.  At an edge of the
 *     city view the pointer is at that edge of the window, so the game scrolls as always.
 *   - Zoomed in, the part of the game's view that is shown slides with the pointer, so that the pointer is at
 *     the window's edge exactly when it is at the edge of the picture.
 *
 * The camera is two map coordinates in half tiles; one cell to the right is x + 1, y - 1, one row down x + 1,
 * y + 1.
 *
 * The functions and variables are those of SYNDICAT/MAIN.EXE; tools/find_wide.py finds them in the other
 * programs and prints the table below and the --hook options of tools/gen_all.py. */
#include "wide.h"

#include <stdlib.h>
#include <string.h>

#include "../rt/host.h"
#include "../rt/rt.h"

#define CELL 32         /* a cell is 32 x 16 pixels */
#define ROW 16
#define PANEL_W 128
#define VIEW_W 512      /* 16 cells */
#define VIEW_CELLS 16
#define VIEW_ROWS 25
#define ROWS 400
#define TOP 40          /* the picture's first line on the 640x480 screen */
#define STRIDE 80       /* bytes in a line of the off-screen buffer (4 planes, one after the other) */
#define PLANE 0x7d00u   /* STRIDE * ROWS */
#define CITY_MAX_W (HOST_VIEW_MAX_W - PANEL_W)
#define CITY_MAX_H HOST_VIEW_MAX_H
#define LEGACY_MAX_W (HOST_WIDE_MAX_W - PANEL_W) /* rt_set_wide() keeps to the size it always had */
#define MIN_SHOWN 64    /* zoomed in, at least this much of the game's view is shown each way */
#define IMAGE_BASE 0x00400000u
#define MARGIN 256u     /* saved around the buffer and the cache: the game's drawing writes a few bytes past them */
#define SAVED (4u * PLANE + 2u * MARGIN)
#define SM_MX 64        /* smooth motion: the most the view moves over the city in a step (two cells, two rows); */
#define SM_MY 32        /* more is a jump, shown at once */
#define SM_OBJ_MAX 4096 /* objects on the map, at most (the game has about 1500 slots) */
#define SM_JUMP 512     /* a move of more than two tiles (1/256 tile units) is a jump: not shown in between */
#define REGION_W ((CITY_MAX_W > VIEW_W ? CITY_MAX_W : VIEW_W) + 2 * HOST_SMOOTH_MARGIN_W)
#define REGION_H ((CITY_MAX_H > ROWS ? CITY_MAX_H : ROWS) + 2 * HOST_SMOOTH_MARGIN_H)

typedef struct WideMap {
    const RtModuleDef *def;
    RtFn cells;   /* copies the changed cells of the tile cache to the buffer */
    RtFn sprites; /* draws the people, vehicles and objects into the buffer */
    RtFn row;     /* (x, y, cells, ring x, row): draws one row of the tile cache */
    RtFn dirty;   /* marks every cell as changed */
    RtFn labels;  /* (first agent, chosen agent): draws the numbers over the player's agents */
    RtFn pointer; /* draws the pointer into the buffer (for smooth motion: its shape) */
    uint32_t cam_x, cam_y;   /* words: the map position of the view's top corner */
    uint32_t ring_x, ring_y; /* where the tile cache starts (it is scrolled as a ring) */
    uint32_t buffer, cache;  /* pointers to the off-screen buffer and the tile cache */
    uint32_t min_x, min_y, max_x, max_y; /* words: how far the camera may go */
    uint32_t grid;           /* 128 x 128 words: the first object on each tile, as an offset from grid + 0x8000 */
    uint32_t mouse_x, mouse_y; /* words: the pointer's position */
    uint32_t shape;          /* the pointer's shape */
    uint32_t ptr_x, ptr_y;   /* words: where the pointer function drew it (its top left corner) */
    uint32_t rows;           /* the rows of tiles the sprites function looks at: pairs of words (see clip_rows) */
} WideMap;

#define MODULE(m, a, b, c, d, e, f) \
    extern const RtModuleDef m##_module; \
    void m##_##a(void); \
    void m##_##b(void); \
    void m##_##c(void); \
    void m##_##d(void); \
    void m##_##e(void); \
    void m##_##f(void);
MODULE(syn_main, 40df10, 40d450, 438842, 40d180, 40dcb0, 43165e)
MODULE(syn_smain, 40df00, 40d440, 438732, 40d170, 40dca0, 43154e)
MODULE(syn_gmain, 40df00, 40d440, 438732, 40d170, 40dca0, 43154e)
MODULE(ar_main, 40de90, 40d4c0, 43a042, 40d1b0, 40dc30, 432e5e)
MODULE(ar_smain, 40dea0, 40d4d0, 439fc2, 40d1c0, 40dc40, 432dde)
MODULE(ar_gmain, 40dea0, 40d4d0, 439fc2, 40d1c0, 40dc40, 432dde)

static const WideMap MAPS[] = {
    {&syn_main_module, syn_main_40df10, syn_main_40d450, syn_main_438842, syn_main_40d180, syn_main_40dcb0, syn_main_43165e,
     0x470000u, 0x470002u, 0x450ab8u, 0x450ab4u, 0x445368u, 0x445370u, 0x48be32u, 0x48be34u, 0x48be36u, 0x48be38u, 0x47010eu, 0x445390u, 0x445392u, 0x445324u, 0x44505cu, 0x445060u, 0x44a8bcu},
    {&syn_smain_module, syn_smain_40df00, syn_smain_40d440, syn_smain_438732, syn_smain_40d170, syn_smain_40dca0, syn_smain_43154e,
     0x470000u, 0x470002u, 0x44e2b0u, 0x44e2acu, 0x442b60u, 0x442b68u, 0x48be32u, 0x48be34u, 0x48be36u, 0x48be38u, 0x47010eu, 0x442b88u, 0x442b8au, 0x442b1cu, 0x442854u, 0x442858u, 0x4480b4u},
    {&syn_gmain_module, syn_gmain_40df00, syn_gmain_40d440, syn_gmain_438732, syn_gmain_40d170, syn_gmain_40dca0, syn_gmain_43154e,
     0x470000u, 0x470002u, 0x44e314u, 0x44e310u, 0x442bc4u, 0x442bccu, 0x48be32u, 0x48be34u, 0x48be36u, 0x48be38u, 0x47010eu, 0x442becu, 0x442beeu, 0x442b80u, 0x4428b8u, 0x4428bcu, 0x448118u},
    {&ar_main_module, ar_main_40de90, ar_main_40d4c0, ar_main_43a042, ar_main_40d1b0, ar_main_40dc30, ar_main_432e5e,
     0x480000u, 0x480002u, 0x463ba0u, 0x463b9cu, 0x455338u, 0x455340u, 0x49be32u, 0x49be34u, 0x49be36u, 0x49be38u, 0x48010eu, 0x455360u, 0x455362u, 0x4552f0u, 0x455020u, 0x455024u, 0x45f808u},
    {&ar_smain_module, ar_smain_40dea0, ar_smain_40d4d0, ar_smain_439fc2, ar_smain_40d1c0, ar_smain_40dc40, ar_smain_432dde,
     0x480000u, 0x480002u, 0x461290u, 0x46128cu, 0x452a28u, 0x452a30u, 0x49be32u, 0x49be34u, 0x49be36u, 0x49be38u, 0x48010eu, 0x452a50u, 0x452a52u, 0x4529e0u, 0x452710u, 0x452714u, 0x45cef8u},
    {&ar_gmain_module, ar_gmain_40dea0, ar_gmain_40d4d0, ar_gmain_439fc2, ar_gmain_40d1c0, ar_gmain_40dc40, ar_gmain_432dde,
     0x480000u, 0x480002u, 0x4612f8u, 0x4612f4u, 0x452a90u, 0x452a98u, 0x49be32u, 0x49be34u, 0x49be36u, 0x49be38u, 0x48010eu, 0x452ab8u, 0x452abau, 0x452a48u, 0x452778u, 0x45277cu, 0x45cf60u},
};

/* the shape of the city view: in each direction either larger than the game's view by whole cells (rows), with
 * the game's window `pos` of them in, or a part of the game's view (`crop`) */
typedef struct Layout {
    int cw, ch;             /* the city view, in pixels */
    int crop_x, crop_y;
    int ex, ey;             /* cells (rows) added, when not cropped */
} Layout;

/* the pictures around the game's view, as the 16 colours of the planar screen */
typedef struct Strips {
    Layout l;
    int x0, y0;           /* the region drawn starts this far from the game's view (pixels, <= 0) */
    int rw, rh;           /* and is this large: the city view, or the whole game's view in a cropped direction */
    int smooth;           /* drawn for smooth motion: a region around the city view, which is at sx0, sy0 of the */
    int sx0, sy0;         /* game's view; it holds the game's own view too (from its buffer, without the pointer) */
    uint8_t col0[ROWS];   /* the first column of the game's view, without the line that ends the panel */
    uint8_t pix[REGION_W * REGION_H];
} Strips;

static volatile int g_vw, g_vh, g_legacy; /* the city view wanted (rt_set_view, rt_set_wide); 0: off */
static volatile int g_fx = 32768, g_fy = 32768; /* the pointer, as the front end gave it */
static volatile int g_active;   /* a mission is presented wide */
static Layout g_l;              /* the layout of the latest strips */
static volatile int g_s, g_t;   /* the game's window: cells from the left, rows from the top */
static Strips g_strips[2];
static int g_shown;     /* which of them belongs to the picture on the screen */
static int g_have_next; /* the other one belongs to the picture the game is copying to the screen */
static int g_pend_c, g_pend_r; /* cells and rows to move the game's window by, at hook 2 */
static int g_busy;      /* drawing a strip: the hooks are the game's own functions, called by this file */
static uint8_t g_out[HOST_VIEW_MAX_W * (HOST_VIEW_MAX_H > ROWS ? HOST_VIEW_MAX_H : ROWS)];
/* the picture presented last: its size, its city view and, zoomed in, where the part shown lies */
static volatile int g_pw, g_ph, g_pcw, g_pch, g_pcx, g_pcy, g_pcrop_x, g_pcrop_y, g_presented;

static uint32_t g_label_args[2]; /* what the game gave its agent numbers function last (hook 3) */
static int g_label_known;

/* smooth motion (see sm_build) */
typedef struct SmObj {
    uint16_t off;         /* the object's slot: its offset from grid + 0x8000 */
    int16_t x, y, z;      /* its position (256 a tile) */
    uint8_t type;
} SmObj;
typedef struct SmMove {
    uint32_t a;           /* the object */
    int16_t x, y, z;      /* where it was at the step before */
    int16_t dx, dy, dz;   /* and how far it moved */
} SmMove;
static volatile int g_sm_want;  /* rt_set_smooth: the most pictures a step; 0 off */
static int g_sm_phases = 1;     /* as many as there is time for */
static volatile int g_sm_on;    /* the mission is presented as sets (wide_frame leaves it to sm_build) */
static volatile uint64_t g_sm_last_us; /* when the last set was presented */
static unsigned g_sm_serial;
static int g_sm_have;           /* a set before this one, with g_sm_l, g_sm_wx, g_sm_wy */
static Layout g_sm_l;
static int g_sm_wx, g_sm_wy;    /* where the city view was over the city (pixels of the city's picture) */
static SmObj g_sm_obj[2][SM_OBJ_MAX];
static int g_sm_nobj[2], g_sm_cur; /* g_sm_obj[g_sm_cur]: as drawn last; the other: the step before */
static SmMove g_sm_moves[SM_OBJ_MAX];
static int g_sm_nmoves;
static int g_sm_num, g_sm_den;  /* render(): the objects in between, at num / den of their move; den 0: as they are */
static int g_sm_between;        /* draw_strips(): only the views marked (sm_mark), the game's own too */
#define SM_VIEWS 16
static uint8_t g_sm_marks[SM_VIEWS][SM_VIEWS]; /* view (i, j) at [j + SM_VIEWS / 2][i + SM_VIEWS / 2] */
static Strips g_sm_tmp;         /* a picture in between */
static uint64_t g_sm_period = 50000u; /* the time between two steps (us) */
static uint64_t g_sm_prev_us;
static uint8_t g_sm_panel[PANEL_W * ROWS];
static uint8_t g_sm_out[HOST_SMOOTH_MAX_W * HOST_SMOOTH_MAX_H];
static uint32_t g_sm_cursor[72 * 64];
static HostMotion g_sm_motion;
static int g_sm_presenting;     /* host_present() of a set's picture: rt_view_motion() answers */

static uint8_t *g_save;
static uint32_t g_save_size;
static Cpu g_save_regs;
static int g_save_irq;

/* ---- the layout ------------------------------------------------------------------------------------------ */

static void axis(int want, int view, int unit, int max, int *len, int *crop, int *extra)
{
    if (want >= view) {
        *extra = (want - view) / unit;
        if (view + *extra * unit > max) *extra = (max - view) / unit;
        *len = view + *extra * unit;
        *crop = 0;
    } else {
        *len = want < MIN_SHOWN ? MIN_SHOWN : want;
        *extra = 0;
        *crop = 1;
    }
}

static int layout_wanted(Layout *l)
{
    int vw = g_vw, vh = g_vh;
    if (vw <= 0 || vh <= 0) return 0;
    axis(vw, VIEW_W, CELL, g_legacy ? LEGACY_MAX_W : CITY_MAX_W, &l->cw, &l->crop_x, &l->ex);
    axis(vh, ROWS, ROW, CITY_MAX_H, &l->ch, &l->crop_y, &l->ey);
    return 1;
}

/* ---- the extra pictures ---------------------------------------------------------------------------------- */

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

/* puts the saved state back; `done`: the extra pictures are over */
static void restore_state(const WideMap *m, int done)
{
    uint32_t image = g_save_size - 2u * SAVED;
    memcpy(M + IMAGE_BASE, g_save, image); /* first: the two pointers are in it */
    memcpy(M + RD32(m->buffer) - MARGIN, g_save + image, SAVED);
    memcpy(M + RD32(m->cache) - MARGIN, g_save + image + SAVED, SAVED);
    R = g_save_regs;
    if (done) {
        rt_in_irq = g_save_irq;
        g_busy = 0;
    }
}

static void call(RtFn fn)
{
    PUSH32(0u); /* the return address, which the function takes off again */
    fn();
}

/* whether the game's own view can be moved there, all of it on the map (the game's own limits are much
 * narrower): the map is 128 x 128 tiles, 0..255 in half tiles each way, and a view reads x..x + 40 and
 * y - 16..y + 24 of it.  The extra views may go off the map: what they show there is blackened. */
static int map_ok(int x, int y)
{
    return x >= 0 && y >= 16 && x <= 255 - 40 && y <= 255 - 24;
}

/* moves the camera `dc` cells to the right and `dr` rows down and draws the tile cache for it, as the game does
 * when it jumps to a place */
static void move_camera(const WideMap *m, int dc, int dr)
{
    int x = (int16_t)RD16(m->cam_x) + dc + dr, y = (int16_t)RD16(m->cam_y) - dc + dr, i;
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

/* pixels x..x+w-1 (multiples of 8) of the view's lines y..y+h-1 in the buffer, as colours */
static void grab(const WideMap *m, int x, int y, int w, int h, uint8_t *out, int ostride)
{
    const uint8_t *p = M + RD32(m->buffer);
    int r, b, bit, bytes = w / 8;
    for (r = 0; r < h; r++) {
        const uint8_t *row = p + (y + r) * STRIDE + (PANEL_W + x) / 8;
        uint8_t *o = out + (size_t)r * (size_t)ostride;
        for (b = 0; b < bytes; b++) {
            unsigned p0 = row[b], p1 = row[b + PLANE], p2 = row[b + 2u * PLANE], p3 = row[b + 3u * PLANE];
            for (bit = 7; bit >= 0; bit--)
                *o++ = (uint8_t)(((p0 >> bit) & 1u) | (((p1 >> bit) & 1u) << 1) | (((p2 >> bit) & 1u) << 2) |
                                 (((p3 >> bit) & 1u) << 3));
        }
    }
}

static int div_floor(int a, int b)
{
    return a >= 0 ? a / b : -((-a + b - 1) / b);
}

static void fill(Strips *n, int x, int y, int w, int h)
{
    int r;
    for (r = 0; r < h; r++) memset(n->pix + (size_t)(y - n->y0 + r) * (size_t)n->rw + (x - n->x0), 0, (size_t)w);
}

/* The sprites function goes through the objects of the view's tiles in rows: a table gives for each row where it
 * starts (in tiles from the start of the row before; -1 ends the table) and how many tiles it has, each one to the
 * right of and above the last.  It checks that a row starts on the map (6 rows or more from its top), but not that
 * it stays there: near the top a row runs past the start of the grid into the variables before it (the camera's
 * place is one).  The game's own camera never goes where those are not 0; the extra views do, and anything can come
 * of an "object" there, up to a sprite the game has no code for (issue #2 of the public repository).  So the rows
 * are cut where the map ends.  The table is in the program's memory: it is put back with the rest. */
static void clip_rows(const WideMap *m)
{
    int x = (int16_t)RD16(m->cam_x), y = (int16_t)RD16(m->cam_y), i;
    int at = div_floor(x, 2) + div_floor(y, 2) * 128; /* the row's first tile, as an index of the grid */
    for (i = 0; i < 64; i++) {
        uint32_t e = m->rows + 4u * (uint32_t)i;
        int step = (int16_t)RD16(e), n = (int16_t)RD16(e + 2u), fit;
        if (step == -1) break;
        at += step;
        fit = at < 0 ? 0 : at / 127 + 1; /* a tile further is 127 words before the last */
        if (n > fit) WR16(e + 2u, (uint32_t)fit);
    }
}

/* draws the view `dc` cells to the right of the game's and `dr` rows down; 0 when it would leave the map */
static int render(const WideMap *m, int dc, int dr, int *saved)
{
    int x = (int16_t)RD16(m->cam_x) + dc + dr, y = (int16_t)RD16(m->cam_y) - dc + dr;
    if (*saved) restore_state(m, 0); /* the camera and the cache as the game left them */
    if (x < -256 || y < -256 || x > 511 || y > 511 || (!*saved && !save_state(m))) return 0;
    *saved = 1;
    move_camera(m, dc, dr);
    if (g_sm_den > 0) { /* smooth motion: the people and things where they are in between (put back with the rest) */
        int i;
        for (i = 0; i < g_sm_nmoves; i++) {
            const SmMove *v = &g_sm_moves[i];
            WR16(v->a + 4u, (uint32_t)(v->x + v->dx * g_sm_num / g_sm_den) & 0xFFFFu);
            WR16(v->a + 6u, (uint32_t)(v->y + v->dy * g_sm_num / g_sm_den) & 0xFFFFu);
            WR16(v->a + 8u, (uint32_t)(v->z + v->dz * g_sm_num / g_sm_den) & 0xFFFFu);
        }
    }
    call(m->cells);
    clip_rows(m);
    call(m->sprites);
    if (g_label_known) {
        PUSH32(g_label_args[1]);
        PUSH32(g_label_args[0]);
        call(m->labels);
        R.esp += 8u;
    }
    return 1;
}

/* the game's camera while the extra views are drawn (render() moves the one in memory) */
static int g_cam_x, g_cam_y;

/* whether the cell `c` cells right of the game's window and `r` rows down is on the map */
static int cell_on_map(int c, int r)
{
    int x = g_cam_x + c + r, y = g_cam_y - c + r;
    return x >= 0 && y >= 0 && x <= 255 && y <= 255;
}

/* the first column of the game's view, from the view drawn last (`dc`, `dr`) where it has it and not as its own
 * first column, which the game blackens before hook 1 */
static void take_col0(const WideMap *m, Strips *n, int dc, int dr, uint8_t *have)
{
    int r0 = dr > 0 ? dr : 0, r1 = dr + VIEW_ROWS < VIEW_ROWS ? dr + VIEW_ROWS : VIEW_ROWS, y;
    uint8_t px[8];
    if (dc >= 0 || dc + VIEW_CELLS <= 0) return;
    for (y = r0 * ROW; y < r1 * ROW; y++) {
        if (have[y]) continue;
        grab(m, -dc * CELL, y - dr * ROW, 8, 1, px, 8);
        n->col0[y] = cell_on_map(0, y / ROW) ? px[0] : 0;
        have[y] = 1;
    }
}

/* cells c0..c1-1, rows r0..r1-1 of the region from the view `dc` cells right and `dr` rows down; the cells off
 * the map black (the view there shows whatever the map's table wraps to) */
static void draw_part(const WideMap *m, Strips *n, int dc, int dr, int c0, int c1, int r0, int r1, int *saved,
                      uint8_t *have)
{
    int c, r, any = 0;
    for (r = r0; r < r1 && !any; r++)
        for (c = c0; c < c1 && !any; c++) any = cell_on_map(c, r);
    if (!any || !render(m, dc, dr, saved)) {
        fill(n, c0 * CELL, r0 * ROW, (c1 - c0) * CELL, (r1 - r0) * ROW);
        return;
    }
    grab(m, (c0 - dc) * CELL, (r0 - dr) * ROW, (c1 - c0) * CELL, (r1 - r0) * ROW,
         n->pix + (size_t)(r0 * ROW - n->y0) * (size_t)n->rw + (c0 * CELL - n->x0), n->rw);
    for (r = r0; r < r1; r++)
        for (c = c0; c < c1; c++)
            if (!cell_on_map(c, r)) fill(n, c * CELL, r * ROW, CELL, ROW);
    take_col0(m, n, dc, dr, have);
}

/* every view the region needs besides the game's own: view (i, j) is i views to the right and j down */
static int sm_marked(int i, int j)
{
    i += SM_VIEWS / 2;
    j += SM_VIEWS / 2;
    return i >= 0 && j >= 0 && i < SM_VIEWS && j < SM_VIEWS && g_sm_marks[j][i];
}

static void draw_strips(const WideMap *m, Strips *n)
{
    int i0 = div_floor(n->x0, VIEW_W), i1 = div_floor(n->x0 + n->rw - 1, VIEW_W);
    int j0 = div_floor(n->y0, ROWS), j1 = div_floor(n->y0 + n->rh - 1, ROWS);
    int i, j, saved = 0, y;
    uint8_t have[ROWS]; /* lines of the game's first column found */
    memset(have, 0, sizeof have);
    g_cam_x = (int16_t)RD16(m->cam_x);
    g_cam_y = (int16_t)RD16(m->cam_y);
    for (j = j0; j <= j1; j++) {
        for (i = i0; i <= i1; i++) {
            int xa = n->x0 > i * VIEW_W ? n->x0 : i * VIEW_W, xb = n->x0 + n->rw < (i + 1) * VIEW_W ? n->x0 + n->rw : (i + 1) * VIEW_W;
            int ya = n->y0 > j * ROWS ? n->y0 : j * ROWS, yb = n->y0 + n->rh < (j + 1) * ROWS ? n->y0 + n->rh : (j + 1) * ROWS;
            int c0 = div_floor(xa, CELL), c1 = div_floor(xb, CELL), dc = i * VIEW_CELLS;
            if (g_sm_between ? !sm_marked(i, j) : (i == 0 && j == 0)) continue;
            if (xa >= xb || ya >= yb) continue;
            if (i == -1 && j == 0) dc = c0; /* as far right as it can: then it has the game's first column too */
            draw_part(m, n, dc, j * VIEW_ROWS, c0, c1, div_floor(ya, ROW), div_floor(yb, ROW), &saved, have);
        }
    }
    if (n->x0 < 0 && !g_sm_between) { /* the game's first column, when the view on its left was a whole one */
        int ya = n->y0 > 0 ? n->y0 : 0, yb = n->y0 + n->rh < ROWS ? n->y0 + n->rh : ROWS;
        for (y = ya; y < yb; y++)
            if (!have[y]) break;
        if (y < yb) {
            if (render(m, -1, 0, &saved))
                take_col0(m, n, -1, 0, have);
            else
                memset(n->col0, 0, sizeof n->col0);
        }
    }
    if (saved) restore_state(m, 1);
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

/* the window's new place (cells or rows from the start of the city view) for the pointer at `p` pixels from
 * that start: it keeps a unit away from the window's sides while it can; at a side the game scrolls */
static int follow(int p, int pos, int unit, int view, int extra)
{
    int to = pos;
    if (p < unit * pos + unit) to = p / unit - 1;
    else if (p >= unit * pos + view - unit) to = (p - view) / unit + 2;
    if (to < 0) to = 0;
    if (to > extra) to = extra;
    return to;
}

/* after a zoom, the window's new place on one axis (cells or rows from the start of the city view), so that the
 * spot of the city under the pointer stays under it: the front end shows the new city view as wide (or high) on
 * the screen as the old one, so the pointer is at the same fraction of it */
static int anchor(int horizontal, int len, int unit)
{
    int p, old, start, now;
    if (!g_presented) return horizontal ? g_s : g_t;
    if (horizontal) {
        p = (int)((long long)g_fx * g_pw >> 16) - PANEL_W;
        old = g_pcw;
        start = g_pcx;
    } else {
        p = (int)((long long)g_fy * g_ph >> 16);
        old = g_pch;
        start = g_pcy;
    }
    if (p < 0 || p >= old || (g_fx * (long long)g_pw >> 16) < PANEL_W) p = old / 2;
    now = (int)((long long)p * len / old);
    /* the spot is start + p pixels from the game's window then; it is to be at `now` of the new view */
    return div_floor(now - (start + p) + unit / 2, unit);
}

/* ---- smooth motion ----------------------------------------------------------------------------------------
 * With rt_set_smooth() a mission is not presented from the screen.  When the game has finished a picture in its
 * buffer (hook 4: the game's memory is then the state that picture shows), a set of pictures is drawn and
 * presented, each the panel and a region of the city: the city view where it is now and where it was one and two
 * steps before (in whole cells and rows), so a front end still on its way from the step before has it all:
 *   - the last one is the game's picture: its own view from its buffer, the views around it drawn as at hook 1;
 *   - the ones before it are drawn whole by the game's functions, with the camera where it is now and every object
 *     that moved since the step before (and not by a jump) 1/n, 2/n, ... of the way from where it was.
 * The front end shows them over the time of a step and slides the region by how far the view moved over the city
 * (the game scrolls by whole cells and rows).  It also draws the pointer: the game's pointer function draws its
 * shape here into a blank part of the buffer, twice, on black and on white.  As with the views around the game's
 * own, the memory is put back afterwards: for the game none of it happened. */

static int crop_at(int p, int len, int view);

static void sm_reset(void)
{
    g_sm_have = 0;
    g_sm_nobj[0] = g_sm_nobj[1] = 0;
    g_sm_nmoves = 0;
}

static int sm_cmp(const void *a, const void *b)
{
    return (int)((const SmObj *)a)->off - (int)((const SmObj *)b)->off;
}

/* every object linked on the map (a list on each tile), in the order of their slots */
static int sm_collect(const WideMap *m, SmObj *o)
{
    uint32_t base = m->grid + 0x8000u;
    int n = 0, i, guard;
    for (i = 0; i < 128 * 128 && n < SM_OBJ_MAX; i++) {
        uint32_t off = RD16(m->grid + 2u * (uint32_t)i);
        for (guard = 0; off != 0u && n < SM_OBJ_MAX && guard < 256; guard++) {
            uint32_t a = base + off;
            o[n].off = (uint16_t)off;
            o[n].x = (int16_t)RD16(a + 4u);
            o[n].y = (int16_t)RD16(a + 6u);
            o[n].z = (int16_t)RD16(a + 8u);
            o[n].type = RD8(a + 0x18u);
            n++;
            off = RD16(a);
        }
    }
    qsort(o, (size_t)n, sizeof *o, sm_cmp);
    return n;
}

/* the objects that moved from `was` to `now` (the same slot and kind, not too far) */
static void sm_pair(const WideMap *m, const SmObj *was, int nw, const SmObj *now, int nn)
{
    int i = 0, j = 0;
    g_sm_nmoves = 0;
    while (i < nw && j < nn) {
        if (was[i].off < now[j].off) {
            i++;
        } else if (was[i].off > now[j].off) {
            j++;
        } else {
            int dx = now[j].x - was[i].x, dy = now[j].y - was[i].y, dz = now[j].z - was[i].z;
            if (was[i].type == now[j].type && (dx != 0 || dy != 0 || dz != 0) && abs(dx) <= SM_JUMP &&
                abs(dy) <= SM_JUMP && abs(dz) <= SM_JUMP) {
                SmMove *v = &g_sm_moves[g_sm_nmoves++];
                v->a = m->grid + 0x8000u + was[i].off;
                v->x = was[i].x;
                v->y = was[i].y;
                v->z = was[i].z;
                v->dx = (int16_t)dx;
                v->dy = (int16_t)dy;
                v->dz = (int16_t)dz;
            }
            i++;
            j++;
        }
    }
}

/* the pointer's shape: drawn by the game's function with the pointer at 320, 200, on black and on white; the
 * pixels that are the same on both are the pointer's */
#define CUR_W 72
#define CUR_H 64
static void sm_cursor(const WideMap *m, const uint8_t idx[16], const uint32_t pal[256])
{
    static uint8_t pic[2][CUR_W * CUR_H];
    int pass, x, y, gx = 0, gy = 0, x0 = CUR_W, y0 = CUR_H, x1 = -1, y1 = -1, w, h;
    g_sm_motion.cursor = NULL;
    if (!save_state(m)) return;
    for (pass = 0; pass < 2; pass++) {
        uint8_t *b;
        int p;
        if (pass) restore_state(m, 0);
        b = M + RD32(m->buffer);
        for (y = 136; y < 264; y++) /* pixels 256 to 399 of lines 136 to 263 */
            for (p = 0; p < 4; p++) memset(b + (uint32_t)p * PLANE + (uint32_t)y * STRIDE + 32u, pass ? 0xFF : 0, 18);
        WR16(m->mouse_x, 320u);
        WR16(m->mouse_y, 200u);
        call(m->pointer);
        gx = (int16_t)RD16(m->ptr_x) & ~7;
        gy = (int16_t)RD16(m->ptr_y);
        if (gx < 256 || gx + CUR_W > 400 || gy < 136 || gy + CUR_H > 264) {
            restore_state(m, 1);
            return;
        }
        grab(m, gx - PANEL_W, gy, CUR_W, CUR_H, pic[pass], CUR_W);
    }
    restore_state(m, 1);
    for (y = 0; y < CUR_H; y++)
        for (x = 0; x < CUR_W; x++)
            if (pic[0][y * CUR_W + x] == pic[1][y * CUR_W + x]) {
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
    if (x1 < 0) return; /* no pointer */
    w = x1 - x0 + 1;
    h = y1 - y0 + 1;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            int i = (y0 + y) * CUR_W + x0 + x;
            g_sm_cursor[y * w + x] = pic[0][i] == pic[1][i] ? 0xFF000000u | pal[idx[pic[0][i] & 15]] : 0u;
        }
    g_sm_motion.cursor = g_sm_cursor;
    g_sm_motion.cursor_w = w;
    g_sm_motion.cursor_h = h;
    g_sm_motion.hot_x = 320 - (gx + x0);
    g_sm_motion.hot_y = 200 - (gy + y0);
}

/* the game's first column in the region, from the view on its left (draw_strips found it) */
static void sm_col0(Strips *n)
{
    int y, ya = n->y0 > 0 ? n->y0 : 0, yb = n->y0 + n->rh < ROWS ? n->y0 + n->rh : ROWS;
    if (n->x0 >= 0) return;
    for (y = ya; y < yb; y++) n->pix[(size_t)(y - n->y0) * (size_t)n->rw - (size_t)n->x0] = n->col0[y];
}

/* one picture of the set: the panel and the region */
static void sm_present(const Strips *n, const uint8_t idx[16], const uint32_t pal[256], int phase, int phases)
{
    int W = PANEL_W + n->rw, H = n->rh > ROWS ? n->rh : ROWS, x, y;
    for (y = 0; y < H; y++) {
        uint8_t *d = g_sm_out + (size_t)y * (size_t)W;
        if (y < ROWS)
            for (x = 0; x < PANEL_W; x++) d[x] = idx[g_sm_panel[y * PANEL_W + x] & 15];
        else
            memset(d, idx[0], PANEL_W);
        d += PANEL_W;
        if (y < n->rh) {
            const uint8_t *s = n->pix + (size_t)y * (size_t)n->rw;
            for (x = 0; x < n->rw; x++) d[x] = idx[s[x] & 15];
        } else {
            memset(d, idx[0], (size_t)n->rw);
        }
    }
    g_sm_motion.phase = phase;
    g_sm_motion.phases = phases;
    g_sm_presenting = 1;
    host_present(g_sm_out, W, H, pal);
    g_sm_presenting = 0;
}

/* marks the views (as draw_strips divides the region) that an object that moved is drawn in, at either end of its
 * move and so in between: its place on the game's picture, with room for the largest sprites around it; returns
 * how many */
static int sm_mark(const Strips *n, int cx, int cy)
{
    int i0 = div_floor(n->x0, VIEW_W), i1 = div_floor(n->x0 + n->rw - 1, VIEW_W);
    int j0 = div_floor(n->y0, ROWS), j1 = div_floor(n->y0 + n->rh - 1, ROWS);
    int k, e, i, j, marked = 0;
    memset(g_sm_marks, 0, sizeof g_sm_marks);
    for (k = 0; k < g_sm_nmoves; k++) {
        const SmMove *v = &g_sm_moves[k];
        int minx = 0, maxx = 0, miny = 0, maxy = 0, a0, a1, b0, b1;
        for (e = 0; e < 2; e++) { /* as the game's sprite function places it (40d532) */
            int X = v->x + (e ? v->dx : 0), Y = v->y + (e ? v->dy : 0), Z = v->z + (e ? v->dz : 0);
            int dx = (int16_t)(X - cx * 128), dy = (int16_t)(Y - cy * 128);
            int sx = (dx - dy) >> 3, sy = (((dx + dy) / 2 - Z) >> 3) + 16;
            if (e == 0 || sx < minx) minx = sx;
            if (e == 0 || sx > maxx) maxx = sx;
            if (e == 0 || sy < miny) miny = sy;
            if (e == 0 || sy > maxy) maxy = sy;
        }
        a0 = div_floor(minx - 64, VIEW_W);
        a1 = div_floor(maxx + 64, VIEW_W);
        b0 = div_floor(miny - 96, ROWS);
        b1 = div_floor(maxy + 48, ROWS);
        if (a0 < i0) a0 = i0;
        if (a1 > i1) a1 = i1;
        if (b0 < j0) b0 = j0;
        if (b1 > j1) b1 = j1;
        for (j = b0; j <= b1; j++)
            for (i = a0; i <= a1; i++)
                if (i + SM_VIEWS / 2 >= 0 && i + SM_VIEWS / 2 < SM_VIEWS && j + SM_VIEWS / 2 >= 0 &&
                    j + SM_VIEWS / 2 < SM_VIEWS && !g_sm_marks[j + SM_VIEWS / 2][i + SM_VIEWS / 2]) {
                    g_sm_marks[j + SM_VIEWS / 2][i + SM_VIEWS / 2] = 1;
                    marked++;
                }
    }
    return marked;
}

/* hook 4: the game has finished its picture; the set for this step */
static void sm_build(const WideMap *m)
{
    Layout l = g_l;
    Strips *n, *b = &g_sm_tmp;
    uint8_t idx[16];
    static uint32_t pal[256];
    int W, H, x0, y0, ax0, ax1, ay0, ay1, rx1, ry1, wx, wy, mvx = 0, mvy = 0, phases, p, cx, cy, prev;
    uint64_t t0, now, took;
    if (!g_active || !g_sm_want || l.cw <= 0 || l.ch <= 0 || !buffers_ok(m)) return;
    t0 = host_time_us(); /* only now: on the emulated clock of the tests every reading moves the time on */
    n = &g_strips[!g_shown];
    W = PANEL_W + l.cw;
    H = l.ch > ROWS ? l.ch : ROWS;
    /* the city view in the game's view */
    x0 = l.crop_x ? crop_at((int)((long long)g_fx * W >> 16) - PANEL_W, l.cw, VIEW_W) : -CELL * g_s;
    y0 = l.crop_y ? crop_at((int)((long long)g_fy * H >> 16), l.ch, ROWS) : -ROW * g_t;
    /* how far it moved over the city: the camera's map position as pixels of the city's picture */
    cx = (int16_t)RD16(m->cam_x);
    cy = (int16_t)RD16(m->cam_y);
    wx = (cx - cy) * 16 + x0;
    wy = (cx + cy) * 8 + y0;
    if (g_sm_have && l.cw == g_sm_l.cw && l.ch == g_sm_l.ch && l.crop_x == g_sm_l.crop_x && l.crop_y == g_sm_l.crop_y) {
        mvx = wx - g_sm_wx;
        mvy = wy - g_sm_wy;
        if (abs(mvx) > SM_MX || abs(mvy) > SM_MY) mvx = mvy = 0; /* a jump */
    }
    g_sm_have = 1;
    g_sm_l = l;
    g_sm_wx = wx;
    g_sm_wy = wy;
    /* the region: the city view where it is now and where it was at the step before, in whole cells and rows; as
     * far again the way it came, for a front end still on its way from the step before that */
    ax0 = mvx > 0 ? x0 - 2 * mvx : x0;
    ax1 = mvx < 0 ? x0 + l.cw - 2 * mvx : x0 + l.cw;
    ay0 = mvy > 0 ? y0 - 2 * mvy : y0;
    ay1 = mvy < 0 ? y0 + l.ch - 2 * mvy : y0 + l.ch;
    n->l = l;
    n->smooth = 1;
    n->sx0 = x0;
    n->sy0 = y0;
    n->x0 = div_floor(ax0, CELL) * CELL;
    n->y0 = div_floor(ay0, ROW) * ROW;
    rx1 = -div_floor(-ax1, CELL) * CELL;
    ry1 = -div_floor(-ay1, ROW) * ROW;
    n->rw = rx1 - n->x0;
    n->rh = ry1 - n->y0;
    /* what moved */
    prev = g_sm_cur;
    g_sm_cur = !g_sm_cur;
    g_sm_nobj[g_sm_cur] = sm_collect(m, g_sm_obj[g_sm_cur]);
    sm_pair(m, g_sm_obj[prev], g_sm_nobj[prev], g_sm_obj[g_sm_cur], g_sm_nobj[g_sm_cur]);
    phases = g_sm_nmoves > 0 ? g_sm_phases : 1;
    if (phases > g_sm_want) phases = g_sm_want;
    if (phases > 1 && !sm_mark(n, cx, cy)) phases = 1; /* nothing that moves is in the region */
    if (phases < 1) phases = 1;
    /* the picture the pointer is mapped onto (map_pointer): the panel and the city view */
    g_pcw = l.cw;
    g_pch = l.ch;
    g_pcx = x0;
    g_pcy = y0;
    g_pcrop_x = l.crop_x;
    g_pcrop_y = l.crop_y;
    g_pw = W;
    g_ph = H;
    g_presented = 1;
    g_sm_motion.serial = ++g_sm_serial;
    g_sm_motion.region_w = n->rw;
    g_sm_motion.region_h = n->rh;
    g_sm_motion.ox = x0 - n->x0;
    g_sm_motion.oy = y0 - n->y0;
    g_sm_motion.move_x = mvx;
    g_sm_motion.move_y = mvy;
    vga_colour_indices(idx);
    vga_palette(pal);
    check_begin();
    grab(m, -PANEL_W, 0, PANEL_W, ROWS, g_sm_panel, PANEL_W);
    sm_cursor(m, idx, pal);
    {   /* the game's picture: its own view from the buffer, the views around it drawn */
        int xa = n->x0 > 0 ? n->x0 : 0, xb = rx1 < VIEW_W ? rx1 : VIEW_W;
        int ya = n->y0 > 0 ? n->y0 : 0, yb = ry1 < ROWS ? ry1 : ROWS;
        if (xa < xb && ya < yb)
            grab(m, xa, ya, xb - xa, yb - ya, n->pix + (size_t)(ya - n->y0) * (size_t)n->rw + (xa - n->x0), n->rw);
        draw_strips(m, n);
        sm_col0(n);
    }
    /* the pictures in between: the game's, with the views where something moves drawn again */
    for (p = 0; p < phases - 1; p++) {
        b->l = n->l;
        b->x0 = n->x0;
        b->y0 = n->y0;
        b->rw = n->rw;
        b->rh = n->rh;
        b->smooth = 1;
        b->sx0 = n->sx0;
        b->sy0 = n->sy0;
        memcpy(b->col0, n->col0, sizeof b->col0);
        memcpy(b->pix, n->pix, (size_t)n->rw * (size_t)n->rh);
        g_sm_num = p + 1;
        g_sm_den = phases;
        g_sm_between = 1;
        draw_strips(m, b);
        g_sm_between = 0;
        g_sm_den = 0;
        sm_col0(b);
        sm_present(b, idx, pal, p, phases);
    }
    sm_present(n, idx, pal, phases - 1, phases);
    check_end();
    g_shown = !g_shown; /* for wide_frame, when the sets stop for a while (the game paused) */
    g_have_next = 0;
    g_sm_on = 1;
    /* as many pictures as there is time for: at most 40% of a step */
    now = host_time_us();
    took = now - t0;
    if (g_sm_prev_us != 0u && t0 - g_sm_prev_us < 250000u) g_sm_period = (g_sm_period * 7u + (t0 - g_sm_prev_us)) / 8u;
    g_sm_prev_us = t0;
    g_sm_last_us = now;
    if (phases > 1 && took * 10u > g_sm_period * 4u) {
        if (g_sm_phases > 1) g_sm_phases--;
    } else if (g_sm_nmoves > 0 && phases == g_sm_phases && g_sm_phases < g_sm_want &&
               took * (uint64_t)(phases + 1) * 10u < g_sm_period * 3u * (uint64_t)phases) {
        g_sm_phases++;
    }
    if (rt_verbose >= 2) {
        static uint64_t t_log;
        if (now - t_log > 1000000u) {
            rt_log("smooth: %d pictures, %d objects moving, %.1f ms of a %.1f ms step, view moved %d,%d", phases,
                   g_sm_nmoves, took / 1000.0, g_sm_period / 1000.0, mvx, mvy);
            t_log = now;
        }
    }
}

/* hook 1: the buffer holds the finished picture; the game is about to copy it to the screen */
static void on_update(const WideMap *m)
{
    Layout l;
    int s = g_s, t = g_t;
    Strips *n;
    if (!layout_wanted(&l) || !buffers_ok(m)) {
        g_active = 0;
        g_have_next = 0;
        g_pend_c = g_pend_r = 0;
        sm_reset();
        return;
    }
    if (!g_active) { /* the game's view in the middle: what it centres is in the middle */
        s = l.ex / 2;
        t = l.ey / 2;
    } else if (l.cw != g_l.cw || l.ch != g_l.ch || l.crop_x != g_l.crop_x || l.crop_y != g_l.crop_y) {
        /* zoomed: what is under the pointer stays there (or what is in the middle, with the pointer on the panel) */
        if (!l.crop_x) s = anchor(1, l.cw, CELL);
        if (!l.crop_y) t = anchor(0, l.ch, ROW);
    }
    if (s < 0) s = 0;
    if (s > l.ex) s = l.ex;
    if (t < 0) t = 0;
    if (t > l.ey) t = l.ey;
    g_l = l;
    g_s = s;
    g_t = t;
    if (rt_verbose >= 2) {
        static int lx, ly, ls, lt;
        int x = (int16_t)RD16(m->cam_x), yy = (int16_t)RD16(m->cam_y);
        if (x != lx || yy != ly || s != ls || t != lt)
            rt_log("wide: camera %d,%d (limits %d,%d to %d,%d), window at cell %d of %d, row %d of %d", x, yy,
                   (int16_t)RD16(m->min_x), (int16_t)RD16(m->min_y), (int16_t)RD16(m->max_x), (int16_t)RD16(m->max_y),
                   s, l.ex, t, l.ey);
        lx = x, ly = yy, ls = s, lt = t;
    }
    flip(); /* the picture before never came to hook 2 */
    if (g_sm_want) {
        /* smooth motion: the pictures are drawn when the game has finished its next one (sm_build, hook 4) */
        if (!g_active) rt_log("wide: the mission's city view is %d x %d, with smooth motion", l.cw, l.ch);
        g_active = 1;
    } else {
        int was_smooth = g_sm_on || g_strips[g_shown].smooth;
        g_sm_on = 0;
        sm_reset();
        n = &g_strips[!g_shown];
        n->l = l;
        n->x0 = l.crop_x ? 0 : -CELL * s;
        n->y0 = l.crop_y ? 0 : -ROW * t;
        n->rw = l.crop_x ? VIEW_W : l.cw;
        n->rh = l.crop_y ? ROWS : l.ch;
        n->smooth = 0;
        check_begin();
        draw_strips(m, n);
        check_end();
        g_have_next = 1;
        if (!g_active || was_smooth) flip(); /* nothing to show before: these strips at once */
        if (!g_active) rt_log("wide: the mission's city view is %d x %d", l.cw, l.ch);
        g_active = 1;
    }

    /* the window follows the pointer (not while it is on the panel) */
    g_pend_c = g_pend_r = 0;
    if (g_presented && (l.ex > 0 || l.ey > 0)) {
        int px = (int)((long long)g_fx * g_pw >> 16), py = (int)((long long)g_fy * g_ph >> 16), d, e;
        if (px >= PANEL_W) {
            d = l.ex > 0 ? follow(px - PANEL_W, s, CELL, VIEW_W, l.ex) - s : 0;
            e = l.ey > 0 ? follow(py, t, ROW, ROWS, l.ey) - t : 0;
            /* This may take the game's camera past the limits the game scrolls to, by at most the cells and rows
             * added: the game's scrolling only compares with them, so from there it scrolls back in but not
             * further out. */
            while ((d != 0 || e != 0) && !map_ok((int16_t)RD16(m->cam_x) + d + e, (int16_t)RD16(m->cam_y) - d + e)) {
                if (d != 0) d += d > 0 ? -1 : 1;
                if (e != 0) e += e > 0 ? -1 : 1;
            }
            g_pend_c = d;
            g_pend_r = e;
        }
    }
}

/* hook 2: the picture is on the screen; the game begins to draw the next one */
static void on_cells(const WideMap *m)
{
    flip();
    if (g_active && (g_pend_c != 0 || g_pend_r != 0) && buffers_ok(m)) {
        Cpu regs = R;
        int irq = rt_in_irq;
        rt_in_irq = 1;
        g_busy = 1;
        move_camera(m, g_pend_c, g_pend_r);
        g_busy = 0;
        rt_in_irq = irq;
        R = regs;
        g_s += g_pend_c;
        g_t += g_pend_r;
    }
    g_pend_c = g_pend_r = 0;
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
        g_pend_c = g_pend_r = 0;
        g_label_known = 0;
        g_sm_on = 0;
        sm_reset();
    }
    if (map == NULL) return;
    if (id == 1) {
        on_update(map);
    } else if (id == 4) {
        sm_build(map);
    } else if (id == 2) {
        on_cells(map);
    } else if (id == 3) { /* the agent numbers: its arguments, for the extra pictures */
        g_label_args[0] = RD32(R.esp + 4u);
        g_label_args[1] = RD32(R.esp + 8u);
        g_label_known = 1;
    }
}

/* ---- the picture and the pointer ------------------------------------------------------------------------- */

/* zoomed in: where the part shown starts, for the pointer at `p` of `len` pixels shown of `view` */
static int crop_at(int p, int len, int view)
{
    if (len >= view || len < 2) return 0;
    if (p < 0) p = 0;
    if (p > len - 1) p = len - 1;
    return (view - len) * p / (len - 1);
}

const uint8_t *wide_frame(const uint8_t *pixels, int *w, int *h)
{
    const Strips *st;
    uint8_t idx[16], black;
    int y, x, W, H, cw, ch, X0, Y0;
    if (!g_active) {
        g_presented = 0;
        return pixels;
    }
    if (*w != 640 || *h != 480 || g_vw <= 0) { /* the mission is over, or the view was switched off */
        g_active = 0;
        g_have_next = 0;
        g_presented = 0;
        g_sm_on = 0;
        return pixels;
    }
    if (g_sm_on) {
        /* smooth motion presents the mission itself (sm_build); when the game draws no picture for a while (it is
         * paused, a message waits) the screen is shown again, with the region of the last set around it */
        if (g_sm_want && host_time_us() - g_sm_last_us < 150000u) return NULL;
        g_sm_on = 0;
    }
    st = &g_strips[g_shown];
    cw = st->l.cw;
    ch = st->l.ch;
    if (cw <= 0 || ch <= 0) { /* nothing drawn yet */
        g_presented = 0;
        return pixels;
    }
    W = PANEL_W + cw;
    H = ch > ROWS ? ch : ROWS;
    vga_colour_indices(idx);
    black = idx[0];
    /* zoomed in: the part shown follows the pointer (as the front end gave it, for this picture's size) */
    X0 = st->smooth ? st->sx0 : st->l.crop_x ? crop_at((int)((long long)g_fx * W >> 16) - PANEL_W, cw, VIEW_W) : st->x0;
    Y0 = st->smooth ? st->sy0 : st->l.crop_y ? crop_at((int)((long long)g_fy * H >> 16), ch, ROWS) : st->y0;
    for (y = 0; y < H; y++) {
        uint8_t *dst = g_out + (size_t)y * (size_t)W;
        int Y = Y0 + y;
        if (y < ROWS)
            memcpy(dst, pixels + (y + TOP) * 640, PANEL_W);
        else
            memset(dst, black, PANEL_W);
        dst += PANEL_W;
        if (y >= ch) {
            memset(dst, black, (size_t)cw);
            continue;
        }
        {
            const uint8_t *srow = st->pix + (size_t)(Y - st->y0) * (size_t)st->rw - st->x0; /* [X] */
            int a = 0, b = 0; /* the game's own view: X in [a, b) of the row */
            if (Y >= 0 && Y < ROWS) {
                a = X0 < 0 ? -X0 : 0;
                b = X0 + cw > VIEW_W ? VIEW_W - X0 : cw;
                if (b < a) b = a;
            }
            for (x = 0; x < a; x++) dst[x] = idx[srow[X0 + x] & 15];
            if (b > a) {
                memcpy(dst + a, pixels + (Y + TOP) * 640 + PANEL_W + X0 + a, (size_t)(b - a));
                if (X0 < 0) dst[a] = idx[st->col0[Y] & 15]; /* not the line that ends the panel */
            }
            for (x = b; x < cw; x++) dst[x] = idx[srow[X0 + x] & 15];
        }
    }
    g_pcw = cw;
    g_pch = ch;
    g_pcx = X0;
    g_pcy = Y0;
    g_pcrop_x = st->l.crop_x;
    g_pcrop_y = st->l.crop_y;
    g_pw = W;
    g_ph = H;
    g_presented = 1;
    *w = W;
    *h = H;
    return g_out;
}

/* the pointer for the game: on the panel as it is, in the city view inside the game's window */
static void map_pointer(int fx, int fy, int *x, int *y)
{
    int px, py, cw, ch, X, Y;
    g_fx = fx;
    g_fy = fy;
    if (!g_active || !g_presented) return;
    px = (int)((long long)fx * g_pw >> 16);
    py = (int)((long long)fy * g_ph >> 16);
    cw = g_pcw;
    ch = g_pch;
    if (px < PANEL_W) {
        *x = px;
        *y = py < ROWS ? py : ROWS - 1;
        return;
    }
    px -= PANEL_W;
    if (py > ch - 1) py = ch - 1;
    if (g_pcrop_x) {
        X = crop_at(px, cw, VIEW_W) + px;
    } else {
        X = px - CELL * g_s;
        /* at the game's right edge the game scrolls: only when the pointer is at the city view's right edge,
         * not while the window is still on its way to the pointer */
        if (X < 0) X = 0;
        if (px < cw - 2) {
            if (X > VIEW_W - 3) X = VIEW_W - 3;
        } else if (X > VIEW_W - 1) {
            X = VIEW_W - 1;
        }
    }
    if (g_pcrop_y) {
        Y = crop_at(py, ch, ROWS) + py;
    } else {
        Y = py - ROW * g_t;
        /* the same at the top and the bottom */
        if (py >= 2) {
            if (Y < 2) Y = 2;
        } else if (Y < 0) {
            Y = 0;
        }
        if (py < ch - 2) {
            if (Y > ROWS - 3) Y = ROWS - 3;
        } else if (Y > ROWS - 1) {
            Y = ROWS - 1;
        }
    }
    *x = PANEL_W + X;
    *y = Y;
}

void rt_set_view(int vw, int vh)
{
    if (vw <= 0 || vh <= 0) vw = vh = 0;
    g_legacy = 0;
    g_vh = vh;
    g_vw = vw;
}

void rt_set_wide(int aw, int ah)
{
    if (aw <= 0 || ah <= 0) {
        g_vw = g_vh = 0;
        return;
    }
    g_legacy = 1;
    g_vh = ROWS;
    g_vw = (int)((long long)ROWS * aw / ah) - PANEL_W;
}

void rt_set_smooth(int phases)
{
    if (phases < 0) phases = 0;
    if (phases > HOST_SMOOTH_MAX) phases = HOST_SMOOTH_MAX;
    g_sm_phases = phases > 0 ? phases : 1;
    g_sm_want = phases;
}

int rt_view_motion(HostMotion *m)
{
    if (!g_sm_presenting) return 0;
    *m = g_sm_motion;
    return 1;
}

int rt_view_layout(int *city_w, int *city_h)
{
    if (!g_presented) return 0;
    *city_w = g_pcw;
    *city_h = g_pch;
    return 1;
}

void wide_init(void)
{
    rt_mouse_map = map_pointer;
}
