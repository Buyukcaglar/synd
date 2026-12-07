/* win32_main.c - the Windows front end of Syndicate Plus 64bit: one window that shows the game, feeds it the
 * keyboard and the mouse and plays its sound.  The portable core (game_main) runs on its own thread; this file
 * is the UI thread.
 *
 * The window follows the system's colour preference (dark or light title bar and menus, changing at once when
 * the preference changes); its system menu has "Full screen" (also Alt+Enter), "CRT scanlines" (also Alt+S;
 * off at first, remembered in Syndicate64.ini), "HD cutscenes" (Alt+H), "Widescreen missions" (Alt+W),
 * "Smooth motion" (Alt+I, with Widescreen missions; off at first, remembered: see the smooth motion section),
 * and the About box, which has the same layout and behaviour as Civ64's (platform/win32/host_win32.c
 * of that project).  In a window a click in the picture captures the pointer: it stays on the picture (the
 * title bar says so) until Alt+M releases it or the window loses the focus.  In a mission the mouse wheel and Ctrl with + and - zoom the city view in whole pixels (+1
 * closer, 0 as the window fits, -1 and -2 further out; Ctrl+0 back to 0); the panel keeps its size.
 *
 *   Syndicate64.exe [--game-dir DIR] [--user-dir DIR] [--start "SYNDICAT\MAIN.EXE /args"] [--log FILE]
 *                   [--verbose N] [--fullscreen]
 *
 * The original game files are built into a private build (SYN_EMBED_GAME, the resource GAMEPAK) and used
 * unless --game-dir names a folder.  Without them the folder of the original game is looked for next to the
 * program, in _references\dos above it (a source checkout), and in the folder chosen last time; otherwise the
 * player picks it. */
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define COBJMACROS
#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <vssym32.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "../../game/game.h"
#include "../../game/movies.h"
#include "../../rt/host.h"
#include "../../video/scale.h"
#include "win32_movie.h"
#ifdef SYN_DEVTEST
#include "win32_devtest.h"
#endif
#include "../../video/crt.h"

#define APP_CAPTIONW L"Syndicate Plus 64bit"
#define APP_VERSIONW L"1.2.0"
#define ABOUT_URL L"https://github.com/Buyukcaglar/synd"
#define SC_APP_ABOUT 0x1080u
#define SC_APP_FULLSCREEN 0x1090u
#define SC_APP_CRT 0x10A0u
#define SC_APP_HD 0x10B0u
#define SC_APP_WIDE 0x10C0u
#define SC_APP_SMOOTH 0x10D0u
#define WM_APP_GAME_DONE (WM_APP + 1)
#define WM_APP_FATAL (WM_APP + 2)
#define WM_APP_LAYOUT (WM_APP + 3)

extern FILE *g_logfile;

static HWND g_hwnd;
static HANDLE g_game_thread;
static volatile LONG g_quit;
static volatile LONG g_game_done;
static int g_full;
static WINDOWPLACEMENT g_place = {sizeof(WINDOWPLACEMENT)};
static GameOptions g_opt;
static char g_game_dir_u8[1024], g_user_dir_u8[1024];
static int g_minimized, g_modal;
static int g_in_menu, g_sizing, g_clipped;
static int g_captured; /* in a window: the pointer is kept on the picture, from a click in it until Alt+M or the
                        * window loses the focus */
static void set_captured(int on);
static wchar_t g_ini[MAX_PATH * 2]; /* Syndicate64.ini: next to the program, else in %LOCALAPPDATA%/Syndicate64 */

/* ==== the picture ======================================================================================= */
#define FRAME_MAX_W HOST_VIEW_MAX_W /* the mission view; everything else is at most 640 x 480 */
#define FRAME_MAX_H HOST_VIEW_MAX_H
#define PANEL_W 128 /* the mission view: the agents' panel, 128 x 400, then the city */
#define PANEL_H 400
static SRWLOCK g_frame_lock = SRWLOCK_INIT;
static uint32_t g_frame[FRAME_MAX_W * FRAME_MAX_H];
static int g_fw, g_fh;
static int g_fcw, g_fch; /* the mission view: the size of its city part (rt_view_layout); 0 for other pictures */
static int g_zoom;       /* the mission view's zoom: steps of 2^(1/6) from 0, which fits the 400 lines to the window
                          * ([video] zoom) */
#define ZOOM_STEPS 6     /* steps to twice the size */
#define ZOOM_MAX 3       /* closest: 2^(3/6), 1.41 times */

static void sm_receive(const uint8_t *pixels, int w, int h, const uint32_t *palette, const HostMotion *m);
static void sm_leave(void);

void host_present(const uint8_t *pixels, int w, int h, const uint32_t *palette)
{
    int i, cw = 0, ch = 0, changed;
    HostMotion m;
    if (rt_view_motion(&m)) { /* smooth motion: a picture of a set */
        sm_receive(pixels, w, h, palette, &m);
        return;
    }
    if (!rt_view_layout(&cw, &ch) || cw <= 0 || ch <= 0 || w != PANEL_W + cw) cw = ch = 0;
    if (w <= 0 || h <= 0 || w > FRAME_MAX_W || h > FRAME_MAX_H) return;
    AcquireSRWLockExclusive(&g_frame_lock);
    sm_leave(); /* the picture is this one again */
    for (i = 0; i < w * h; i++) g_frame[i] = palette[pixels[i]];
    changed = w != g_fw || h != g_fh || cw != g_fcw || ch != g_fch;
    g_fw = w;
    g_fh = h;
    g_fcw = cw;
    g_fch = ch;
    ReleaseSRWLockExclusive(&g_frame_lock);
    if (g_hwnd != NULL) {
        if (changed) PostMessageW(g_hwnd, WM_APP_LAYOUT, 0, 0); /* the pointer's confinement follows */
        InvalidateRect(g_hwnd, NULL, FALSE);
    }
}

/* where the picture goes in the client area.  A 4:3 picture: the largest rectangle of its shape, centred.  The
 * mission view: the panel at the scale that fits its 400 lines (or 640 columns) to the window, the city beside
 * it at the zoom's scale, the two centred together */
typedef struct View {
    int split;          /* the mission view: `panel` and `city` are drawn apart */
    RECT pic;           /* the whole picture (with split, the box around both parts) */
    RECT panel, city;
    int cw, ch;         /* with split: the city's size in the picture */
} View;

/* the panel's scale: the 640 x 400 picture of a mission fitted to the client area */
static double fit_scale(int cw, int ch)
{
    double a = ch / 400.0, b = cw / 640.0;
    return a < b ? a : b;
}

/* the city's scale at a zoom level: the panel's (f) times 2^(level / ZOOM_STEPS) */
static double zoom_scale(double f, int level)
{
    return level == 0 ? f : f * pow(2.0, (double)level / ZOOM_STEPS);
}

static View view_of(HWND h, int fw, int fh, int ccw, int cch)
{
    View v;
    RECT c;
    int cw, ch;
    memset(&v, 0, sizeof v);
    GetClientRect(h, &c);
    cw = c.right - c.left;
    ch = c.bottom - c.top;
    if (ccw <= 0 || cch <= 0 || fw != PANEL_W + ccw) {
        int w, hh, aw = 4, ah = 3;
        if (fh == 400 && fw >= 640) { /* rt_set_wide()'s picture, w:400 (not used here) */
            aw = fw;
            ah = fh;
        }
        if ((long long)cw * ah >= (long long)ch * aw) {
            hh = ch;
            w = (int)((long long)ch * aw / ah);
        } else {
            w = cw;
            hh = (int)((long long)cw * ah / aw);
        }
        v.pic.left = (cw - w) / 2;
        v.pic.top = (ch - hh) / 2;
        v.pic.right = v.pic.left + w;
        v.pic.bottom = v.pic.top + hh;
        v.panel = v.pic;
        return v;
    }
    {
        double f = fit_scale(cw, ch), z = zoom_scale(f, g_zoom);
        int pw = (int)(PANEL_W * f + 0.5), ph = (int)(PANEL_H * f + 0.5);
        int cwp = (int)(ccw * z + 0.5), chp = (int)(cch * z + 0.5), left = (cw - pw - cwp) / 2;
        if (left < 0) left = 0;
        v.split = 1;
        v.cw = ccw;
        v.ch = cch;
        v.panel.left = left;
        v.panel.top = (ch - ph) / 2;
        v.panel.right = left + pw;
        v.panel.bottom = v.panel.top + ph;
        v.city.left = left + pw;
        v.city.top = (ch - chp) / 2;
        v.city.right = v.city.left + cwp;
        v.city.bottom = v.city.top + chp;
        UnionRect(&v.pic, &v.panel, &v.city);
    }
    return v;
}

static View current_view(HWND h)
{
    int fw, fh, cw, ch;
    AcquireSRWLockShared(&g_frame_lock);
    fw = g_fw;
    fh = g_fh;
    cw = g_fcw;
    ch = g_fch;
    ReleaseSRWLockShared(&g_frame_lock);
    return view_of(h, fw, fh, cw, ch);
}

/* ---- work spread over the cores: fn(y0, y1) for row ranges that cover 0..rows ---- */
typedef void (*RowFn)(int y0, int y1);
#define PAR_CHUNK_ROWS 48
static RowFn g_par_fn;
static volatile LONG g_par_next;
static int g_par_rows;
static PTP_WORK g_par_work;

static void CALLBACK par_work(PTP_CALLBACK_INSTANCE inst, PVOID ctx, PTP_WORK work)
{
    LONG i;
    int chunks = (g_par_rows + PAR_CHUNK_ROWS - 1) / PAR_CHUNK_ROWS;
    (void)inst;
    (void)ctx;
    (void)work;
    while ((i = InterlockedIncrement(&g_par_next) - 1) < chunks) {
        int y0 = i * PAR_CHUNK_ROWS, y1 = y0 + PAR_CHUNK_ROWS < g_par_rows ? y0 + PAR_CHUNK_ROWS : g_par_rows;
        g_par_fn(y0, y1);
    }
}

static void parallel_rows(RowFn fn, int rows)
{
    SYSTEM_INFO si;
    int n, i;
    GetSystemInfo(&si);
    n = (int)si.dwNumberOfProcessors;
    if (n > 12) n = 12;
    if (g_par_work == NULL) g_par_work = CreateThreadpoolWork(par_work, NULL, NULL);
    g_par_fn = fn;
    g_par_rows = rows;
    g_par_next = 0;
    if (g_par_work != NULL)
        for (i = 1; i < n; i++) SubmitThreadpoolWork(g_par_work);
    par_work(NULL, NULL, NULL); /* this thread helps too */
    if (g_par_work != NULL) WaitForThreadpoolWorkCallbacks(g_par_work, FALSE);
}

/* ---- high-resolution movies of the cutscenes (src/game/movies.c, win32_movie.c) ----
 * The core says which frame of which movie stands for the picture it presents next; the decoder thread
 * delivers it; paint() shows it scaled to the picture's place, with the game's own pixels (the intro's text,
 * a pointer) on top where the core marked them. */
#define MV_W 320
#define MV_H 200
static int g_wide_on = 1;                /* the widescreen mission view ([video] widescreen) */
static int g_hd_on = 1;                  /* the player's setting ([video] hdmovies in the settings file) */
static char g_movie_dir_u8[1024];
static int g_mv_on, g_mv_fade, g_mv_keep_n; /* under g_frame_lock, as the keep mask */
static char g_mv_path[1100];
static uint8_t g_mv_keep[MV_W * MV_H];
/* the UI thread's own */
static Scaler *g_sc;
static uint32_t *g_sc_buf, *g_mv_out;
static size_t g_sc_cap, g_mv_out_cap;
static unsigned g_sc_serial;
static int g_sc_w, g_sc_h, g_sc_fade, g_sc_valid, g_sc_pass;
static char g_sc_path[1100];
static uint32_t g_mv_game[MV_W * MV_H];
static uint8_t g_mv_mask[MV_W * MV_H];

void host_movie(const HostMovie *m)
{
    int show = m != NULL && m->frame >= 0;
    AcquireSRWLockExclusive(&g_frame_lock);
    g_mv_on = show;
    if (show) {
        snprintf(g_mv_path, sizeof g_mv_path, "%s", m->path);
        g_mv_fade = m->fade;
        g_mv_keep_n = m->keep != NULL ? m->keep_count : 0;
        if (g_mv_keep_n > 0) memcpy(g_mv_keep, m->keep, sizeof g_mv_keep);
    }
    ReleaseSRWLockExclusive(&g_frame_lock);
    /* frame -1: the game opened the animation and will play it soon; its first frame is decoded ahead */
    wmovie_want(m != NULL ? m->path : NULL, show ? m->frame : 0, m != NULL ? m->frames : 0);
    /* the game waits here (it is opening the animation file) until the movie is open and its first frame is
     * decoded: a large file takes a second or two, and the animation would start with the game's own picture */
    if (m != NULL && !show) wmovie_wait(m->path, 5000);
}

static void movie_notify(void)
{
    if (g_hwnd != NULL) InvalidateRect(g_hwnd, NULL, FALSE);
}

static void movie_scale_rows(int y0, int y1)
{
    scale_run(g_sc, g_sc_pass, y0, y1, g_sc_buf, g_sc_w);
}

/* draws the movie frame into `r`; 0 when there is none to show (the game's picture is drawn then) */
static int movie_paint(HDC dc, RECT r)
{
    int dw = r.right - r.left, dh = r.bottom - r.top, fade, keep_n, x, y;
    char path[1100];
    const uint32_t *pix;
    int w, h;
    unsigned serial;
    size_t need = (size_t)dw * (size_t)dh;
    const uint32_t *show;
    BITMAPINFO bi;
    if (!g_hd_on || dw < 16 || dh < 16) return 0;
    AcquireSRWLockShared(&g_frame_lock);
    if (!g_mv_on || g_fw != MV_W || g_fh != MV_H) {
        ReleaseSRWLockShared(&g_frame_lock);
        return 0;
    }
    memcpy(path, g_mv_path, sizeof path);
    fade = g_mv_fade;
    keep_n = g_mv_keep_n;
    if (keep_n > 0) {
        memcpy(g_mv_mask, g_mv_keep, sizeof g_mv_mask);
        memcpy(g_mv_game, g_frame, sizeof g_mv_game);
    }
    ReleaseSRWLockShared(&g_frame_lock);

    if (!wmovie_lock(path, &pix, &w, &h, &serial)) return 0;
    if (!g_sc_valid || serial != g_sc_serial || dw != g_sc_w || dh != g_sc_h || fade != g_sc_fade ||
        strcmp(path, g_sc_path) != 0) {
        int ok = 1, pass;
        if (g_sc == NULL) g_sc = scale_create();
        if (need > g_sc_cap) {
            uint32_t *b = (uint32_t *)realloc(g_sc_buf, need * sizeof *b);
            if (b == NULL) {
                ok = 0;
            } else {
                g_sc_buf = b;
                g_sc_cap = need;
            }
        }
        g_sc_valid = 0;
        if (ok && g_sc != NULL && scale_prepare(g_sc, pix, w, h, w, dw, dh, fade)) {
            g_sc_w = dw;
            g_sc_h = dh;
            for (pass = 0; pass < scale_passes(g_sc); pass++) {
                g_sc_pass = pass;
                parallel_rows(movie_scale_rows, scale_pass_rows(g_sc, pass));
            }
            g_sc_serial = serial;
            g_sc_fade = fade;
            memcpy(g_sc_path, path, sizeof g_sc_path);
            g_sc_valid = 1;
        }
    }
    wmovie_unlock();
    if (!g_sc_valid) return 0;

    show = g_sc_buf;
    if (keep_n > 0) {
        /* the game's own pixels on top, each as the block it is at this size */
        if (need > g_mv_out_cap) {
            uint32_t *b = (uint32_t *)realloc(g_mv_out, need * sizeof *b);
            if (b != NULL) {
                g_mv_out = b;
                g_mv_out_cap = need;
            }
        }
        if (need <= g_mv_out_cap) {
            memcpy(g_mv_out, g_sc_buf, need * sizeof *g_mv_out);
            for (y = 0; y < dh; y++) {
                int sy = y * MV_H / dh;
                const uint8_t *mrow = g_mv_mask + sy * MV_W;
                const uint32_t *grow = g_mv_game + sy * MV_W;
                uint32_t *out = g_mv_out + (size_t)y * (size_t)dw;
                if (memchr(mrow, 1, MV_W) == NULL) continue;
                for (x = 0; x < dw; x++) {
                    int sx = x * MV_W / dw;
                    if (mrow[sx]) out[x] = grow[sx];
                }
            }
            show = g_mv_out;
        }
    }
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = dw;
    bi.bmiHeader.biHeight = -dh;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    SetDIBitsToDevice(dc, r.left, r.top, (DWORD)dw, (DWORD)dh, 0, 0, 0, (UINT)dh, show, &bi, DIB_RGB_COLORS);
    return 1;
}

/* ---- the CRT scanline filter (src/video/crt.c), off unless chosen in the system menu ---- */
static int g_crt_on;
static CrtFilter *g_crt;
static uint32_t *g_crt_buf;
static size_t g_crt_cap;
static int g_crt_w, g_crt_h;
static volatile LONG g_crt_next;
static int g_crt_chunks;
static PTP_WORK g_crt_work;
#define CRT_CHUNK_ROWS 32

static void CALLBACK crt_work(PTP_CALLBACK_INSTANCE inst, PVOID ctx, PTP_WORK work)
{
    LONG i;
    (void)inst;
    (void)ctx;
    (void)work;
    while ((i = InterlockedIncrement(&g_crt_next) - 1) < g_crt_chunks) {
        int y0 = i * CRT_CHUNK_ROWS, y1 = y0 + CRT_CHUNK_ROWS < g_crt_h ? y0 + CRT_CHUNK_ROWS : g_crt_h;
        crt_render_rows(g_crt, g_crt_buf + (size_t)y0 * g_crt_w, g_crt_w, y0, y1);
    }
}

/* draws `src` (sw x sh, row stride sw) filtered into `r`; 0 when the filter cannot (too small) */
static int crt_draw(HDC dc, const uint32_t *src, int sw, int sh, RECT r)
{
    int dw = r.right - r.left, dh = r.bottom - r.top, n, i;
    size_t need = (size_t)dw * (size_t)dh;
    BITMAPINFO bi;
    SYSTEM_INFO si;
    if (dw <= 0 || dh <= 0) return 0;
    if (g_crt == NULL && (g_crt = crt_create()) == NULL) return 0;
    if (need > g_crt_cap) {
        uint32_t *b = (uint32_t *)realloc(g_crt_buf, need * sizeof *b);
        if (b == NULL) return 0;
        g_crt_buf = b;
        g_crt_cap = need;
    }
    if (!crt_prepare(g_crt, src, sw, sh, dw, dh)) return 0;
    /* the rows in chunks over the thread pool */
    if (g_crt_work == NULL) g_crt_work = CreateThreadpoolWork(crt_work, NULL, NULL);
    g_crt_w = dw;
    g_crt_h = dh;
    g_crt_chunks = (dh + CRT_CHUNK_ROWS - 1) / CRT_CHUNK_ROWS;
    g_crt_next = 0;
    GetSystemInfo(&si);
    n = (int)si.dwNumberOfProcessors;
    if (n > 16) n = 16;
    if (g_crt_work != NULL) {
        for (i = 1; i < n; i++) SubmitThreadpoolWork(g_crt_work);
    }
    crt_work(NULL, NULL, NULL); /* this thread helps too */
    if (g_crt_work != NULL) WaitForThreadpoolWorkCallbacks(g_crt_work, FALSE);
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = dw;
    bi.bmiHeader.biHeight = -dh;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    SetDIBitsToDevice(dc, r.left, r.top, (DWORD)dw, (DWORD)dh, 0, 0, 0, (UINT)dh, g_crt_buf, &bi, DIB_RGB_COLORS);
    return 1;
}

/* columns sx..sx+sw-1 of the first sh lines of a picture `stride` pixels wide, stretched into `r` */
static void blit(HDC dc, const uint32_t *src, int stride, int sx, int sw, int sh, RECT r)
{
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = stride;
    bi.bmiHeader.biHeight = -sh; /* only those lines: then the source rectangle is the whole height */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    SetStretchBltMode(dc, COLORONCOLOR);
    StretchDIBits(dc, r.left, r.top, r.right - r.left, r.bottom - r.top, sx, 0, sw, sh, src, &bi, DIB_RGB_COLORS,
                  SRCCOPY);
}

/* the game's picture at any size, sharp (scale_prepare_pixels), over the cores: one scaler per part, so that
 * its weights are kept from frame to frame */
static Scaler *g_px[2];
static Scaler *g_px_cur;
static uint32_t *g_px_buf;
static size_t g_px_cap;
static int g_px_w;

static void px_rows(int y0, int y1)
{
    scale_run(g_px_cur, g_sc_pass, y0, y1, g_px_buf, g_px_w);
}

/* like blit(), sharp; with g_frame_lock held (it reads the picture) */
static void blit_pixels(HDC dc, int part, const uint32_t *src, int stride, int sx, int sw, int sh, RECT r)
{
    int dw = r.right - r.left, dh = r.bottom - r.top, pass;
    size_t need = (size_t)dw * (size_t)dh;
    BITMAPINFO bi;
    if (dw <= 0 || dh <= 0) return;
    if (g_px[part] == NULL) g_px[part] = scale_create();
    if (need > g_px_cap) {
        uint32_t *b = (uint32_t *)realloc(g_px_buf, need * sizeof *b);
        if (b != NULL) {
            g_px_buf = b;
            g_px_cap = need;
        }
    }
    if (g_px[part] == NULL || need > g_px_cap || !scale_prepare_pixels(g_px[part], src + sx, sw, sh, stride, dw, dh)) {
        blit(dc, src, stride, sx, sw, sh, r);
        return;
    }
    g_px_cur = g_px[part];
    g_px_w = dw;
    for (pass = 0; pass < scale_passes(g_px_cur); pass++) {
        g_sc_pass = pass;
        parallel_rows(px_rows, scale_pass_rows(g_px_cur, pass));
    }
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = dw;
    bi.bmiHeader.biHeight = -dh;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    SetDIBitsToDevice(dc, r.left, r.top, (DWORD)dw, (DWORD)dh, 0, 0, 0, (UINT)dh, g_px_buf, &bi, DIB_RGB_COLORS);
}

/* the parts of the picture to draw: sw x sh from column sx, into `r` */
typedef struct Part {
    int sx, sw, sh;
    RECT r;
    uint32_t *copy; /* for the CRT filter: the part on its own (the UI thread's) */
    size_t cap;
} Part;
static Part g_parts[2];

/* ==== smooth motion (rt_set_smooth): a mission comes as sets of pictures, shown over the time of a step ====
 * The core presents a set for every step of the game: up to HOST_SMOOTH_MAX pictures of the panel and a region
 * of the city a little larger than the city view (see rt_view_motion() in host.h).  The window shows them in
 * turn over the time between two sets, with the city view sliding over the region by how far the game scrolled,
 * and draws the game's pointer itself, at the mouse.  Each picture is scaled once (sharp, as blit_pixels does);
 * a repaint copies the part shown at its place.  A thread asks for a repaint at every refresh of the screen
 * (DwmFlush) while a step is being shown.  There are four sets: the one shown, the one that comes next (a set
 * that came early waits for its time, see sm_receive), the one the core fills, and the one a repaint may still be
 * reading. */
#define SM_SETS 4
#define SM_CUR_MAX (72 * 64)
typedef struct SmSet {
    HostMotion m;                    /* m.cursor points to `cursor` (or is NULL) */
    int w, h, cw, ch;                /* the pictures' size; the city view's */
    uint64_t start;                  /* when it is shown from */
    double from_x, from_y;           /* the way the city view goes over the step: from (ox - from_x, oy - from_y)
                                      * to (ox, oy): the move, and what was left of the step before's */
    uint32_t *pic[HOST_SMOOTH_MAX];  /* w x h each, as 0x00RRGGBB */
    size_t cap[HOST_SMOOTH_MAX];
    uint32_t cursor[SM_CUR_MAX];
} SmSet;
static int g_smooth_on;           /* the player's setting ([video] smooth) */
static SmSet g_sms[SM_SETS];      /* the indices and times below are under g_frame_lock */
static int g_sm_fill = -1;        /* the set the core is presenting */
static int g_sm_show = -1;        /* the set shown; -1: none, the picture is g_frame */
static int g_sm_next = -1;        /* the set that comes next, at its start */
static int g_sm_busy = -1;        /* the set a repaint reads */
static uint64_t g_sm_came;        /* when the last set came */
static uint64_t g_sm_period = 50000u; /* the time between two sets (us), on average */
static HANDLE g_pace_event;

/* with g_frame_lock held */
static void sm_leave(void)
{
    g_sm_show = -1;
    g_sm_next = -1;
    g_sm_fill = -1;
}

/* with g_frame_lock held: how far the set shown is through its step (0..1) at `t` */
static double sm_progress(uint64_t t)
{
    const SmSet *s = &g_sms[g_sm_show];
    double u = t > s->start ? (double)(t - s->start) / (double)g_sm_period : 0.0;
    return u > 1.0 ? 1.0 : u;
}

/* with g_frame_lock held: the next set is shown from now (or from its start, `force`: at once) */
static void sm_advance(uint64_t now, int force)
{
    SmSet *n;
    if (g_sm_next < 0 || (!force && now < g_sms[g_sm_next].start)) return;
    n = &g_sms[g_sm_next];
    if (force && n->start > now) n->start = now;
    if (g_sm_show >= 0) {
        /* the step before is not over yet: the way goes on from where the view is then */
        const SmSet *o = &g_sms[g_sm_show];
        double u = sm_progress(n->start);
        if (u < 1.0 && o->cw == n->cw && o->ch == n->ch) {
            double lo_x = n->m.ox - (n->m.region_w - n->cw), lo_y = n->m.oy - (n->m.region_h - n->ch);
            n->from_x += (1.0 - u) * o->from_x;
            n->from_y += (1.0 - u) * o->from_y;
            if (n->from_x > n->m.ox) n->from_x = n->m.ox; /* no further than the region goes */
            if (n->from_x < lo_x) n->from_x = lo_x;
            if (n->from_y > n->m.oy) n->from_y = n->m.oy;
            if (n->from_y < lo_y) n->from_y = lo_y;
        }
    }
    g_sm_show = g_sm_next;
    g_sm_next = -1;
}

/* how many pictures a step: about one for each refresh of the screen during a step of 50 ms */
static int smooth_phases(HWND h)
{
    MONITORINFOEXW mi;
    DEVMODEW dm;
    int hz = 60, n;
    HMONITOR mon = MonitorFromWindow(h != NULL ? h : GetDesktopWindow(), MONITOR_DEFAULTTONEAREST);
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    memset(&dm, 0, sizeof dm);
    dm.dmSize = sizeof dm;
    if (GetMonitorInfoW(mon, (MONITORINFO *)&mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
        dm.dmDisplayFrequency > 1)
        hz = (int)dm.dmDisplayFrequency;
    n = (hz + 19) / 20;
    return n < 2 ? 2 : n > HOST_SMOOTH_MAX ? HOST_SMOOTH_MAX : n;
}

static void apply_smooth(HWND h)
{
    rt_set_smooth(g_smooth_on && g_wide_on ? smooth_phases(h) : 0);
}

/* host_present() with a picture of a set.  The game's steps do not come evenly (often two close together, then a
 * longer wait), so each set is shown from one step's time after the one before, or when it comes if that is later,
 * but never more than a step's time after it came. */
static void sm_receive(const uint8_t *pixels, int w, int h, const uint32_t *palette, const HostMotion *m)
{
    SmSet *s;
    int cw = 0, ch = 0, changed = 0, last = m->phase == m->phases - 1;
    size_t i, n = (size_t)w * (size_t)h;
    if (m->phase < 0 || m->phase >= HOST_SMOOTH_MAX || w <= PANEL_W || h <= 0 || w > HOST_SMOOTH_MAX_W ||
        h > HOST_SMOOTH_MAX_H || !rt_view_layout(&cw, &ch) || cw <= 0 || ch <= 0)
        return;
    AcquireSRWLockExclusive(&g_frame_lock);
    if (m->phase == 0 || g_sm_fill < 0) { /* a new set: into one nobody reads or waits for */
        for (g_sm_fill = 0; g_sm_fill == g_sm_show || g_sm_fill == g_sm_next || g_sm_fill == g_sm_busy; g_sm_fill++) {
        }
    }
    s = &g_sms[g_sm_fill];
    if (n > s->cap[m->phase]) {
        uint32_t *b = (uint32_t *)realloc(s->pic[m->phase], n * sizeof *b);
        if (b == NULL) {
            ReleaseSRWLockExclusive(&g_frame_lock);
            return;
        }
        s->pic[m->phase] = b;
        s->cap[m->phase] = n;
    }
    for (i = 0; i < n; i++) s->pic[m->phase][i] = palette[pixels[i]];
    if (last) {
        uint64_t now = host_time_us(), start = now;
        s->m = *m;
        s->m.cursor = NULL;
        if (m->cursor != NULL && m->cursor_w > 0 && m->cursor_h > 0 && m->cursor_w * m->cursor_h <= SM_CUR_MAX) {
            memcpy(s->cursor, m->cursor, (size_t)m->cursor_w * (size_t)m->cursor_h * sizeof *s->cursor);
            s->m.cursor = s->cursor;
        }
        s->w = w;
        s->h = h;
        s->cw = cw;
        s->ch = ch;
        s->from_x = m->move_x;
        s->from_y = m->move_y;
        if (g_sm_show >= 0 && now - g_sm_came < 250000u) g_sm_period = (g_sm_period * 7u + (now - g_sm_came)) / 8u;
        g_sm_came = now;
        sm_advance(now, 1); /* one waits already: it is shown now, this one after it */
        if (g_sm_show >= 0 && g_sms[g_sm_show].cw == cw && g_sms[g_sm_show].ch == ch) {
            uint64_t even = g_sms[g_sm_show].start + g_sm_period;
            if (even > start) start = even < now + g_sm_period ? even : now + g_sm_period;
        }
        s->start = start;
        g_sm_next = g_sm_fill;
        g_sm_fill = -1;
        if (g_sm_show < 0) sm_advance(now, 1);
#ifdef SYN_DEVTEST
        {
            char line[160];
            snprintf(line, sizeof line, "devtest: step %u came at %.1f ms, shown from %.1f ms (%d pictures, moved %d,%d)",
                     m->serial, now / 1000.0, start / 1000.0, m->phases, m->move_x, m->move_y);
            host_log(line);
        }
#endif
        /* laid out and the pointer mapped as the picture a window shows: the panel and the city view */
        changed = g_fw != PANEL_W + cw || g_fh != (ch > PANEL_H ? ch : PANEL_H) || g_fcw != cw || g_fch != ch;
        g_fw = PANEL_W + cw;
        g_fh = ch > PANEL_H ? ch : PANEL_H;
        g_fcw = cw;
        g_fch = ch;
    }
    ReleaseSRWLockExclusive(&g_frame_lock);
    if (last && g_hwnd != NULL) {
        if (changed) PostMessageW(g_hwnd, WM_APP_LAYOUT, 0, 0);
        InvalidateRect(g_hwnd, NULL, FALSE);
        if (g_pace_event != NULL) SetEvent(g_pace_event);
    }
}

/* a repaint at every refresh of the screen while a step is being shown or one waits */
static DWORD WINAPI pace_thread(LPVOID unused)
{
    (void)unused;
    for (;;) {
        int animate;
        uint64_t now = host_time_us();
        AcquireSRWLockShared(&g_frame_lock);
        animate = g_sm_next >= 0 || (g_sm_show >= 0 && now < g_sms[g_sm_show].start + g_sm_period + 20000u);
        ReleaseSRWLockShared(&g_frame_lock);
        if (!animate || g_minimized || g_hwnd == NULL) {
            WaitForSingleObject(g_pace_event, 250);
            continue;
        }
        if (FAILED(DwmFlush())) Sleep(4);
        InvalidateRect(g_hwnd, NULL, FALSE);
    }
}

/* the scaled pictures (the UI thread's): the panel of a set, and each picture's region */
typedef struct SmScaled {
    unsigned serial;
    int phase, dw, dh, valid;
    Scaler *sc;
    uint32_t *buf;
    size_t cap;
} SmScaled;
static SmScaled g_smc[HOST_SMOOTH_MAX + 1]; /* [HOST_SMOOTH_MAX]: the panel */
static uint32_t *g_sm_tmp[2];
static size_t g_sm_tmp_cap[2];
static Scaler *g_sx_cur;
static uint32_t *g_sx_dst;
static int g_sx_w, g_sx_pass;

static void sx_rows(int y0, int y1)
{
    scale_run(g_sx_cur, g_sx_pass, y0, y1, g_sx_dst, g_sx_w);
}

/* `src` (sw x sh, row stride `stride`) scaled sharp to dw x dh, kept in `c` for `serial` and `phase` */
static const uint32_t *sm_scaled(SmScaled *c, unsigned serial, int phase, const uint32_t *src, int stride, int sw,
                                 int sh, int dw, int dh)
{
    size_t need = (size_t)dw * (size_t)dh;
    int pass;
    if (c->valid && c->serial == serial && c->phase == phase && c->dw == dw && c->dh == dh) return c->buf;
    c->valid = 0;
    if (c->sc == NULL && (c->sc = scale_create()) == NULL) return NULL;
    if (need > c->cap) {
        uint32_t *b = (uint32_t *)realloc(c->buf, need * sizeof *b);
        if (b == NULL) return NULL;
        c->buf = b;
        c->cap = need;
    }
    if (!scale_prepare_pixels(c->sc, src, sw, sh, stride, dw, dh)) return NULL;
    g_sx_cur = c->sc;
    g_sx_dst = c->buf;
    g_sx_w = dw;
    for (pass = 0; pass < scale_passes(c->sc); pass++) {
        g_sx_pass = pass;
        parallel_rows(sx_rows, scale_pass_rows(c->sc, pass));
    }
    c->serial = serial;
    c->phase = phase;
    c->dw = dw;
    c->dh = dh;
    c->valid = 1;
    return c->buf;
}

static uint32_t *sm_tmp(int i, size_t need)
{
    if (need > g_sm_tmp_cap[i]) {
        uint32_t *b = (uint32_t *)realloc(g_sm_tmp[i], need * sizeof *b);
        if (b == NULL) return NULL;
        g_sm_tmp[i] = b;
        g_sm_tmp_cap[i] = need;
    }
    return g_sm_tmp[i];
}

/* the pointer (w x h, 0xAARRGGBB) into `dst` (dw x dh, at `r` of the client area), each of its pixels sx x sy
 * screen pixels, its top left corner at client x, y */
static void sm_draw_cursor(uint32_t *dst, int dw, int dh, RECT r, const uint32_t *cur, int w, int h, double x,
                           double y, double sx, double sy)
{
    int cy, cx;
    for (cy = 0; cy < h; cy++) {
        int y0 = (int)floor(y + cy * sy + 0.5) - r.top, y1 = (int)floor(y + (cy + 1) * sy + 0.5) - r.top, yy;
        if (y0 < 0) y0 = 0;
        if (y1 > dh) y1 = dh;
        for (cx = 0; cx < w; cx++) {
            uint32_t c = cur[cy * w + cx];
            int x0, x1, xx;
            if ((c >> 24) == 0u) continue;
            x0 = (int)floor(x + cx * sx + 0.5) - r.left;
            x1 = (int)floor(x + (cx + 1) * sx + 0.5) - r.left;
            if (x0 < 0) x0 = 0;
            if (x1 > dw) x1 = dw;
            for (yy = y0; yy < y1; yy++)
                for (xx = x0; xx < x1; xx++) dst[(size_t)yy * (size_t)dw + (size_t)xx] = c & 0xFFFFFFu;
        }
    }
}

static void sm_blit(HDC dc, const uint32_t *px, int w, int h, RECT r)
{
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    SetDIBitsToDevice(dc, r.left, r.top, (DWORD)w, (DWORD)h, 0, 0, 0, (UINT)h, px, &bi, DIB_RGB_COLORS);
}

/* paints the set shown into the panel and the city of `v`; 0 when there is none */
static int sm_paint(HWND hw, HDC dc, const View *v)
{
    SmSet *s;
    HostMotion m;
    int set, phase, pw, ph, cwp, chp, rw, rh, W, cw, ch, X, Y, i, over_city;
    double u, fx, fy, sx, sy, ps;
    const uint32_t *pic, *pan, *reg;
    uint32_t *tp, *tc;
    uint64_t now = host_time_us();
    POINT mp;
    AcquireSRWLockExclusive(&g_frame_lock);
    set = g_sm_show;
    if (set < 0 || !v->split) {
        ReleaseSRWLockExclusive(&g_frame_lock);
        return 0;
    }
    sm_advance(now, 0);
    set = g_sm_show;
    g_sm_busy = set;
    u = sm_progress(now);
    ReleaseSRWLockExclusive(&g_frame_lock);
    s = &g_sms[set];
    m = s->m;
    if (u < 0.0) u = 0.0;
    if (u > 1.0) u = 1.0;
    phase = (int)(u * m.phases);
    if (phase > m.phases - 1) phase = m.phases - 1;
    pic = s->pic[phase];
    W = s->w;
    cw = s->cw;
    ch = s->ch;
    rw = m.region_w;
    rh = m.region_h;
    /* where the city view is in the region now (game pixels) */
    fx = m.ox - (1.0 - u) * s->from_x;
    fy = m.oy - (1.0 - u) * s->from_y;
#ifdef SYN_DEVTEST
    {
        char line[200];
        snprintf(line, sizeof line, "devtest: paint at %.1f ms: step %u picture %d of %d at %.2f, view at %.1f,%.1f of %d,%d",
                 now / 1000.0, m.serial, phase + 1, m.phases, u, fx - m.ox, fy - m.oy, m.move_x, m.move_y);
        host_log(line);
    }
#endif
    pw = v->panel.right - v->panel.left;
    ph = v->panel.bottom - v->panel.top;
    cwp = v->city.right - v->city.left;
    chp = v->city.bottom - v->city.top;
#ifdef SYN_DEVTEST
    if (!devtest_pointer(&mp))
#endif
    {
        GetCursorPos(&mp);
        ScreenToClient(hw, &mp);
    }
    over_city = mp.x >= v->city.left;
    sx = (double)cwp / cw;
    sy = (double)chp / ch;
    ps = (double)pw / PANEL_W;
    if (g_crt_on) {
        /* the CRT filter works on the game's pixels: the parts at the game's size, the city view at the nearest
         * whole pixel of its way */
        int gx = (int)floor(fx + 0.5), gy = (int)floor(fy + 0.5), y;
        RECT pr = {0, 0, PANEL_W, PANEL_H}, cr = {0, 0, cw, ch};
        if (gx < 0) gx = 0;
        if (gy < 0) gy = 0;
        if (gx > rw - cw) gx = rw - cw;
        if (gy > rh - ch) gy = rh - ch;
        tp = sm_tmp(0, (size_t)PANEL_W * PANEL_H);
        tc = sm_tmp(1, (size_t)cw * (size_t)ch);
        if (tp == NULL || tc == NULL) goto done;
        for (y = 0; y < PANEL_H; y++) memcpy(tp + y * PANEL_W, pic + (size_t)y * (size_t)W, PANEL_W * sizeof *tp);
        for (y = 0; y < ch; y++)
            memcpy(tc + (size_t)y * (size_t)cw, pic + (size_t)(gy + y) * (size_t)W + PANEL_W + gx, (size_t)cw * sizeof *tc);
        if (m.cursor != NULL) { /* at the scale of the part its hot spot is over, on both parts (in their pixels) */
            double cs = over_city ? sx : ps, ct = over_city ? sy : ps;
            double x = mp.x - m.hot_x * cs, y = mp.y - m.hot_y * ct;
            sm_draw_cursor(tp, PANEL_W, PANEL_H, pr, m.cursor, m.cursor_w, m.cursor_h, (x - v->panel.left) / ps,
                           (y - v->panel.top) / ps, cs / ps, ct / ps);
            sm_draw_cursor(tc, cw, ch, cr, m.cursor, m.cursor_w, m.cursor_h, (x - v->city.left) / sx,
                           (y - v->city.top) / sy, cs / sx, ct / sy);
        }
        if (!crt_draw(dc, tp, PANEL_W, PANEL_H, v->panel)) blit(dc, tp, PANEL_W, 0, PANEL_W, PANEL_H, v->panel);
        if (!crt_draw(dc, tc, cw, ch, v->city)) blit(dc, tc, cw, 0, cw, ch, v->city);
        goto done;
    }
    /* the parts scaled: the panel once a set, each picture's region once */
    pan = sm_scaled(&g_smc[HOST_SMOOTH_MAX], m.serial, 0, s->pic[m.phases - 1], W, PANEL_W, PANEL_H, pw, ph);
    {
        int dw = (int)floor(rw * sx + 0.5), dh = (int)floor(rh * sy + 0.5);
        reg = sm_scaled(&g_smc[phase], m.serial, phase, pic + PANEL_W, W, rw, rh, dw, dh);
        X = (int)floor(fx * sx + 0.5);
        Y = (int)floor(fy * sy + 0.5);
        if (X > dw - cwp) X = dw - cwp;
        if (Y > dh - chp) Y = dh - chp;
        if (X < 0) X = 0;
        if (Y < 0) Y = 0;
        tp = sm_tmp(0, (size_t)pw * (size_t)ph);
        tc = sm_tmp(1, (size_t)cwp * (size_t)chp);
        if (pan == NULL || reg == NULL || tp == NULL || tc == NULL || dw < cwp || dh < chp) goto done;
        memcpy(tp, pan, (size_t)pw * (size_t)ph * sizeof *tp);
        for (i = 0; i < chp; i++)
            memcpy(tc + (size_t)i * (size_t)cwp, reg + (size_t)(Y + i) * (size_t)dw + X, (size_t)cwp * sizeof *tc);
    }
    if (m.cursor != NULL) { /* at the scale of the part its hot spot is over, on both parts */
        double cs = over_city ? sx : ps, ct = over_city ? sy : ps;
        double x = mp.x - m.hot_x * cs, y = mp.y - m.hot_y * ct;
        sm_draw_cursor(tp, pw, ph, v->panel, m.cursor, m.cursor_w, m.cursor_h, x, y, cs, ct);
        sm_draw_cursor(tc, cwp, chp, v->city, m.cursor, m.cursor_w, m.cursor_h, x, y, cs, ct);
    }
    sm_blit(dc, tp, pw, ph, v->panel);
    sm_blit(dc, tc, cwp, chp, v->city);
done:
    AcquireSRWLockExclusive(&g_frame_lock);
    g_sm_busy = -1;
    ReleaseSRWLockExclusive(&g_frame_lock);
    return 1;
}

/* the client area into `dc` */
static void paint_dc(HWND h, HDC dc)
{
    HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RECT c;
    View v;
    int n, i, saved;
    GetClientRect(h, &c);
    AcquireSRWLockShared(&g_frame_lock);
    v = view_of(h, g_fw, g_fh, g_fcw, g_fch);
    ReleaseSRWLockShared(&g_frame_lock);
    /* the bars around the picture (and between its parts) */
    saved = SaveDC(dc);
    ExcludeClipRect(dc, v.panel.left, v.panel.top, v.panel.right, v.panel.bottom);
    if (v.split) ExcludeClipRect(dc, v.city.left, v.city.top, v.city.right, v.city.bottom);
    FillRect(dc, &c, black);
    RestoreDC(dc, saved);
    if (!v.split && movie_paint(dc, v.pic)) {
        return;
    }
    if (v.split && sm_paint(h, dc, &v)) {
        return;
    }
    AcquireSRWLockShared(&g_frame_lock);
    v = view_of(h, g_fw, g_fh, g_fcw, g_fch); /* the picture may have changed meanwhile */
    if (g_fw <= 0) {
        ReleaseSRWLockShared(&g_frame_lock);
        FillRect(dc, &v.pic, black);
        return;
    }
    if (v.split) {
        n = 2;
        g_parts[0].sx = 0;
        g_parts[0].sw = PANEL_W;
        g_parts[0].sh = PANEL_H;
        g_parts[0].r = v.panel;
        g_parts[1].sx = PANEL_W;
        g_parts[1].sw = v.cw;
        g_parts[1].sh = v.ch;
        g_parts[1].r = v.city;
    } else {
        n = 1;
        g_parts[0].sx = 0;
        g_parts[0].sw = g_fw;
        g_parts[0].sh = g_fh;
        g_parts[0].r = v.pic;
    }
    if (!g_crt_on) {
        for (i = 0; i < n; i++)
            blit_pixels(dc, i, g_frame, g_fw, g_parts[i].sx, g_parts[i].sw, g_parts[i].sh, g_parts[i].r);
        ReleaseSRWLockShared(&g_frame_lock);
        return;
    }
    /* the CRT filter takes a while: the parts are copied, and the game goes on meanwhile */
    for (i = 0; i < n; i++) {
        Part *p = &g_parts[i];
        size_t need = (size_t)p->sw * (size_t)p->sh;
        int y;
        if (need > p->cap) {
            uint32_t *b = (uint32_t *)realloc(p->copy, need * sizeof *b);
            if (b == NULL) {
                p->sw = 0;
                continue;
            }
            p->copy = b;
            p->cap = need;
        }
        for (y = 0; y < p->sh; y++)
            memcpy(p->copy + (size_t)y * (size_t)p->sw, g_frame + (size_t)y * (size_t)g_fw + p->sx,
                   (size_t)p->sw * sizeof *p->copy);
    }
    ReleaseSRWLockShared(&g_frame_lock);
    for (i = 0; i < n; i++) {
        Part *p = &g_parts[i];
        if (p->sw <= 0) continue;
        if (!crt_draw(dc, p->copy, p->sw, p->sh, p->r)) blit(dc, p->copy, p->sw, 0, p->sw, p->sh, p->r);
    }
}

static void paint(HWND h)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    paint_dc(h, dc);
    EndPaint(h, &ps);
}

#ifdef SYN_DEVTEST
void win32_paint_to(HWND h, HDC dc)
{
    paint_dc(h, dc);
}
#endif

/* ==== sound (waveOut, fed from a ring the game thread fills) ============================================ */
#define AUD_RATE 44100
#define AUD_RING 32768u   /* frames */
#define AUD_BLOCK 1024u   /* frames per waveOut buffer */
#define AUD_NBUF 4
static SRWLOCK g_aud_lock = SRWLOCK_INIT;
static int16_t g_ring[AUD_RING * 2];
static uint32_t g_ring_r, g_ring_w; /* frame counters */
static HWAVEOUT g_wo;
static WAVEHDR g_hdr[AUD_NBUF];
static int16_t g_buf[AUD_NBUF][AUD_BLOCK * 2];
static HANDLE g_aud_event, g_aud_thread;
static volatile LONG g_aud_stop;

int host_audio_rate(void)
{
    return AUD_RATE;
}

void host_audio_push(const int16_t *frames, size_t count)
{
    size_t i;
    AcquireSRWLockExclusive(&g_aud_lock);
    for (i = 0; i < count; i++) {
        uint32_t k = g_ring_w % AUD_RING;
        g_ring[k * 2] = frames[i * 2];
        g_ring[k * 2 + 1] = frames[i * 2 + 1];
        g_ring_w++;
    }
    if (g_ring_w - g_ring_r > AUD_RING) g_ring_r = g_ring_w - AUD_RING;
    ReleaseSRWLockExclusive(&g_aud_lock);
}

static void audio_fill(int16_t *out)
{
    uint32_t i, have;
    AcquireSRWLockExclusive(&g_aud_lock);
    have = g_ring_w - g_ring_r;
    /* the game's clock and the sound card's drift apart a little: keep the delay near two blocks */
    if (have > AUD_BLOCK * 6u) {
        g_ring_r = g_ring_w - AUD_BLOCK * 2u;
        have = AUD_BLOCK * 2u;
    }
    for (i = 0; i < AUD_BLOCK; i++) {
        if (i < have) {
            uint32_t k = (g_ring_r + i) % AUD_RING;
            out[i * 2] = g_ring[k * 2];
            out[i * 2 + 1] = g_ring[k * 2 + 1];
        } else {
            out[i * 2] = out[i * 2 + 1] = 0;
        }
    }
    g_ring_r += have < AUD_BLOCK ? have : AUD_BLOCK;
    ReleaseSRWLockExclusive(&g_aud_lock);
}

static DWORD WINAPI audio_thread(LPVOID unused)
{
    int i;
    (void)unused;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    for (i = 0; i < AUD_NBUF; i++) {
        memset(g_buf[i], 0, sizeof g_buf[i]);
        g_hdr[i].lpData = (LPSTR)g_buf[i];
        g_hdr[i].dwBufferLength = sizeof g_buf[i];
        waveOutPrepareHeader(g_wo, &g_hdr[i], sizeof g_hdr[i]);
        waveOutWrite(g_wo, &g_hdr[i], sizeof g_hdr[i]);
    }
    while (!g_aud_stop) {
        WaitForSingleObject(g_aud_event, 50);
        for (i = 0; i < AUD_NBUF; i++) {
            if (g_hdr[i].dwFlags & WHDR_DONE) {
                audio_fill(g_buf[i]);
                waveOutWrite(g_wo, &g_hdr[i], sizeof g_hdr[i]);
            }
        }
    }
    return 0;
}

static void audio_start(void)
{
    WAVEFORMATEX f;
    memset(&f, 0, sizeof f);
    f.wFormatTag = WAVE_FORMAT_PCM;
    f.nChannels = 2;
    f.nSamplesPerSec = AUD_RATE;
    f.wBitsPerSample = 16;
    f.nBlockAlign = 4;
    f.nAvgBytesPerSec = AUD_RATE * 4;
    g_aud_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (waveOutOpen(&g_wo, WAVE_MAPPER, &f, (DWORD_PTR)g_aud_event, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
        g_wo = NULL;
        host_log("sound: no output device");
        return;
    }
    g_aud_thread = CreateThread(NULL, 0, audio_thread, NULL, 0, NULL);
}

static void audio_stop(void)
{
    int i;
    if (g_wo == NULL) return;
    InterlockedExchange(&g_aud_stop, 1);
    SetEvent(g_aud_event);
    WaitForSingleObject(g_aud_thread, 1000);
    waveOutReset(g_wo);
    for (i = 0; i < AUD_NBUF; i++) waveOutUnprepareHeader(g_wo, &g_hdr[i], sizeof g_hdr[i]);
    waveOutClose(g_wo);
    g_wo = NULL;
}

/* ==== the game thread ==================================================================================== */
int host_should_quit(void)
{
    return g_quit != 0;
}

static wchar_t g_fatal_text[1100];

void host_fatal(const char *text)
{
    MultiByteToWideChar(CP_UTF8, 0, text, -1, g_fatal_text, (int)(sizeof g_fatal_text / sizeof g_fatal_text[0]));
    if (g_hwnd != NULL && GetCurrentThreadId() != GetWindowThreadProcessId(g_hwnd, NULL)) {
        /* the game thread: let the UI thread show it, then end here */
        SendMessageW(g_hwnd, WM_APP_FATAL, 0, 0);
        ExitThread(3);
    }
    ClipCursor(NULL);
    MessageBoxW(g_hwnd, g_fatal_text, APP_CAPTIONW, MB_OK | MB_ICONERROR);
    ExitProcess(3);
}

static DWORD WINAPI game_thread(LPVOID unused)
{
    (void)unused;
    game_main(&g_opt);
    InterlockedExchange(&g_game_done, 1);
    if (g_hwnd != NULL) PostMessageW(g_hwnd, WM_APP_GAME_DONE, 0, 0);
    return 0;
}

/* in full screen the pointer stays on the picture while the game has the focus (on several monitors it would
 * otherwise wander onto another one, where a click goes to another program); in a window too while it is
 * captured (g_captured).  Free in menus and
 * dialogs and while the window is moved or sized.  Called again whenever the picture changes its shape. */
static void update_clip(void)
{
    int want = (g_full || g_captured) && !g_minimized && !g_modal && !g_in_menu && !g_sizing &&
               GetForegroundWindow() == g_hwnd;
    if (want) {
        RECT r = current_view(g_hwnd).pic;
        MapWindowPoints(g_hwnd, NULL, (POINT *)&r, 2);
        ClipCursor(&r);
        g_clipped = 1;
    } else if (g_clipped) {
        ClipCursor(NULL);
        g_clipped = 0;
    }
}

static void update_pause(void)
{
    rt_set_paused(g_minimized || g_modal);
    update_clip();
}

/* ==== the colour preference (as Civ64: DWM's title bar attribute, uxtheme's ordinals for the menus) ===== */
#define THEME_DARK_BG RGB(32, 32, 32)
#define THEME_DARK_FIELD RGB(43, 43, 43)
#define THEME_DARK_TEXT RGB(255, 255, 255)
#define THEME_DARK_LINK RGB(96, 205, 255)

typedef int(WINAPI *ThemeModeFn)(int);
typedef BOOL(WINAPI *ThemeWindowFn)(HWND, BOOL);
typedef void(WINAPI *ThemeVoidFn)(void);
static ThemeModeFn g_ux_mode;
static ThemeWindowFn g_ux_window;
static ThemeVoidFn g_ux_refresh;
static ThemeVoidFn g_ux_flush;
static int g_ux_tried;
static DWORD g_os_build;
static int g_dark;

static DWORD os_build(void)
{
    typedef LONG(WINAPI * VersionFn)(OSVERSIONINFOW *);
    OSVERSIONINFOW v;
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    VersionFn fn = nt != NULL ? (VersionFn)GetProcAddress(nt, "RtlGetVersion") : NULL;
    memset(&v, 0, sizeof v);
    v.dwOSVersionInfoSize = sizeof v;
    if (fn == NULL || fn(&v) != 0 || v.dwMajorVersion < 10u) return 0u;
    return v.dwBuildNumber;
}

static void theme_load(void)
{
    HMODULE ux;
    if (g_ux_tried) return;
    g_ux_tried = 1;
    g_os_build = os_build();
    if (g_os_build < 18362u || (ux = LoadLibraryExW(L"uxtheme.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32)) == NULL)
        return;
    g_ux_mode = (ThemeModeFn)GetProcAddress(ux, MAKEINTRESOURCEA(135));
    g_ux_window = (ThemeWindowFn)GetProcAddress(ux, MAKEINTRESOURCEA(133));
    g_ux_refresh = (ThemeVoidFn)GetProcAddress(ux, MAKEINTRESOURCEA(104));
    g_ux_flush = (ThemeVoidFn)GetProcAddress(ux, MAKEINTRESOURCEA(136));
    if (g_ux_mode == NULL || g_ux_window == NULL || g_ux_refresh == NULL || g_ux_flush == NULL) {
        g_ux_mode = NULL;
        g_ux_window = NULL;
        g_ux_refresh = NULL;
        g_ux_flush = NULL;
    }
}

/* 1 when the system's app mode is dark (light when it records none) */
static int theme_wanted(void)
{
    DWORD v = 1u, n = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, NULL, &v, &n) != ERROR_SUCCESS)
        return 0;
    return v == 0u;
}

static int theme_setting(LPARAM l)
{
    return l != 0 && CompareStringOrdinal((LPCWCH)l, -1, L"ImmersiveColorSet", -1, TRUE) == CSTR_EQUAL;
}

static void theme_window(HWND h, int dark)
{
    BOOL on = dark ? TRUE : FALSE;
    theme_load();
    if (g_ux_window != NULL) (void)g_ux_window(h, on);
    if (g_os_build >= 17763u) (void)DwmSetWindowAttribute(h, g_os_build >= 18985u ? 20u : 19u, &on, sizeof on);
}

static void theme_apply(int redraw)
{
    theme_load();
    g_dark = theme_wanted();
    if (g_ux_mode != NULL) {
        (void)g_ux_mode(g_dark ? 2 : 3); /* ForceDark / ForceLight: the menus follow the title bar */
        g_ux_refresh();
        g_ux_flush();
    }
    if (g_hwnd != NULL) {
        theme_window(g_hwnd, g_dark);
        if (redraw)
            SetWindowPos(g_hwnd, NULL, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
}

/* ==== the About box (Civ64's layout: icon, credits, link, licences, an owner-drawn OK) ================= */
#define IDC_ABOUT_ICON 201
#define IDC_ABOUT_LINK 202
#define IDC_ABOUT_LICENSE 203

static const wchar_t g_license[] =
    L"MIT License\r\n\r\n"
    L"Copyright (c) 2026 Onur BUYUKCAGLAR\r\n\r\n"
    L"Permission is hereby granted, free of charge, to any person obtaining a copy of this "
    L"software and associated documentation files (the \"Software\"), to deal in the Software "
    L"without restriction, including without limitation the rights to use, copy, modify, merge, "
    L"publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons "
    L"to whom the Software is furnished to do so, subject to the following conditions:\r\n\r\n"
    L"The above copyright notice and this permission notice shall be included in all copies or "
    L"substantial portions of the Software.\r\n\r\n"
    L"THE SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, "
    L"INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR "
    L"PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE "
    L"FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR "
    L"OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER "
    L"DEALINGS IN THE SOFTWARE.\r\n\r\n"
    L"The licence covers this port's own code (" APP_CAPTIONW L"). Syndicate, Syndicate: American "
    L"Revolt and Syndicate Plus, their programs, sound drivers and data belong to their owners; they are "
    L"not part of this software, which needs a copy of the original game to run.";

typedef struct Tmpl {
    WORD buf[512];
    size_t n;
} Tmpl;

static void t_word(Tmpl *t, WORD w)
{
    if (t->n < 512u) t->buf[t->n++] = w;
}

static void t_str(Tmpl *t, const wchar_t *s)
{
    do {
        t_word(t, (WORD)*s);
    } while (*s++ != L'\0');
}

static void t_item(Tmpl *t, DWORD style, short x, short y, short cx, short cy, WORD id, WORD cls,
                   const wchar_t *text)
{
    if (t->n & 1u) t_word(t, 0);
    t_word(t, LOWORD(style));
    t_word(t, HIWORD(style));
    t_word(t, 0);
    t_word(t, 0);
    t_word(t, (WORD)x);
    t_word(t, (WORD)y);
    t_word(t, (WORD)cx);
    t_word(t, (WORD)cy);
    t_word(t, id);
    t_word(t, 0xFFFF);
    t_word(t, cls);
    t_str(t, text);
    t_word(t, 0);
}

static int g_about_dark;
static HBRUSH g_about_bg, g_about_field;

static void about_theme(HWND dlg)
{
    HWND c = GetDlgItem(dlg, IDC_ABOUT_LICENSE);
    g_about_dark = theme_wanted();
    theme_window(dlg, g_about_dark);
    if (c != NULL) {
        if (g_ux_window != NULL) (void)g_ux_window(c, g_about_dark ? TRUE : FALSE);
        SetWindowTheme(c, g_about_dark ? L"DarkMode_Explorer" : NULL, NULL);
        SendMessageW(c, WM_THEMECHANGED, 0u, 0);
    }
    if ((c = GetDlgItem(dlg, IDOK)) != NULL) InvalidateRect(c, NULL, TRUE);
}

/* the OK button: no Windows theme draws a dark push button, so it is owner-drawn (as Civ64's) */
static void about_button(const DRAWITEMSTRUCT *di)
{
    RECT r = di->rcItem;
    wchar_t text[32];
    int pressed = (di->itemState & ODS_SELECTED) != 0u;
    int focus = (di->itemState & ODS_FOCUS) != 0u;
    HFONT font = (HFONT)SendMessageW(di->hwndItem, WM_GETFONT, 0u, 0);
    HGDIOBJ old = font != NULL ? SelectObject(di->hDC, font) : NULL;
    text[0] = L'\0';
    GetWindowTextW(di->hwndItem, text, (int)(sizeof text / sizeof text[0]));
    if (g_about_dark) {
        HBRUSH face = CreateSolidBrush(pressed ? RGB(45, 45, 45) : RGB(60, 60, 60));
        HBRUSH edge = CreateSolidBrush(focus ? THEME_DARK_LINK : RGB(100, 100, 100));
        if (g_about_bg != NULL) FillRect(di->hDC, &r, g_about_bg);
        if (face != NULL) {
            FillRect(di->hDC, &r, face);
            DeleteObject(face);
        }
        if (edge != NULL) {
            FrameRect(di->hDC, &r, edge);
            DeleteObject(edge);
        }
        SetTextColor(di->hDC, THEME_DARK_TEXT);
    } else {
        HTHEME th = OpenThemeData(di->hwndItem, L"BUTTON");
        if (th != NULL) {
            FillRect(di->hDC, &r, GetSysColorBrush(COLOR_BTNFACE));
            DrawThemeBackground(th, di->hDC, BP_PUSHBUTTON, pressed ? PBS_PRESSED : PBS_DEFAULTED, &r, NULL);
            CloseThemeData(th);
        } else {
            DrawFrameControl(di->hDC, &r, DFC_BUTTON, DFCS_BUTTONPUSH | (pressed ? DFCS_PUSHED : 0u));
        }
        SetTextColor(di->hDC, GetSysColor(COLOR_BTNTEXT));
        if (focus && (di->itemState & ODS_NOFOCUSRECT) == 0u) {
            RECT f = r;
            InflateRect(&f, -3, -3);
            DrawFocusRect(di->hDC, &f);
        }
    }
    SetBkMode(di->hDC, TRANSPARENT);
    if (pressed) OffsetRect(&r, 1, 1);
    DrawTextW(di->hDC, text, -1, &r,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | ((di->itemState & ODS_NOACCEL) ? DT_HIDEPREFIX : 0u));
    if (old != NULL) SelectObject(di->hDC, old);
}

static INT_PTR CALLBACK about_proc(HWND dlg, UINT msg, WPARAM w, LPARAM l)
{
    switch (msg) {
    case WM_INITDIALOG: {
        HICON icon = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1), IMAGE_ICON,
                                       GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
        if (icon != NULL) SendDlgItemMessageW(dlg, IDC_ABOUT_ICON, STM_SETICON, (WPARAM)icon, 0);
        SetDlgItemTextW(dlg, IDC_ABOUT_LICENSE, g_license);
        g_about_bg = CreateSolidBrush(THEME_DARK_BG);
        g_about_field = CreateSolidBrush(THEME_DARK_FIELD);
        about_theme(dlg);
        SetFocus(GetDlgItem(dlg, IDOK));
        return FALSE;
    }
    case WM_DESTROY:
        if (g_about_bg != NULL) DeleteObject(g_about_bg);
        if (g_about_field != NULL) DeleteObject(g_about_field);
        g_about_bg = g_about_field = NULL;
        break;
    case WM_SETTINGCHANGE:
        if (theme_setting(l)) {
            about_theme(dlg);
            RedrawWindow(dlg, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
        }
        break;
    case WM_DRAWITEM:
        if (w == IDOK) {
            about_button((const DRAWITEMSTRUCT *)l);
            return TRUE;
        }
        break;
    case WM_CTLCOLORDLG:
        if (g_about_dark && g_about_bg != NULL) return (INT_PTR)g_about_bg;
        break;
    case WM_CTLCOLORSTATIC: {
        int dark = g_about_dark && g_about_bg != NULL && g_about_field != NULL;
        if ((HWND)l == GetDlgItem(dlg, IDC_ABOUT_LINK)) {
            SetTextColor((HDC)w, dark ? THEME_DARK_LINK : RGB(0, 0, 204));
            SetBkMode((HDC)w, TRANSPARENT);
            return (INT_PTR)(dark ? g_about_bg : GetSysColorBrush(COLOR_BTNFACE));
        }
        if (dark) {
            int field = (HWND)l == GetDlgItem(dlg, IDC_ABOUT_LICENSE);
            SetTextColor((HDC)w, THEME_DARK_TEXT);
            SetBkColor((HDC)w, field ? THEME_DARK_FIELD : THEME_DARK_BG);
            return (INT_PTR)(field ? g_about_field : g_about_bg);
        }
        break;
    }
    case WM_SETCURSOR:
        if ((HWND)w == GetDlgItem(dlg, IDC_ABOUT_LINK)) {
            SetCursor(LoadCursorW(NULL, MAKEINTRESOURCEW(32649))); /* IDC_HAND */
            SetWindowLongPtrW(dlg, DWLP_MSGRESULT, TRUE);
            return TRUE;
        }
        break;
    case WM_COMMAND:
        if (LOWORD(w) == IDC_ABOUT_LINK && HIWORD(w) == STN_CLICKED) {
            ShellExecuteW(dlg, L"open", ABOUT_URL, NULL, NULL, SW_SHOWNORMAL);
            return TRUE;
        }
        if (LOWORD(w) == IDOK || LOWORD(w) == IDCANCEL) {
            EndDialog(dlg, 1);
            return TRUE;
        }
        break;
    default:
        break;
    }
    return FALSE;
}

static const wchar_t g_about_title[] = L"About " APP_CAPTIONW L" v" APP_VERSIONW;

static void about(void)
{
    Tmpl t;
    DWORD style = DS_MODALFRAME | DS_SETFONT | DS_CENTER | WS_POPUP | WS_CAPTION | WS_SYSMENU;
    memset(&t, 0, sizeof t);
    t_word(&t, LOWORD(style));
    t_word(&t, HIWORD(style));
    t_word(&t, 0);
    t_word(&t, 0);
    t_word(&t, 7); /* items */
    t_word(&t, 0);
    t_word(&t, 0);
    t_word(&t, 260);
    t_word(&t, 196);
    t_word(&t, 0); /* no menu */
    t_word(&t, 0); /* the dialog class */
    t_str(&t, g_about_title);
    t_word(&t, 9);
    t_str(&t, L"Segoe UI");
    t_item(&t, WS_CHILD | WS_VISIBLE | SS_ICON, 10, 10, 21, 20, IDC_ABOUT_ICON, 0x0082, L"");
    t_item(&t, WS_CHILD | WS_VISIBLE | SS_LEFT, 42, 10, 208, 9, 0xFFFF, 0x0082, L"64bit version by Onur BUYUKCAGLAR");
    t_item(&t, WS_CHILD | WS_VISIBLE | SS_LEFT, 42, 21, 208, 9, 0xFFFF, 0x0082, L"with Anthropic Claude AI assistance");
    t_item(&t, WS_CHILD | WS_VISIBLE | WS_TABSTOP | SS_LEFT | SS_NOTIFY, 42, 32, 208, 9, IDC_ABOUT_LINK, 0x0082,
           ABOUT_URL);
    t_item(&t, WS_CHILD | WS_VISIBLE | SS_LEFT, 10, 48, 240, 9, 0xFFFF, 0x0082, L"Licenses:");
    t_item(&t, WS_CHILD | WS_VISIBLE | WS_BORDER | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL, 10, 59,
           240, 108, IDC_ABOUT_LICENSE, 0x0081, L"");
    t_item(&t, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 200, 174, 50, 15, IDOK, 0x0080, L"OK");
    g_modal++;
    update_pause();
    DialogBoxIndirectParamW(GetModuleHandleW(NULL), (LPCDLGTEMPLATEW)t.buf, g_hwnd, about_proc, 0);
    g_modal--;
    update_pause();
}

/* ==== full screen ======================================================================================== */
/* full screen: the window covers its monitor (again, after the monitor's resolution or scale changed) */
static void fit_monitor(void)
{
    MONITORINFO mi = {sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST), &mi); /* the window's own monitor */
    SetWindowPos(g_hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                 mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
}

static void set_fullscreen(int on)
{
    DWORD style = (DWORD)GetWindowLongW(g_hwnd, GWL_STYLE);
    if (on == g_full) return;
    if (on) {
        GetWindowPlacement(g_hwnd, &g_place);
        SetWindowLongW(g_hwnd, GWL_STYLE, (LONG)(style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
        fit_monitor();
    } else {
        SetWindowLongW(g_hwnd, GWL_STYLE, (LONG)((style & ~WS_POPUP) | WS_OVERLAPPEDWINDOW));
        SetWindowPlacement(g_hwnd, &g_place);
        SetWindowPos(g_hwnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    g_full = on;
    CheckMenuItem(GetSystemMenu(g_hwnd, FALSE), SC_APP_FULLSCREEN, on ? MF_CHECKED : MF_UNCHECKED);
    set_captured(0); /* full screen keeps the pointer on the picture anyway; in the window a click captures it */
}

/* ==== input ============================================================================================== */
static uint8_t g_keys_down[512]; /* by scancode (+256 for extended keys) */
static int g_buttons;

static void key(UINT vk, LPARAM l, int down)
{
    uint32_t sc = (uint32_t)((l >> 16) & 0xFF);
    int ext = (int)((l >> 24) & 1);
    if (vk == VK_PAUSE) return; /* its scancode sequence is unlike any other key's */
    if (vk == VK_NUMLOCK) ext = 0; /* Windows reports Num Lock as an extended key, the keyboard does not */
    if (sc == 0) return;
    g_keys_down[sc + (ext ? 256u : 0u)] = (uint8_t)down;
    rt_key_event(ext ? (0xE000u | sc) : sc, down);
}

/* Alt is passed to the game only once another key comes with it (or alone on release), so that the window's
 * Alt shortcuts never reach the game */
static int g_alt_held, g_alt_used, g_alt_sent;
static LPARAM g_alt_l;
static uint8_t g_swallow[256]; /* key releases that belong to a shortcut */

static void alt_release_held(void)
{
    if (g_alt_held && !g_alt_sent) {
        key(VK_MENU, g_alt_l, 1);
        g_alt_sent = 1;
    }
}

static void release_all(void)
{
    int i;
    g_alt_held = g_alt_sent = 0;
    memset(g_swallow, 0, sizeof g_swallow);
    for (i = 0; i < 512; i++) {
        if (g_keys_down[i]) {
            g_keys_down[i] = 0;
            rt_key_event(i >= 256 ? (0xE000u | (uint32_t)(i - 256)) : (uint32_t)i, 0);
        }
    }
    if (g_buttons) {
        g_buttons = 0;
        rt_mouse_buttons(0);
    }
}

static int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* a * b / c, rounded down (c > 0) */
static int muldiv_floor(int a, int b, int c)
{
    long long p = (long long)a * b;
    return (int)(p >= 0 ? p / c : -((-p + c - 1) / c));
}

static void mouse_pos(HWND h, LPARAM l)
{
    int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l), fw, fh, fx, fy;
    View v;
    RECT r;
    AcquireSRWLockShared(&g_frame_lock);
    fw = g_fw;
    fh = g_fh;
    v = view_of(h, fw, fh, g_fcw, g_fch);
    ReleaseSRWLockShared(&g_frame_lock);
    if (v.split) {
        /* the mission view: the pixel of the picture under the pointer, in the panel or in the city, as a
         * fraction of the whole picture (wide.c maps it back the same way) */
        int px, py;
        if (x < v.city.left) {
            r = v.panel;
            if (r.right - r.left <= 0 || r.bottom - r.top <= 0) return;
            px = clampi(muldiv_floor(x - r.left, PANEL_W, r.right - r.left), 0, PANEL_W - 1);
            py = clampi(muldiv_floor(y - r.top, PANEL_H, r.bottom - r.top), 0, PANEL_H - 1);
        } else {
            r = v.city;
            if (r.right - r.left <= 0 || r.bottom - r.top <= 0) return;
            px = PANEL_W + clampi(muldiv_floor(x - r.left, v.cw, r.right - r.left), 0, v.cw - 1);
            py = clampi(muldiv_floor(y - r.top, v.ch, r.bottom - r.top), 0, v.ch - 1);
        }
        fx = (int)(((long long)px * 65536 + 32768) / fw);
        fy = (int)(((long long)py * 65536 + 32768) / fh);
        rt_mouse_move(clampi(fx, 0, 65535), clampi(fy, 0, 65535));
        return;
    }
    r = v.pic;
    {
        int w = r.right - r.left, hh = r.bottom - r.top;
        if (w <= 1 || hh <= 1) return;
        fx = (int)((long long)(x - r.left) * 65535 / (w - 1));
        fy = (int)((long long)(y - r.top) * 65535 / (hh - 1));
    }
    rt_mouse_move(clampi(fx, 0, 65535), clampi(fy, 0, 65535));
}

/* the pointer captured in a window, or released; the title bar says how to release it */
static void set_captured(int on)
{
    on = on && !g_full;
    if (on != g_captured) {
        g_captured = on;
        if (g_hwnd != NULL)
            SetWindowTextW(g_hwnd, on ? APP_CAPTIONW L" - Mouse captured ALT+M to release" : APP_CAPTIONW);
    }
    update_clip();
}

static void mouse_buttons(HWND h, WPARAM w)
{
    int b = ((w & MK_LBUTTON) ? 1 : 0) | ((w & MK_RBUTTON) ? 2 : 0) | ((w & MK_MBUTTON) ? 4 : 0);
    if (b && !g_buttons) {
        SetCapture(h);
        if (!g_full && !g_captured) set_captured(1); /* a click in the window takes the pointer in */
    }
    if (!b && g_buttons) ReleaseCapture();
    g_buttons = b;
    rt_mouse_buttons(b);
}


static void toggle_hd(HWND h)
{
    g_hd_on = !g_hd_on;
    movies_set_enabled(g_hd_on);
    CheckMenuItem(GetSystemMenu(h, FALSE), SC_APP_HD, g_hd_on ? MF_CHECKED : MF_UNCHECKED);
    if (g_ini[0]) WritePrivateProfileStringW(L"video", L"hdmovies", g_hd_on ? L"1" : L"0", g_ini);
    InvalidateRect(h, NULL, FALSE);
}

/* how much city, in game pixels, fits beside the panel at a zoom level (at 0 the 400 lines fill the height, as
 * the panel does) */
static void view_size(int cw, int ch, int level, int *vw, int *vh)
{
    double f = fit_scale(cw, ch), z = zoom_scale(f, level);
    *vw = *vh = 0;
    if (f <= 0.0 || z <= 0.0) return;
    if (level == 0) {
        *vw = (int)(cw / f) - PANEL_W;
        *vh = PANEL_H;
    } else {
        *vw = (int)((cw - (int)(PANEL_W * f + 0.5)) / z);
        *vh = (int)(ch / z);
    }
}

/* the furthest zoom out: game pixels no smaller than screen pixels, and no more city than the core draws */
static int zoom_min(int cw, int ch)
{
    int level, vw, vh;
    for (level = 0; level > -8 * ZOOM_STEPS; level--) {
        view_size(cw, ch, level - 1, &vw, &vh);
        if (zoom_scale(fit_scale(cw, ch), level - 1) < 1.0 || vw > HOST_VIEW_MAX_W - PANEL_W + 31 ||
            vh > HOST_VIEW_MAX_H + 15)
            break;
    }
    return level;
}

/* the mission view fills the window (or the screen): the core is told how much city fits beside the panel */
static void apply_wide(HWND h)
{
    RECT c;
    int vw, vh;
    if (h == NULL || !g_wide_on || !GetClientRect(h, &c) || c.right <= 0 || c.bottom <= 0) {
        rt_set_view(0, 0);
        return;
    }
    if (g_zoom < 0 && g_zoom < zoom_min(c.right, c.bottom)) g_zoom = zoom_min(c.right, c.bottom); /* smaller now */
    view_size(c.right, c.bottom, g_zoom, &vw, &vh);
    rt_set_view(vw, vh);
}

/* zoom levels: 0 as the window fits, up to ZOOM_MAX closer, further out in steps of 2^(1/6) as far as
 * zoom_min (the mouse wheel, Ctrl and + - 0) */
static void set_zoom(HWND h, int level)
{
    wchar_t v[8];
    RECT c;
    GetClientRect(h, &c);
    if (level > ZOOM_MAX) level = ZOOM_MAX;
    if (level < 0 && level < zoom_min(c.right, c.bottom)) level = zoom_min(c.right, c.bottom);
    if (level == g_zoom) return;
    g_zoom = level;
    if (g_ini[0]) {
        _snwprintf(v, sizeof v / sizeof v[0], L"%d", level);
        WritePrivateProfileStringW(L"video", L"zoom", v, g_ini);
    }
    apply_wide(h);
    InvalidateRect(h, NULL, FALSE);
    update_clip();
}

/* Ctrl with + (or =), -, 0 on the main keys or the keypad; 1 when the key was one of them */
static int zoom_key(HWND h, WPARAM w, LPARAM l)
{
    int repeat = (l & (1 << 30)) != 0;
    if (w == VK_OEM_PLUS || w == VK_ADD) {
        if (!repeat) set_zoom(h, g_zoom + 1);
    } else if (w == VK_OEM_MINUS || w == VK_SUBTRACT) {
        if (!repeat) set_zoom(h, g_zoom - 1);
    } else if (w == '0' || w == VK_NUMPAD0) {
        set_zoom(h, 0);
    } else {
        return 0;
    }
    return 1;
}

static void toggle_wide(HWND h)
{
    g_wide_on = !g_wide_on;
    apply_wide(h);
    apply_smooth(h);
    CheckMenuItem(GetSystemMenu(h, FALSE), SC_APP_WIDE, g_wide_on ? MF_CHECKED : MF_UNCHECKED);
    EnableMenuItem(GetSystemMenu(h, FALSE), SC_APP_SMOOTH, g_wide_on ? MF_ENABLED : MF_GRAYED);
    if (g_ini[0]) WritePrivateProfileStringW(L"video", L"widescreen", g_wide_on ? L"1" : L"0", g_ini);
    InvalidateRect(h, NULL, FALSE);
}

/* smooth motion: only with the widescreen mission view, which draws its pictures */
static void toggle_smooth(HWND h)
{
    if (!g_wide_on) return;
    g_smooth_on = !g_smooth_on;
    apply_smooth(h);
    CheckMenuItem(GetSystemMenu(h, FALSE), SC_APP_SMOOTH, g_smooth_on ? MF_CHECKED : MF_UNCHECKED);
    if (g_ini[0]) WritePrivateProfileStringW(L"video", L"smooth", g_smooth_on ? L"1" : L"0", g_ini);
    InvalidateRect(h, NULL, FALSE);
}

static void toggle_crt(HWND h)
{
    g_crt_on = !g_crt_on;
    CheckMenuItem(GetSystemMenu(h, FALSE), SC_APP_CRT, g_crt_on ? MF_CHECKED : MF_UNCHECKED);
    if (g_ini[0]) WritePrivateProfileStringW(L"video", L"crt", g_crt_on ? L"1" : L"0", g_ini);
    InvalidateRect(h, NULL, FALSE);
}

/* ==== the window ========================================================================================= */
static LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM w, LPARAM l)
{
    switch (msg) {
    case WM_CREATE: {
        HMENU sm = GetSystemMenu(h, FALSE);
        g_hwnd = h;
        theme_apply(0);
        AppendMenuW(sm, MF_SEPARATOR, 0, NULL);
        AppendMenuW(sm, MF_STRING, SC_APP_FULLSCREEN, L"&Full screen\tAlt+Enter");
        AppendMenuW(sm, MF_STRING | (g_crt_on ? MF_CHECKED : MF_UNCHECKED), SC_APP_CRT, L"&CRT scanlines\tAlt+S");
        if (g_movie_dir_u8[0]) /* only with a Movies folder */
            AppendMenuW(sm, MF_STRING | (g_hd_on ? MF_CHECKED : MF_UNCHECKED), SC_APP_HD, L"&HD cutscenes\tAlt+H");
        AppendMenuW(sm, MF_STRING | (g_wide_on ? MF_CHECKED : MF_UNCHECKED), SC_APP_WIDE,
                    L"&Widescreen missions\tAlt+W");
        AppendMenuW(sm, MF_STRING | (g_smooth_on ? MF_CHECKED : MF_UNCHECKED) | (g_wide_on ? 0 : MF_GRAYED),
                    SC_APP_SMOOTH, L"S&mooth motion\tAlt+I");
        AppendMenuW(sm, MF_STRING, SC_APP_ABOUT, L"&About " APP_CAPTIONW L"\x2026");
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (theme_setting(l)) theme_apply(1);
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paint(h);
        return 0;
    case WM_SIZE:
        g_minimized = w == SIZE_MINIMIZED;
        if (!g_minimized) apply_wide(h);
        update_pause();
        InvalidateRect(h, NULL, FALSE);
        return 0;
    case WM_GETMINMAXINFO: {
        MINMAXINFO *mm = (MINMAXINFO *)l;
        mm->ptMinTrackSize.x = 320;
        mm->ptMinTrackSize.y = 240;
        return 0;
    }
    case WM_ACTIVATEAPP:
        if (!w) {
            release_all();
            set_captured(0); /* until the next click in the picture */
        }
        update_clip();
        return 0;
    case WM_ACTIVATE:
        update_clip(); /* Windows drops the clip when another window had the focus */
        break;
    case WM_ENTERMENULOOP:
    case WM_EXITMENULOOP:
        g_in_menu = msg == WM_ENTERMENULOOP;
        update_clip();
        break;
    case WM_ENTERSIZEMOVE:
    case WM_EXITSIZEMOVE:
        g_sizing = msg == WM_ENTERSIZEMOVE;
        update_clip();
        break;
    case WM_KILLFOCUS:
        release_all();
        set_captured(0);
        return 0;
#ifdef SYN_DEVTEST
    case WM_APP_DEVTEST:
        devtest_action(h, (char *)l);
        return 0;
#endif
    case WM_APP_LAYOUT: /* the picture changed its shape: the pointer's confinement follows it */
        update_clip();
        return 0;
    case WM_DPICHANGED:
        if (g_full) {
            fit_monitor();
        } else {
            const RECT *r = (const RECT *)l;
            SetWindowPos(h, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;
    case WM_DISPLAYCHANGE:
        if (g_full) fit_monitor();
        apply_smooth(h); /* the refresh rate may have changed */
        break;
    case WM_MOUSEWHEEL: { /* zoom: a notch closer or further out */
        static int acc;
        acc += GET_WHEEL_DELTA_WPARAM(w);
        while (acc >= WHEEL_DELTA) {
            acc -= WHEEL_DELTA;
            set_zoom(h, g_zoom + 1);
        }
        while (acc <= -WHEEL_DELTA) {
            acc += WHEEL_DELTA;
            set_zoom(h, g_zoom - 1);
        }
        return 0;
    }
    case WM_SYSCOMMAND:
        switch (w & 0xFFF0u) {
        case SC_APP_ABOUT:
            about();
            return 0;
        case SC_APP_FULLSCREEN:
            set_fullscreen(!g_full);
            return 0;
        case SC_APP_CRT:
            toggle_crt(h);
            return 0;
        case SC_APP_HD:
            toggle_hd(h);
            return 0;
        case SC_APP_WIDE:
            toggle_wide(h);
            return 0;
        case SC_APP_SMOOTH:
            toggle_smooth(h);
            return 0;
        case SC_KEYMENU:
            if (l != ' ') return 0; /* F10 and Alt alone go to the game; Alt+Space opens the system menu */
            break;
        default:
            break;
        }
        break;
    case WM_SYSKEYDOWN:
        if (w == VK_MENU) { /* Alt: held back until it is clear it is not one of the shortcuts */
            if (!g_alt_held) {
                g_alt_held = 1;
                g_alt_used = 0;
                g_alt_sent = 0;
                g_alt_l = l;
            }
            return 0;
        }
        if (w == VK_RETURN || w == 'S' || w == 'W' || w == 'M' || w == 'I' || (w == 'H' && g_movie_dir_u8[0])) {
            /* Alt+Enter: full screen; Alt+S: the CRT scanline filter; Alt+W: the widescreen mission view;
             * Alt+H: the HD cutscenes; Alt+I: smooth motion; Alt+M: releases the pointer captured in a window (or captures it).  Neither the key nor the Alt
             * reaches the game (a key press would skip the intro). */
            g_alt_used = 1;
            g_swallow[w & 0xFF] = 1;
            if (!(l & (1 << 30))) {
                if (w == VK_RETURN)
                    set_fullscreen(!g_full);
                else if (w == 'H')
                    toggle_hd(h);
                else if (w == 'W')
                    toggle_wide(h);
                else if (w == 'M')
                    set_captured(!g_captured);
                else if (w == 'I')
                    toggle_smooth(h);
                else
                    toggle_crt(h);
            }
            return 0;
        }
        if (w == VK_F4) break; /* Alt+F4: close */
        alt_release_held();
        key((UINT)w, l, 1);
        if (w == VK_SPACE) break;
        return 0;
    case WM_SYSKEYUP:
    case WM_KEYUP:
        if (w == VK_MENU) {
            if (g_alt_held && !g_alt_sent && !g_alt_used) {
                key(VK_MENU, g_alt_l, 1); /* Alt alone: the game gets the press now */
                g_alt_sent = 1;
            }
            if (g_alt_sent) key(VK_MENU, l, 0);
            g_alt_held = 0;
            g_alt_sent = 0;
            return 0;
        }
        if (g_swallow[w & 0xFF]) {
            g_swallow[w & 0xFF] = 0;
            return 0;
        }
        key((UINT)w, l, 0);
        if (msg == WM_SYSKEYUP && (w == VK_SPACE || w == VK_F4)) break;
        return 0;
    case WM_KEYDOWN:
        if (GetKeyState(VK_CONTROL) < 0 && zoom_key(h, w, l)) { /* Ctrl and + - 0: zoom, not for the game */
            g_swallow[w & 0xFF] = 1;
            return 0;
        }
        alt_release_held();
        key((UINT)w, l, 1);
        return 0;
    case WM_SYSCHAR:
        if (w == ' ') break;
        return 0;
    case WM_CHAR:
        return 0;
    case WM_MOUSEMOVE:
        mouse_pos(h, l);
        if (g_sm_show >= 0) InvalidateRect(h, NULL, FALSE); /* smooth motion: the window draws the pointer */
        return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
        mouse_pos(h, l);
        mouse_buttons(h, w);
        return 0;
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDBLCLK:
        mouse_pos(h, l);
        mouse_buttons(h, w);
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT) {
            POINT p;
            RECT r = current_view(h).pic;
            GetCursorPos(&p);
            ScreenToClient(h, &p);
            /* the game draws its own pointer over the picture */
            SetCursor(PtInRect(&r, p) ? NULL : LoadCursorW(NULL, IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_CLOSE:
        InterlockedExchange(&g_quit, 1);
        g_modal = 0;
        g_minimized = 0;
        update_pause();
        if (g_game_done || g_game_thread == NULL) {
            DestroyWindow(h);
        } else {
            SetTimer(h, 1, 3000, NULL); /* the game thread gets three seconds to end */
        }
        return 0;
    case WM_TIMER:
        if (w == 1) DestroyWindow(h);
        return 0;
    case WM_APP_GAME_DONE:
        DestroyWindow(h);
        return 0;
    case WM_APP_FATAL:
        g_modal++;
        update_clip();
        MessageBoxW(h, g_fatal_text, APP_CAPTIONW, MB_OK | MB_ICONERROR);
        ExitProcess(3);
        return 0;
    case WM_DESTROY:
        if (g_clipped) ClipCursor(NULL); /* a clip outlives the window that set it */
        g_clipped = 0;
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(h, msg, w, l);
}

/* ==== finding the game =================================================================================== */
static int has_game(const wchar_t *dir)
{
    wchar_t p[MAX_PATH * 2];
    _snwprintf(p, sizeof p / sizeof p[0], L"%s\\SYND.EXE", dir);
    return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}

/* ---- where the program writes: next to the program when it may write there (a portable copy on a USB stick or
 * in a synced folder keeps its saves with it), else in %LOCALAPPDATA%\Syndicate64 ---- */
static void exe_dir(wchar_t *out, size_t n)
{
    wchar_t *s;
    GetModuleFileNameW(NULL, out, (DWORD)n);
    s = wcsrchr(out, L'\\');
    if (s != NULL) *s = 0;
}

/* the folder exists (made if need be) and a file can be created in it */
static int writable_dir(const wchar_t *dir)
{
    wchar_t probe[MAX_PATH * 2];
    HANDLE h;
    CreateDirectoryW(dir, NULL);
    _snwprintf(probe, sizeof probe / sizeof probe[0], L"%s\\~syndicate64-%lu.tmp", dir, GetCurrentProcessId());
    h = CreateFileW(probe, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                    NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    CloseHandle(h);
    return 1;
}

static void local_dir(wchar_t *out, size_t n)
{
    wchar_t *base = NULL;
    out[0] = 0;
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_LocalAppData, KF_FLAG_CREATE, NULL, &base))) {
        _snwprintf(out, n, L"%s\\Syndicate64", base);
        CoTaskMemFree(base);
        CreateDirectoryW(out, NULL);
    }
}

/* the saved games and every other file the game writes: Save next to the program, else %LOCALAPPDATA%\Syndicate64 */
static void save_dir(wchar_t *out, size_t n)
{
    wchar_t dir[MAX_PATH * 2];
    exe_dir(dir, sizeof dir / sizeof dir[0]);
    _snwprintf(out, n, L"%s\\Save", dir);
    if (writable_dir(out)) return;
    local_dir(out, n);
}

/* the settings (Syndicate64.ini): next to the program, else in %LOCALAPPDATA%\Syndicate64 */
static void settings_file(wchar_t *out, size_t n)
{
    wchar_t dir[MAX_PATH * 2];
    exe_dir(dir, sizeof dir / sizeof dir[0]);
    if (!writable_dir(dir)) local_dir(dir, sizeof dir / sizeof dir[0]);
    _snwprintf(out, n, L"%s\\Syndicate64.ini", dir);
}

static int pick_folder(wchar_t *out, size_t n)
{
    IFileOpenDialog *d = NULL;
    IShellItem *it = NULL;
    PWSTR p = NULL;
    int ok = 0;
    if (FAILED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&d)))
        return 0;
    {
        DWORD opts = 0;
        IFileOpenDialog_GetOptions(d, &opts);
        IFileOpenDialog_SetOptions(d, opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        IFileOpenDialog_SetTitle(d, L"Choose the Syndicate Plus folder (the one with SYND.EXE)");
    }
    if (SUCCEEDED(IFileOpenDialog_Show(d, NULL)) && SUCCEEDED(IFileOpenDialog_GetResult(d, &it)) &&
        SUCCEEDED(IShellItem_GetDisplayName(it, SIGDN_FILESYSPATH, &p))) {
        _snwprintf(out, n, L"%s", p);
        CoTaskMemFree(p);
        ok = 1;
    }
    if (it != NULL) IShellItem_Release(it);
    IFileOpenDialog_Release(d);
    return ok;
}

static int find_game(wchar_t *out, size_t n, const wchar_t *ini)
{
    wchar_t exe[MAX_PATH], dir[MAX_PATH * 2];
    wchar_t *s;
    int up;
    /* next to the program */
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    s = wcsrchr(exe, L'\\');
    if (s != NULL) *s = 0;
    if (has_game(exe)) {
        _snwprintf(out, n, L"%s", exe);
        return 1;
    }
    _snwprintf(dir, sizeof dir / sizeof dir[0], L"%s\\SYNDPLUS", exe);
    if (has_game(dir)) {
        _snwprintf(out, n, L"%s", dir);
        return 1;
    }
    /* a source checkout: _references\dos in the program's folder or above it */
    _snwprintf(dir, sizeof dir / sizeof dir[0], L"%s", exe);
    for (up = 0; up < 5; up++) {
        wchar_t probe[MAX_PATH * 2];
        _snwprintf(probe, sizeof probe / sizeof probe[0], L"%s\\_references\\dos", dir);
        if (has_game(probe)) {
            _snwprintf(out, n, L"%s", probe);
            return 1;
        }
        s = wcsrchr(dir, L'\\');
        if (s == NULL) break;
        *s = 0;
    }
    /* the folder chosen before */
    if (GetPrivateProfileStringW(L"game", L"folder", L"", dir, (DWORD)(sizeof dir / sizeof dir[0]), ini) > 0 &&
        has_game(dir)) {
        _snwprintf(out, n, L"%s", dir);
        return 1;
    }
    /* ask */
    for (;;) {
        if (!pick_folder(dir, sizeof dir / sizeof dir[0])) return 0;
        if (has_game(dir)) break;
        if (MessageBoxW(NULL,
                        L"That folder does not hold the original Syndicate Plus (SYND.EXE was not found in it). "
                        L"Choose the folder the game was installed to.",
                        APP_CAPTIONW, MB_OKCANCEL | MB_ICONWARNING) != IDOK)
            return 0;
    }
    WritePrivateProfileStringW(L"game", L"folder", dir, ini);
    _snwprintf(out, n, L"%s", dir);
    return 1;
}

/* the game files built into the program (the GAMEPAK resource of a private build), or NULL */
const uint8_t *host_game_pack(size_t *size)
{
    HRSRC r = FindResourceW(NULL, L"GAMEPAK", RT_RCDATA);
    HGLOBAL g;
    *size = 0;
    if (r == NULL || (g = LoadResource(NULL, r)) == NULL) return NULL;
    *size = SizeofResource(NULL, r);
    return (const uint8_t *)LockResource(g);
}

/* ==== start ============================================================================================== */
static void to_utf8(const wchar_t *w, char *out, int n)
{
    int i;
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, out, n, NULL, NULL) == 0) out[0] = 0;
    for (i = 0; out[i]; i++)
        if (out[i] == '\\') out[i] = '/';
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show)
{
    int argc = 0, i, full = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    wchar_t game_dir[MAX_PATH * 2] = L"", user_dir[MAX_PATH * 2] = L"", movie_dir[MAX_PATH * 2] = L"";
    static char start_u8[512];
    WNDCLASSEXW wc;
    RECT wr;
    MSG m;
    int scale;
    (void)prev;
    (void)cmd;

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    theme_apply(0);
    settings_file(g_ini, sizeof g_ini / sizeof g_ini[0]);
    memset(&g_opt, 0, sizeof g_opt);
    for (i = 1; i < argc; i++) {
        const wchar_t *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : L"";
        if (!wcscmp(a, L"--game-dir")) {
            _snwprintf(game_dir, sizeof game_dir / sizeof game_dir[0], L"%s", v);
            i++;
        } else if (!wcscmp(a, L"--user-dir")) {
            _snwprintf(user_dir, sizeof user_dir / sizeof user_dir[0], L"%s", v);
            i++;
        } else if (!wcscmp(a, L"--movie-dir")) {
            _snwprintf(movie_dir, sizeof movie_dir / sizeof movie_dir[0], L"%s", v);
            i++;
        } else if (!wcscmp(a, L"--start")) {
            to_utf8(v, start_u8, (int)sizeof start_u8);
            for (char *c = start_u8; *c && *c != ' '; c++) /* the program's path; its arguments stay as given */
                if (*c == '/') *c = '\\';
            g_opt.start = start_u8;
            i++;
        } else if (!wcscmp(a, L"--log")) {
            g_logfile = _wfopen(v, L"w");
            i++;
        } else if (!wcscmp(a, L"--verbose")) {
            g_opt.verbose = _wtoi(v);
            i++;
        } else if (!wcscmp(a, L"--fullscreen")) {
            full = 1;
        }
    }
    {
        size_t pack_size;
        if (game_dir[0] != 0 || host_game_pack(&pack_size) == NULL) { /* else: the built-in files */
            if (game_dir[0] == 0 && !find_game(game_dir, sizeof game_dir / sizeof game_dir[0], g_ini)) return 1;
            if (!has_game(game_dir)) {
                MessageBoxW(NULL, L"SYND.EXE was not found in the game folder.", APP_CAPTIONW, MB_OK | MB_ICONERROR);
                return 1;
            }
        }
    }
    if (user_dir[0] == 0) save_dir(user_dir, sizeof user_dir / sizeof user_dir[0]);
    g_crt_on = GetPrivateProfileIntW(L"video", L"crt", 0, g_ini) != 0;
    CreateDirectoryW(user_dir, NULL);
    to_utf8(game_dir, g_game_dir_u8, (int)sizeof g_game_dir_u8);
    to_utf8(user_dir, g_user_dir_u8, (int)sizeof g_user_dir_u8);
    g_opt.game_dir = g_game_dir_u8;
    g_opt.user_dir = g_user_dir_u8;
    /* the high-resolution movies: the folder Movies next to the program, unless --movie-dir names another */
    if (movie_dir[0] == 0) {
        wchar_t dir[MAX_PATH * 2];
        exe_dir(dir, sizeof dir / sizeof dir[0]);
        _snwprintf(movie_dir, sizeof movie_dir / sizeof movie_dir[0], L"%s/Movies", dir);
        movie_dir[sizeof movie_dir / sizeof movie_dir[0] - 1] = 0;
    }
    if ((GetFileAttributesW(movie_dir) & (FILE_ATTRIBUTE_DIRECTORY | 0x80000000u)) == FILE_ATTRIBUTE_DIRECTORY) {
        to_utf8(movie_dir, g_movie_dir_u8, (int)sizeof g_movie_dir_u8);
        g_opt.movie_dir = g_movie_dir_u8;
        g_hd_on = GetPrivateProfileIntW(L"video", L"hdmovies", 1, g_ini) != 0;
        movies_set_enabled(g_hd_on);
        wmovie_set_notify(movie_notify);
    }
    g_wide_on = GetPrivateProfileIntW(L"video", L"widescreen", 1, g_ini) != 0;
    g_smooth_on = GetPrivateProfileIntW(L"video", L"smooth", 0, g_ini) != 0;
    {
        wchar_t z[8];
        GetPrivateProfileStringW(L"video", L"zoom", L"0", z, (DWORD)(sizeof z / sizeof z[0]), g_ini);
        g_zoom = clampi(_wtoi(z), -8 * ZOOM_STEPS, ZOOM_MAX); /* limited further once the window's size is known */
    }
    if (g_opt.verbose == 0) g_opt.verbose = g_logfile != NULL ? 1 : 0;

    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
                                 GetSystemMetrics(SM_CYICON), 0);
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON), 0);
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = NULL;
    wc.lpszClassName = L"Syndicate64Window";
    RegisterClassExW(&wc);

    /* the largest whole multiple of 320x240 that fits 85% of the work area */
    {
        RECT work;
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        for (scale = 6; scale > 1; scale--)
            if (320 * scale <= (work.right - work.left) * 85 / 100 && 240 * scale <= (work.bottom - work.top) * 85 / 100)
                break;
    }
    wr.left = 0;
    wr.top = 0;
    wr.right = 320 * scale;
    wr.bottom = 240 * scale;
    AdjustWindowRectEx(&wr, WS_OVERLAPPEDWINDOW, FALSE, 0);
    g_hwnd = CreateWindowExW(0, wc.lpszClassName, APP_CAPTIONW, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                             wr.right - wr.left, wr.bottom - wr.top, NULL, NULL, inst, NULL);
    if (g_hwnd == NULL) return 1;
    ShowWindow(g_hwnd, show);
    UpdateWindow(g_hwnd);
    apply_wide(g_hwnd);
    apply_smooth(g_hwnd);
    g_pace_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (g_pace_event != NULL) CloseHandle(CreateThread(NULL, 0, pace_thread, NULL, 0, NULL));
#ifdef SYN_DEVTEST
    devtest_start(g_hwnd);
#endif
    if (full) set_fullscreen(1);

    audio_start();
    g_game_thread = CreateThread(NULL, 16u << 20, game_thread, NULL, 0, NULL);

    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    InterlockedExchange(&g_quit, 1);
    rt_set_paused(0);
    if (g_game_thread != NULL) WaitForSingleObject(g_game_thread, 2000);
    audio_stop();
    wmovie_shutdown();
    if (g_logfile != NULL) fclose(g_logfile);
    LocalFree(argv);
    CoUninitialize();
    ExitProcess(0);
}
