/* macos_main.m - the macOS front end of Syndicate Plus 64bit: one window that shows the game, feeds it the
 * keyboard and the mouse and plays its sound.  The portable core (game_main) runs on its own thread; this file
 * is the UI (main) thread.  It behaves as the Windows front end (platform/win32/win32_main.c) does, in the
 * ways a Mac does things:
 *
 * - the window and its About box follow the system's dark or light appearance (AppKit does this by itself);
 * - the View menu has "Full Screen" (Ctrl+Cmd+F, native macOS full screen on the window's own display),
 *   "CRT Scanlines" (Cmd+Shift+S; off at first, remembered in Syndicate64.ini), "Widescreen Missions"
 *   (Cmd+Shift+W; on at first, remembered), "Smooth Motion" (Cmd+Shift+I, with Widescreen Missions; off at first,
 *   remembered) and, with a Movies folder, "HD Cutscenes" (Cmd+Shift+H; on at first,
 *   remembered); the app menu has the About box;
 * - in a mission the mouse wheel (two fingers on a trackpad, or a pinch) and Control or Command with + and -
 *   zoom the city view in steps of 2^(1/6), 0 as the view fits, up to three closer and out until a game pixel
 *   would be smaller than a screen pixel; Control or Command with 0 goes back (also in the View menu); the panel
 *   keeps its size, and the picture is scaled so that every game pixel has the same size (scale.c);
 * - in full screen the pointer stays on the picture while the game has the focus (free in menus, dialogs and
 *   when another app is active); in a window a click in the picture captures it the same way (the title bar
 *   says so) until Cmd+Shift+M ("Capture Mouse" in the View menu) releases it or the window loses the focus;
 * - Option is the game's Alt; Cmd shortcuts belong to the app and no key of a shortcut reaches the game;
 * - Ctrl+click is the right button, as on every Mac.
 *
 *   Syndicate64.app/Contents/MacOS/Syndicate64 [--game-dir DIR] [--user-dir DIR] [--start "SYNDICAT\MAIN.EXE /args"]
 *                                             [--movie-dir DIR] [--log FILE] [--verbose N] [--fullscreen]
 *
 * The original game files are built into a private build (SYN_EMBED_GAME: Contents/Resources/syndgame.pak,
 * mapped into memory) and used unless --game-dir names a folder.  Without them the folder of the original game
 * is looked for next to the app, in _references/dos above it (a source checkout), and in the folder chosen last
 * time; otherwise the player picks it.  Saved games go to a Save folder next to the app and the settings to
 * Syndicate64.ini beside it; where that folder cannot be written to (a read-only volume, or App Translocation of
 * a downloaded app) both go to ~/Library/Application Support/Syndicate64.  The high-resolution cutscenes are
 * read from a Movies folder next to the app (or --movie-dir DIR) and decoded with AVFoundation (macos_movie.m). */
#import <AudioToolbox/AudioToolbox.h>
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>

#include <fcntl.h>
#include <math.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../game/game.h"
#include "../../game/movies.h"
#include "../../rt/host.h"
#include "../../video/crt.h"
#include "../../video/scale.h"
#include "macos_movie.h"

#ifdef SYN_DEVTEST
#include "macos_devtest.h"
#endif

#ifndef SYN_VERSION
#define SYN_VERSION "1.2.0"
#endif
#define APP_CAPTION @"Syndicate Plus 64bit"
#define APP_NAME @"Syndicate64"
#define ABOUT_URL @"https://github.com/Buyukcaglar/synd"

extern FILE *g_logfile; /* posix_sys.c */

static NSWindow *g_window;
static pthread_t g_game_thread;
static int g_game_started;
static atomic_int g_quit;
static atomic_int g_game_done;
static int g_full, g_fs_transition;
static int g_minimized, g_modal, g_in_menu;
static GameOptions g_opt;
static char g_game_dir[PATH_MAX], g_user_dir[PATH_MAX];
static char g_ini[PATH_MAX]; /* Syndicate64.ini: next to the app, else in ~/Library/Application Support/Syndicate64 */

static void update_pause(void);
static void update_capture(void);
static void apply_wide(void);
static void apply_smooth(void);
static void set_zoom(int level);
static void set_click_capture(int on);

/* runs `b` on the main thread in every run loop mode the app uses, a modal dialog's included (GCD's main queue
 * waits while a dialog runs; the frame updates and an error report must not) */
static void on_main(dispatch_block_t b, int wait)
{
    if ([NSThread isMainThread]) {
        b();
        return;
    }
    if (wait) {
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        dispatch_block_t inner = b;
        b = ^{
          inner();
          dispatch_semaphore_signal(done);
        };
        CFRunLoopPerformBlock(CFRunLoopGetMain(), (__bridge CFArrayRef) @[ (__bridge NSString *)kCFRunLoopCommonModes, NSModalPanelRunLoopMode ], b);
        CFRunLoopWakeUp(CFRunLoopGetMain());
        dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
        return;
    }
    CFRunLoopPerformBlock(CFRunLoopGetMain(), (__bridge CFArrayRef) @[ (__bridge NSString *)kCFRunLoopCommonModes, NSModalPanelRunLoopMode ], b);
    CFRunLoopWakeUp(CFRunLoopGetMain());
}

/* ==== settings (Syndicate64.ini, the same [section] key=value file Windows writes) ======================== */
static int ini_get(const char *section, const char *key, char *out, size_t n)
{
    FILE *f = g_ini[0] ? fopen(g_ini, "r") : NULL;
    char line[2048];
    int in = 0, found = 0;
    if (f == NULL) return 0;
    while (!found && fgets(line, sizeof line, f) != NULL) {
        char *s = line, *e;
        line[strcspn(line, "\r\n")] = 0;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '[') {
            e = strchr(s, ']');
            if (e) *e = 0;
            in = strcasecmp(s + 1, section) == 0;
        } else if (in && (e = strchr(s, '=')) != NULL) {
            char *k = s, *ke = e;
            while (ke > k && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
            *ke = 0;
            if (strcasecmp(k, key) == 0) {
                char *v = e + 1;
                while (*v == ' ' || *v == '\t') v++;
                snprintf(out, n, "%s", v);
                found = 1;
            }
        }
    }
    fclose(f);
    return found;
}

/* rewrites the file with `key` in `section` set (other lines kept as they were) */
static void ini_set(const char *section, const char *key, const char *value)
{
    NSMutableArray<NSString *> *lines = [NSMutableArray array];
    NSString *text, *sec = [NSString stringWithUTF8String:section], *k = [NSString stringWithUTF8String:key];
    NSString *entry = [NSString stringWithFormat:@"%s=%s", key, value];
    NSInteger i, sec_at = -1, end_at = -1;
    BOOL done = NO;
    if (!g_ini[0]) return;
    text = [NSString stringWithContentsOfFile:@(g_ini) encoding:NSUTF8StringEncoding error:nil];
    if (text != nil)
        for (NSString *l in [text componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]])
            [lines addObject:l];
    while (lines.count > 0 && [lines.lastObject length] == 0) [lines removeLastObject];
    for (i = 0; i < (NSInteger)lines.count && !done; i++) {
        NSString *t = [lines[i] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
        if ([t hasPrefix:@"["]) {
            if (sec_at >= 0 && end_at < 0) end_at = i;
            if ([[t stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"[]"]]
                    caseInsensitiveCompare:sec] == NSOrderedSame) {
                sec_at = i;
                end_at = -1;
            }
        } else if (sec_at >= 0 && end_at < 0) {
            NSRange eq = [t rangeOfString:@"="];
            if (eq.location != NSNotFound &&
                [[[t substringToIndex:eq.location] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]]
                    caseInsensitiveCompare:k] == NSOrderedSame) {
                lines[i] = entry;
                done = YES;
            }
        }
    }
    if (!done) {
        if (sec_at < 0) {
            [lines addObject:[NSString stringWithFormat:@"[%@]", sec]];
            [lines addObject:entry];
        } else {
            [lines insertObject:entry atIndex:end_at >= 0 ? (NSUInteger)end_at : lines.count];
        }
    }
    [[[lines componentsJoinedByString:@"\n"] stringByAppendingString:@"\n"] writeToFile:@(g_ini)
                                                                              atomically:YES
                                                                                encoding:NSUTF8StringEncoding
                                                                                   error:nil];
}

/* ==== the picture ======================================================================================= */
#define FRAME_MAX_W HOST_VIEW_MAX_W /* the mission view; everything else is at most 640 x 480 */
#define FRAME_MAX_H HOST_VIEW_MAX_H
#define PANEL_W 128 /* the mission view: the agents' panel, 128 x 400, then the city */
#define PANEL_H 400
static os_unfair_lock g_frame_lock = OS_UNFAIR_LOCK_INIT;
static uint32_t g_frame[FRAME_MAX_W * FRAME_MAX_H];
static int g_fw, g_fh;
static int g_fcw, g_fch; /* the mission view: the size of its city part (rt_view_layout); 0 for other pictures */
static int g_zoom;       /* the mission view's zoom: steps of 2^(1/6) from 0, which fits the 400 lines to the view
                          * ([video] zoom) */
#define ZOOM_STEPS 6     /* steps to twice the size */
#define ZOOM_MAX 3       /* closest: 2^(3/6), 1.41 times */
static atomic_int g_present_pending;

@interface SynView : NSView
- (void)showFrame;
- (NSRect)pictureRect;
- (void)idleHide;
@end
static SynView *g_view;

/* one update waits on the main thread at most; it shows the newest frame */
static void request_show(void)
{
    if (atomic_exchange(&g_present_pending, 1) == 0)
        on_main(^{
          atomic_store(&g_present_pending, 0);
          [g_view showFrame];
        }, 0);
}

/* ---- where the picture goes in the view, in the pixels of the screen (as win32_main.c's view_of) ----
 * A 4:3 picture: the largest rectangle of its shape, centred.  The mission view: the panel at the scale that
 * fits its 400 lines (or 640 columns) to the view, the city beside it at the zoom's scale, the two centred
 * together. */
typedef struct PxRect {
    int l, t, r, b;
} PxRect;
typedef struct View {
    int split;          /* the mission view: `panel` and `city` are drawn apart */
    PxRect pic;         /* the whole picture (with split, the box around both parts) */
    PxRect panel, city;
    int cw, ch;         /* with split: the city's size in the picture */
} View;

/* the view's size in screen pixels and how many of them a point is (the main thread) */
static void view_pixels(int *cw, int *ch, double *bs)
{
    NSRect b, px;
    *cw = *ch = 0;
    *bs = 1.0;
    if (g_view == nil) return;
    b = g_view.bounds;
    px = [g_view convertRectToBacking:b];
    *cw = (int)(fabs(px.size.width) + 0.5);
    *ch = (int)(fabs(px.size.height) + 0.5);
    if (b.size.width > 0 && px.size.width > 0) *bs = fabs(px.size.width) / b.size.width;
}

/* the panel's scale: the 640 x 400 picture of a mission fitted to the view */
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

static View view_of(int fw, int fh, int ccw, int cch)
{
    View v;
    int cw, ch;
    double bs;
    memset(&v, 0, sizeof v);
    view_pixels(&cw, &ch, &bs);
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
        v.pic.l = (cw - w) / 2;
        v.pic.t = (ch - hh) / 2;
        v.pic.r = v.pic.l + w;
        v.pic.b = v.pic.t + hh;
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
        v.panel.l = left;
        v.panel.t = (ch - ph) / 2;
        v.panel.r = left + pw;
        v.panel.b = v.panel.t + ph;
        v.city.l = left + pw;
        v.city.t = (ch - chp) / 2;
        v.city.r = v.city.l + cwp;
        v.city.b = v.city.t + chp;
        v.pic.l = v.panel.l;
        v.pic.r = v.city.r;
        v.pic.t = v.panel.t < v.city.t ? v.panel.t : v.city.t;
        v.pic.b = v.panel.b > v.city.b ? v.panel.b : v.city.b;
    }
    return v;
}

/* not with g_frame_lock held */
static View current_view(void)
{
    int fw, fh, cw, ch;
    os_unfair_lock_lock(&g_frame_lock);
    fw = g_fw;
    fh = g_fh;
    cw = g_fcw;
    ch = g_fch;
    os_unfair_lock_unlock(&g_frame_lock);
    return view_of(fw, fh, cw, ch);
}

/* a rectangle of screen pixels in the view's points */
static NSRect px_rect(PxRect r, double bs)
{
    return NSMakeRect(r.l / bs, r.t / bs, (r.r - r.l) / bs, (r.b - r.t) / bs);
}

/* ---- smooth motion (rt_set_smooth): a mission comes as sets of pictures, shown over the time of a step ----
 * As on Windows (win32_main.c): the core presents a set for every step of the game, up to HOST_SMOOTH_MAX pictures
 * of the panel and a region of the city a little larger than the city view (rt_view_motion() in host.h).  The
 * view shows them in turn over the time between two sets, with the city view sliding over the region by how far
 * the game scrolled, and draws the game's pointer itself, at the mouse.  The game's steps do not come evenly
 * (often two close together, then a longer wait), so each set is shown from one step's time after the one before,
 * or when it comes if that is later, but never more than a step's time after it came.  There are four sets: the
 * one shown, the one that comes next, the one the core fills and the one the view may still be reading; the
 * indices and times are under g_frame_lock. */
#define SM_SETS 4
#define SM_CUR_MAX (72 * 64)
typedef struct SmSet {
    HostMotion m;                   /* m.cursor points to `cursor` (or is NULL) */
    int w, h, cw, ch;               /* the pictures' size; the city view's */
    uint64_t start;                 /* when it is shown from */
    double from_x, from_y;          /* the city view goes from (ox - from_x, oy - from_y) to (ox, oy) of the region */
    uint32_t *pic[HOST_SMOOTH_MAX]; /* w x h each, as 0x00RRGGBB */
    size_t cap[HOST_SMOOTH_MAX];
    uint32_t cursor[SM_CUR_MAX];
} SmSet;
static int g_smooth_on;           /* the player's setting ([video] smooth) */
static SmSet g_sms[SM_SETS];
static int g_sm_fill = -1, g_sm_show = -1, g_sm_next = -1;
static int g_sm_busy = -1;            /* the set the view reads */
static uint64_t g_sm_came;            /* when the last set came */
static uint64_t g_sm_period = 50000u; /* the time between two sets (us), on average */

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

/* with g_frame_lock held: the next set is shown from its start (`force`: from now at the latest) */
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

/* with g_frame_lock held: a step is being shown, or one waits */
static int sm_animating(uint64_t now)
{
    return g_sm_next >= 0 || (g_sm_show >= 0 && now < g_sms[g_sm_show].start + g_sm_period + 20000u);
}

/* host_present() with a picture of a set; 1 when the set is complete */
static int sm_receive(const uint8_t *pixels, int w, int h, const uint32_t *palette, const HostMotion *m)
{
    SmSet *s;
    int cw = 0, ch = 0, last = m->phase == m->phases - 1;
    size_t i, n = (size_t)w * (size_t)h;
    if (m->phase < 0 || m->phase >= HOST_SMOOTH_MAX || w <= PANEL_W || h < PANEL_H || w > HOST_SMOOTH_MAX_W ||
        h > HOST_SMOOTH_MAX_H || !rt_view_layout(&cw, &ch) || cw <= 0 || ch <= 0)
        return 0;
    os_unfair_lock_lock(&g_frame_lock);
    if (m->phase == 0 || g_sm_fill < 0) /* a new set: into one nobody reads or waits for */
        for (g_sm_fill = 0; g_sm_fill == g_sm_show || g_sm_fill == g_sm_next || g_sm_fill == g_sm_busy; g_sm_fill++) {
        }
    s = &g_sms[g_sm_fill];
    if (n > s->cap[m->phase]) {
        uint32_t *b = (uint32_t *)realloc(s->pic[m->phase], n * sizeof *b);
        if (b == NULL) {
            os_unfair_lock_unlock(&g_frame_lock);
            return 0;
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
        /* laid out and the pointer mapped as the picture a window shows: the panel and the city view */
        g_fw = PANEL_W + cw;
        g_fh = ch > PANEL_H ? ch : PANEL_H;
        g_fcw = cw;
        g_fch = ch;
    }
    os_unfair_lock_unlock(&g_frame_lock);
    return last;
}

void host_present(const uint8_t *pixels, int w, int h, const uint32_t *palette)
{
    int i, cw = 0, ch = 0;
    HostMotion m;
    if (rt_view_motion(&m)) { /* smooth motion: a picture of a set */
        if (sm_receive(pixels, w, h, palette, &m)) request_show();
        return;
    }
    if (!rt_view_layout(&cw, &ch) || cw <= 0 || ch <= 0 || w != PANEL_W + cw) cw = ch = 0;
    if (w <= 0 || h <= 0 || w > FRAME_MAX_W || h > FRAME_MAX_H) return;
    os_unfair_lock_lock(&g_frame_lock);
    sm_leave(); /* the picture is this one again */
    for (i = 0; i < w * h; i++) g_frame[i] = palette[pixels[i]];
    g_fw = w;
    g_fh = h;
    g_fcw = cw;
    g_fch = ch;
    os_unfair_lock_unlock(&g_frame_lock);
    request_show();
}

/* ---- high-resolution movies of the cutscenes (src/game/movies.c, macos_movie.m) ----
 * The core says which frame of which movie stands for the picture it presents next; the decoder thread
 * delivers it; showFrame shows it scaled to the picture's place, with the game's own pixels (the intro's text,
 * a pointer) on top where the core marked them.  As on Windows. */
#define MV_W 320
#define MV_H 200
static int g_wide_on = 1;                   /* the widescreen mission view ([video] widescreen) */
static int g_hd_on = 1;                     /* the player's setting ([video] hdmovies in the settings file) */
static char g_movie_dir[PATH_MAX];          /* the Movies folder, when there is one */
static int g_mv_on, g_mv_fade, g_mv_keep_n; /* under g_frame_lock, as the keep mask */
static char g_mv_path[1100];
static uint8_t g_mv_keep[MV_W * MV_H];
/* the main thread's own: the movie frame scaled last, kept while the frame, the size and the fade stay */
static Scaler *g_sc;
static CGImageRef g_sc_img;
static const uint32_t *g_sc_pix; /* the pixels of g_sc_img */
static unsigned g_sc_serial;
static int g_sc_w, g_sc_h, g_sc_fade;
static char g_sc_path[1100];
static uint32_t g_mv_game[MV_W * MV_H];
static uint8_t g_mv_mask[MV_W * MV_H];

void host_movie(const HostMovie *m)
{
    int show = m != NULL && m->frame >= 0;
    os_unfair_lock_lock(&g_frame_lock);
    g_mv_on = show;
    if (show) {
        snprintf(g_mv_path, sizeof g_mv_path, "%s", m->path);
        g_mv_fade = m->fade;
        g_mv_keep_n = m->keep != NULL ? m->keep_count : 0;
        if (g_mv_keep_n > 0) memcpy(g_mv_keep, m->keep, sizeof g_mv_keep);
    }
    os_unfair_lock_unlock(&g_frame_lock);
    /* frame -1: the game opened the animation and will play it soon; its first frame is decoded ahead */
    if (g_movie_dir[0]) mmovie_want(m != NULL ? m->path : NULL, show ? m->frame : 0, m != NULL ? m->frames : 0);
    /* the game waits here (it is opening the animation file) until the movie is open and its first frame is
     * decoded: a large file takes a second or two, and the animation would start with the game's own picture */
    if (g_movie_dir[0] && m != NULL && !show) mmovie_wait(m->path, 5000);
}

static void movie_notify(void)
{
    request_show();
}

/* ---- the CRT scanline filter (src/video/crt.c), off unless chosen in the View menu ---- */
static int g_crt_on;
#define CRT_CHUNK_ROWS 32

/* ---- the pictures the layers show ----
 * A picture is drawn at the size it has on the screen, so its buffers are large and many (one for every refresh
 * with smooth motion): the ones an image gives back are kept for the next. */
#define POOL_N 12
static os_unfair_lock g_pool_lock = OS_UNFAIR_LOCK_INIT;
static struct {
    uint32_t *p;
    size_t n; /* pixels */
} g_pool[POOL_N];
static unsigned g_pool_at;

/* room for `n` pixels (malloc'd) */
static uint32_t *pix_alloc(size_t n)
{
    uint32_t *p = NULL;
    int i;
    os_unfair_lock_lock(&g_pool_lock);
    for (i = 0; i < POOL_N; i++)
        if (g_pool[i].p != NULL && g_pool[i].n >= n && g_pool[i].n <= n + n / 4) {
            p = g_pool[i].p;
            g_pool[i].p = NULL;
            break;
        }
    os_unfair_lock_unlock(&g_pool_lock);
    return p != NULL ? p : (uint32_t *)malloc((n > 0 ? n : 1) * sizeof *p);
}

/* gives back room for `n` pixels */
static void pix_free(uint32_t *p, size_t n)
{
    uint32_t *old;
    if (p == NULL) return;
    os_unfair_lock_lock(&g_pool_lock);
    old = g_pool[g_pool_at % POOL_N].p;
    g_pool[g_pool_at % POOL_N].p = p;
    g_pool[g_pool_at % POOL_N].n = n;
    g_pool_at++;
    os_unfair_lock_unlock(&g_pool_lock);
    free(old);
}

static void release_pixels(void *info, const void *data, size_t size)
{
    (void)info;
    pix_free((uint32_t *)data, size / 4u);
}

/* an image of `w` x `h` pixels 0x00RRGGBB that takes over `pixels` (from pix_alloc or malloc) */
static CGImageRef make_image(uint32_t *pixels, int w, int h)
{
    static CGColorSpaceRef cs;
    CGDataProviderRef dp;
    CGImageRef img;
    if (cs == NULL) cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    dp = CGDataProviderCreateWithData(NULL, pixels, (size_t)w * (size_t)h * 4u, release_pixels);
    img = CGImageCreate((size_t)w, (size_t)h, 8, 32, (size_t)w * 4u, cs,
                        kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaNoneSkipFirst, dp, NULL, false,
                        kCGRenderingIntentDefault);
    CGDataProviderRelease(dp);
    return img;
}

#define SCALE_CHUNK_ROWS 48

/* `src` (sw x sh, row stride `stride`) at dw x dh, sharp at any size (scale_prepare_pixels: every game pixel the
 * same size, only the boundary pixels mixed), over all cores; `sc` keeps its weights from frame to frame.  A new
 * image, or NULL */
static CGImageRef scaled_image(Scaler **sc, const uint32_t *src, int stride, int sw, int sh, int dw, int dh)
{
    uint32_t *out;
    int pass;
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return NULL;
    if (*sc == NULL && (*sc = scale_create()) == NULL) return NULL;
    out = pix_alloc((size_t)dw * (size_t)dh);
    if (out == NULL) return NULL;
    if (!scale_prepare_pixels(*sc, src, sw, sh, stride, dw, dh)) {
        pix_free(out, (size_t)dw * (size_t)dh);
        return NULL;
    }
    for (pass = 0; pass < scale_passes(*sc); pass++) {
        int rows = scale_pass_rows(*sc, pass);
        Scaler *s = *sc;
        dispatch_apply((size_t)(rows + SCALE_CHUNK_ROWS - 1) / SCALE_CHUNK_ROWS, DISPATCH_APPLY_AUTO, ^(size_t i) {
          int y0 = (int)i * SCALE_CHUNK_ROWS, y1 = y0 + SCALE_CHUNK_ROWS < rows ? y0 + SCALE_CHUNK_ROWS : rows;
          scale_run(s, pass, y0, y1, out, dw);
        });
    }
    return make_image(out, dw, dh);
}

/* `src` (sw x sh, row stride sw) through the CRT filter at dw x dh, over all cores (about 35 ms a full-screen
 * frame on one).  A new image, or NULL */
static CGImageRef crt_image(CrtFilter **f, const uint32_t *src, int sw, int sh, int dw, int dh)
{
    uint32_t *dst;
    size_t chunks = (size_t)(dh + CRT_CHUNK_ROWS - 1) / CRT_CHUNK_ROWS;
    CrtFilter *crt;
    if (dw <= 0 || dh <= 0) return NULL;
    if (*f == NULL && (*f = crt_create()) == NULL) return NULL;
    crt = *f;
    if (!crt_prepare(crt, src, sw, sh, dw, dh) || (dst = pix_alloc((size_t)dw * (size_t)dh)) == NULL) return NULL;
    dispatch_apply(chunks, DISPATCH_APPLY_AUTO, ^(size_t i) {
      int y0 = (int)i * CRT_CHUNK_ROWS, y1 = y0 + CRT_CHUNK_ROWS < dh ? y0 + CRT_CHUNK_ROWS : dh;
      crt_render_rows(crt, dst + (size_t)y0 * (size_t)dw, dw, y0, y1);
    });
    return make_image(dst, dw, dh);
}

/* a part of the game's picture (`copy`, sw x sh, taken over) as it is shown at dw x dh: through the CRT filter
 * when that is on, else scaled sharp; as it is (the layer enlarges it) when neither works */
static Scaler *g_px[2];
static CrtFilter *g_crtf[2];
static CGImageRef part_image(int part, uint32_t *copy, int sw, int sh, int dw, int dh)
{
    CGImageRef img = NULL;
    if (g_crt_on) img = crt_image(&g_crtf[part], copy, sw, sh, dw, dh);
    /* a whole number of screen pixels for each of the game's: the layer enlarges it just so */
    if (img == NULL && dw >= sw && dh >= sh && dw % sw == 0 && dh % sh == 0) return make_image(copy, sw, sh);
    if (img == NULL) img = scaled_image(&g_px[part], copy, sw, sw, sh, dw, dh);
    if (img == NULL) return make_image(copy, sw, sh);
    pix_free(copy, (size_t)sw * (size_t)sh);
    return img;
}

/* smooth motion: the scaled pictures (the main thread's), the panel of a set and each picture's region */
typedef struct SmScaled {
    unsigned serial;
    int phase, dw, dh;
    Scaler *sc;
    CGImageRef img;
} SmScaled;
static SmScaled g_smc[HOST_SMOOTH_MAX + 1]; /* [HOST_SMOOTH_MAX]: the panel */

/* `src` scaled sharp to dw x dh, kept in `c` for `serial` and `phase` (c's own reference), or NULL */
static CGImageRef sm_scaled(SmScaled *c, unsigned serial, int phase, const uint32_t *src, int stride, int sw, int sh,
                            int dw, int dh)
{
    if (c->img != NULL && c->serial == serial && c->phase == phase && c->dw == dw && c->dh == dh) return c->img;
    if (c->img != NULL) CGImageRelease(c->img);
    c->img = scaled_image(&c->sc, src, stride, sw, sh, dw, dh);
    c->serial = serial;
    c->phase = phase;
    c->dw = dw;
    c->dh = dh;
    return c->img;
}

/* smooth motion: the game's pointer (w x h, 0xAARRGGBB with alpha 0 or 255) as an image, kept while it is the same */
static CGImageRef cursor_image(const uint32_t *cur, int w, int h)
{
    static CGImageRef img;
    static uint32_t last[SM_CUR_MAX];
    static int lw, lh;
    static CGColorSpaceRef cs;
    size_t i, n = (size_t)w * (size_t)h;
    uint32_t *p;
    CGDataProviderRef dp;
    if (img != NULL && w == lw && h == lh && memcmp(last, cur, n * sizeof *cur) == 0) return img;
    if (img != NULL) CGImageRelease(img);
    img = NULL;
    if (cs == NULL) cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    p = (uint32_t *)malloc(n * sizeof *p);
    if (p == NULL) return NULL;
    for (i = 0; i < n; i++) p[i] = (cur[i] >> 24) ? (cur[i] | 0xFF000000u) : 0u;
    dp = CGDataProviderCreateWithData(NULL, p, n * 4u, release_pixels);
    img = CGImageCreate((size_t)w, (size_t)h, 8, 32, (size_t)w * 4u, cs,
                        kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaPremultipliedFirst, dp, NULL, false,
                        kCGRenderingIntentDefault);
    CGDataProviderRelease(dp);
    memcpy(last, cur, n * sizeof *cur);
    lw = w;
    lh = h;
    return img;
}

/* the pointer (w x h, 0xAARRGGBB) into `dst` (dw x dh, whose top left is at ox, oy), each of its pixels sx x sy
 * pixels of `dst`, its top left corner at x, y (for the CRT filter, which works on the game's pixels) */
static void sm_draw_cursor(uint32_t *dst, int dw, int dh, int ox, int oy, const uint32_t *cur, int w, int h, double x,
                           double y, double sx, double sy)
{
    int cy, cx;
    for (cy = 0; cy < h; cy++) {
        int y0 = (int)floor(y + cy * sy + 0.5) - oy, y1 = (int)floor(y + (cy + 1) * sy + 0.5) - oy, yy;
        if (y0 < 0) y0 = 0;
        if (y1 > dh) y1 = dh;
        for (cx = 0; cx < w; cx++) {
            uint32_t c = cur[cy * w + cx];
            int x0, x1, xx;
            if ((c >> 24) == 0u) continue;
            x0 = (int)floor(x + cx * sx + 0.5) - ox;
            x1 = (int)floor(x + (cx + 1) * sx + 0.5) - ox;
            if (x0 < 0) x0 = 0;
            if (x1 > dw) x1 = dw;
            for (yy = y0; yy < y1; yy++)
                for (xx = x0; xx < x1; xx++) dst[(size_t)yy * (size_t)dw + (size_t)xx] = c & 0xFFFFFFu;
        }
    }
}

/* ==== sound (an AudioQueue fed from a ring the game thread fills) ========================================= */
#define AUD_RATE 44100
#define AUD_RING 32768u /* frames */
#define AUD_BLOCK 1024u /* frames per AudioQueue buffer */
#define AUD_NBUF 4
static os_unfair_lock g_aud_lock = OS_UNFAIR_LOCK_INIT;
static int16_t g_ring[AUD_RING * 2];
static uint32_t g_ring_r, g_ring_w; /* frame counters */
static int g_aud_primed;
static uint32_t g_aud_underruns;
static AudioQueueRef g_aq;
static uint64_t g_aud_t0;

int host_audio_rate(void)
{
    return AUD_RATE;
}

void host_audio_push(const int16_t *frames, size_t count)
{
    size_t i;
    os_unfair_lock_lock(&g_aud_lock);
    for (i = 0; i < count; i++) {
        uint32_t k = g_ring_w % AUD_RING;
        g_ring[k * 2] = frames[i * 2];
        g_ring[k * 2 + 1] = frames[i * 2 + 1];
        g_ring_w++;
    }
    if (g_ring_w - g_ring_r > AUD_RING) g_ring_r = g_ring_w - AUD_RING;
    os_unfair_lock_unlock(&g_aud_lock);
}

static void audio_fill(int16_t *out)
{
    uint32_t i, have, take;
    os_unfair_lock_lock(&g_aud_lock);
    have = g_ring_w - g_ring_r;
    /* after a gap (the start, a pause) wait for two blocks before playing again, so that the small unevenness
     * of the game thread's pace does not empty the ring every other block (a crackle each time) */
    if (!g_aud_primed && have >= AUD_BLOCK * 2u) g_aud_primed = 1;
    /* the game's clock and the sound card's drift apart a little: keep the delay near two blocks */
    if (have > AUD_BLOCK * 6u) {
        g_ring_r = g_ring_w - AUD_BLOCK * 2u;
        have = AUD_BLOCK * 2u;
    }
    take = g_aud_primed ? (have < AUD_BLOCK ? have : AUD_BLOCK) : 0u;
    for (i = 0; i < AUD_BLOCK; i++) {
        if (i < take) {
            uint32_t k = (g_ring_r + i) % AUD_RING;
            out[i * 2] = g_ring[k * 2];
            out[i * 2 + 1] = g_ring[k * 2 + 1];
        } else {
            out[i * 2] = out[i * 2 + 1] = 0;
        }
    }
    g_ring_r += take;
    if (g_aud_primed && take < AUD_BLOCK) {
        g_aud_primed = 0;
        g_aud_underruns++;
        if (g_opt.verbose >= 2) {
            char line[64];
            snprintf(line, sizeof line, "sound: underrun %.3f s after the start", (double)(host_time_us() - g_aud_t0) / 1e6);
            os_unfair_lock_unlock(&g_aud_lock);
            host_log(line);
            return;
        }
    }
    os_unfair_lock_unlock(&g_aud_lock);
}

static void aq_callback(void *user, AudioQueueRef q, AudioQueueBufferRef b)
{
    (void)user;
    audio_fill((int16_t *)b->mAudioData);
    b->mAudioDataByteSize = AUD_BLOCK * 4u;
    AudioQueueEnqueueBuffer(q, b, 0, NULL);
}

static void audio_start(void)
{
    AudioStreamBasicDescription f;
    int i;
    memset(&f, 0, sizeof f);
    f.mSampleRate = AUD_RATE;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
    f.mBytesPerPacket = 4;
    f.mFramesPerPacket = 1;
    f.mBytesPerFrame = 4;
    f.mChannelsPerFrame = 2;
    f.mBitsPerChannel = 16;
    g_aud_t0 = host_time_us();
    /* a NULL run loop: the callbacks come on the queue's own high-priority thread */
    if (AudioQueueNewOutput(&f, aq_callback, NULL, NULL, NULL, 0, &g_aq) != noErr) {
        g_aq = NULL;
        host_log("sound: no output device");
        return;
    }
    for (i = 0; i < AUD_NBUF; i++) {
        AudioQueueBufferRef b;
        if (AudioQueueAllocateBuffer(g_aq, AUD_BLOCK * 4u, &b) != noErr) continue;
        memset(b->mAudioData, 0, AUD_BLOCK * 4u);
        b->mAudioDataByteSize = AUD_BLOCK * 4u;
        AudioQueueEnqueueBuffer(g_aq, b, 0, NULL);
    }
    if (AudioQueueStart(g_aq, NULL) != noErr) host_log("sound: the output did not start");
}

static void audio_stop(void)
{
    if (g_aq == NULL) return;
    AudioQueueStop(g_aq, true);
    AudioQueueDispose(g_aq, true);
    g_aq = NULL;
    if (g_opt.verbose) {
        char line[80];
        snprintf(line, sizeof line, "sound: %u underruns", g_aud_underruns);
        host_log(line);
    }
}

/* ==== the game thread ==================================================================================== */
int host_should_quit(void)
{
    return atomic_load(&g_quit) != 0;
}

static void alert(NSString *text, NSAlertStyle style)
{
    NSAlert *a = [[NSAlert alloc] init];
    a.messageText = APP_CAPTION;
    a.informativeText = text;
    a.alertStyle = style;
    [a runModal];
}

void host_fatal(const char *text)
{
    NSString *s = [NSString stringWithUTF8String:text] ?: @"The game stopped with an error.";
    void (^show)(void) = ^{
      g_modal++;
      update_pause();
      alert(s, NSAlertStyleCritical);
      exit(3);
    };
    if (g_logfile != NULL) fflush(g_logfile);
    on_main(show, 1); /* from the game thread: it waits here, the process ends after the alert */
    exit(3);
}

static void *game_thread(void *unused)
{
    (void)unused;
    game_main(&g_opt);
    atomic_store(&g_game_done, 1);
    on_main(^{
      [NSApp terminate:nil];
    }, 0);
    return NULL;
}

static void update_pause(void)
{
    rt_set_paused(g_minimized || g_modal);
    update_capture();
}

/* ==== the keyboard ======================================================================================= */
/* macOS virtual key codes (kVK_*, by position on the keyboard, as scancodes are) to PC scancode set 1;
 * 0: not for the game (Command, Fn, media keys) */
static uint16_t g_scan[128] = {
    [0x00] = 0x1E, [0x01] = 0x1F, [0x02] = 0x20, [0x03] = 0x21, [0x04] = 0x23, [0x05] = 0x22, [0x06] = 0x2C,
    [0x07] = 0x2D, [0x08] = 0x2E, [0x09] = 0x2F, [0x0A] = 0x56, [0x0B] = 0x30, [0x0C] = 0x10, [0x0D] = 0x11,
    [0x0E] = 0x12, [0x0F] = 0x13, [0x10] = 0x15, [0x11] = 0x14, [0x12] = 0x02, [0x13] = 0x03, [0x14] = 0x04,
    [0x15] = 0x05, [0x16] = 0x07, [0x17] = 0x06, [0x18] = 0x0D, [0x19] = 0x0A, [0x1A] = 0x08, [0x1B] = 0x0C,
    [0x1C] = 0x09, [0x1D] = 0x0B, [0x1E] = 0x1B, [0x1F] = 0x18, [0x20] = 0x16, [0x21] = 0x1A, [0x22] = 0x17,
    [0x23] = 0x19, [0x24] = 0x1C, [0x25] = 0x26, [0x26] = 0x24, [0x27] = 0x28, [0x28] = 0x25, [0x29] = 0x27,
    [0x2A] = 0x2B, [0x2B] = 0x33, [0x2C] = 0x35, [0x2D] = 0x31, [0x2E] = 0x32, [0x2F] = 0x34, [0x30] = 0x0F,
    [0x31] = 0x39, [0x32] = 0x29, [0x33] = 0x0E, [0x35] = 0x01,
    [0x38] = 0x2A,   /* Shift */
    [0x39] = 0x3A,   /* Caps Lock */
    [0x3A] = 0x38,   /* Option: Alt */
    [0x3B] = 0x1D,   /* Control */
    [0x3C] = 0x36,   /* right Shift */
    [0x3D] = 0xE038, /* right Option: right Alt */
    [0x3E] = 0xE01D, /* right Control */
    [0x41] = 0x53, [0x43] = 0x37, [0x45] = 0x4E,
    [0x47] = 0x45,   /* keypad Clear: Num Lock */
    [0x4B] = 0xE035, [0x4C] = 0xE01C, [0x4E] = 0x4A, [0x52] = 0x52, [0x53] = 0x4F, [0x54] = 0x50,
    [0x55] = 0x51, [0x56] = 0x4B, [0x57] = 0x4C, [0x58] = 0x4D, [0x59] = 0x47, [0x5B] = 0x48, [0x5C] = 0x49,
    [0x5D] = 0x7D, [0x5E] = 0x73, /* JIS Yen and underscore */
    [0x60] = 0x3F, [0x61] = 0x40, [0x62] = 0x41, [0x63] = 0x3D, [0x64] = 0x42, [0x65] = 0x43, [0x67] = 0x57,
    [0x6D] = 0x44, [0x6F] = 0x58,
    [0x72] = 0xE052, /* Help (on older keyboards where Insert is): Insert */
    [0x73] = 0xE047, [0x74] = 0xE049, [0x75] = 0xE053, [0x76] = 0x3E, [0x77] = 0xE04F, [0x78] = 0x3C,
    [0x79] = 0xE051, [0x7A] = 0x3B, [0x7B] = 0xE04B, [0x7C] = 0xE04D, [0x7D] = 0xE050, [0x7E] = 0xE048,
};

static uint8_t g_keys_down[512]; /* by scancode (+256 for extended keys): what the game holds now */
static int g_buttons, g_ctrl_click;

static int key_slot(uint32_t sc)
{
    return (int)(sc & 0xFFu) + ((sc & 0xE000u) ? 256 : 0);
}

static void key_to_game(uint32_t sc, int down)
{
    int i = key_slot(sc);
    if (!down && !g_keys_down[i]) return; /* a release whose press the game never saw (a shortcut's key) */
    g_keys_down[i] = (uint8_t)down;
    if (g_opt.verbose >= 2) {
        char line[48];
        snprintf(line, sizeof line, "key %04x %s", (unsigned)sc, down ? "down" : "up");
        host_log(line);
    }
    rt_key_event(sc, down);
}

/* Shift, Control and Option are passed to the game only once a key comes with them (or alone, on release), so
 * that the keys of a Cmd shortcut never reach the game (on Windows a stray key once skipped the intro).  A
 * modifier held when Command goes down belongs to the shortcut. */
enum { MOD_LSHIFT, MOD_RSHIFT, MOD_LCTRL, MOD_RCTRL, MOD_LALT, MOD_RALT, MOD_COUNT };
static const uint16_t g_mod_key[MOD_COUNT] = {0x38, 0x3C, 0x3B, 0x3E, 0x3A, 0x3D};
static const NSUInteger g_mod_bit[MOD_COUNT] = {0x02, 0x04, 0x01, 0x2000, 0x20, 0x40}; /* NX_DEVICE*KEYMASK */
static int g_mod_down[MOD_COUNT], g_mod_held[MOD_COUNT], g_mod_used[MOD_COUNT];
static int g_cmd_down;

static void mods_flush(void)
{
    int m;
    for (m = 0; m < MOD_COUNT; m++)
        if (g_mod_held[m] && !g_mod_used[m]) {
            g_mod_held[m] = 0;
            key_to_game(g_scan[g_mod_key[m]], 1);
        }
}

static void mods_used(void)
{
    int m;
    for (m = 0; m < MOD_COUNT; m++)
        if (g_mod_held[m]) g_mod_used[m] = 1;
}

static void release_all(void)
{
    int i;
    for (i = 0; i < MOD_COUNT; i++) g_mod_down[i] = g_mod_held[i] = g_mod_used[i] = 0;
    g_cmd_down = 0;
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
    g_ctrl_click = 0;
}

static void key_event(NSEvent *e, int down)
{
    uint32_t sc = e.keyCode < 128 ? g_scan[e.keyCode] : 0u;
    if (sc == 0) return;
    if (down) {
        if (e.modifierFlags & NSEventModifierFlagCommand) return; /* the app's (a shortcut, or nothing) */
        mods_flush();
        key_to_game(sc, 1); /* auto-repeat sends the make code again, as a PC keyboard does */
    } else {
        key_to_game(sc, 0);
    }
}

static void flags_event(NSEvent *e)
{
    NSUInteger f = e.modifierFlags;
    int m;
    int cmd = (f & NSEventModifierFlagCommand) != 0;
    if (cmd && !g_cmd_down) mods_used();
    g_cmd_down = cmd;
    if (e.keyCode == 0x39) { /* Caps Lock: macOS reports its state; the PC gets a press and a release */
        key_to_game(0x3A, 1);
        key_to_game(0x3A, 0);
        return;
    }
    for (m = 0; m < MOD_COUNT; m++) {
        int now = (f & g_mod_bit[m]) != 0;
        if (now == g_mod_down[m]) continue;
        g_mod_down[m] = now;
        if (now) {
            g_mod_held[m] = 1;
            g_mod_used[m] = cmd;
        } else {
            if (g_mod_held[m] && !g_mod_used[m]) key_to_game(g_scan[g_mod_key[m]], 1); /* alone: press now */
            g_mod_held[m] = 0;
            g_mod_used[m] = 0;
            key_to_game(g_scan[g_mod_key[m]], 0);
        }
    }
}

/* ==== the pointer ======================================================================================== */
/* In full screen, while the game has the focus, the pointer is captured: the system cursor is hidden and held
 * in place, the motion moves a pointer of our own that cannot leave the picture (the game draws it).  On a
 * second display the system pointer would otherwise wander there, where a click goes to another app.  In a
 * window a click in the picture captures it the same way (the title bar says so), until Cmd+Shift+M releases it
 * or the window loses the focus: as on Windows, where it is Alt+M. */
static int g_captured;
static int g_click_cap;    /* in a window: captured by a click, until Cmd+Shift+M or the focus goes */
static NSPoint g_cap_pos;  /* the captured pointer, in view coordinates (top-left origin) */
static NSPoint g_last_pos; /* where the game's pointer was put last, in view coordinates */
static NSPoint g_ptr_pos;  /* where the system pointer was seen last, in view coordinates */
static int g_cap_at_click; /* the capture begins at the click that asks for it */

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

static void send_pos(NSPoint p)
{
    View v;
    int vw, vh, fw, fh;
    double bs, fx, fy;
    view_pixels(&vw, &vh, &bs);
    os_unfair_lock_lock(&g_frame_lock);
    fw = g_fw;
    fh = g_fh;
    v = view_of(fw, fh, g_fcw, g_fch);
    os_unfair_lock_unlock(&g_frame_lock);
    if (v.split && fw > 0 && fh > 0) {
        /* the mission view: the pixel of the picture under the pointer, in the panel or in the city, as a
         * fraction of the whole picture (wide.c maps it back the same way) */
        int x = (int)floor(p.x * bs), y = (int)floor(p.y * bs), px, py;
        PxRect r;
        if (x < v.city.l) {
            r = v.panel;
            if (r.r - r.l <= 0 || r.b - r.t <= 0) return;
            px = clampi(muldiv_floor(x - r.l, PANEL_W, r.r - r.l), 0, PANEL_W - 1);
            py = clampi(muldiv_floor(y - r.t, PANEL_H, r.b - r.t), 0, PANEL_H - 1);
        } else {
            r = v.city;
            if (r.r - r.l <= 0 || r.b - r.t <= 0) return;
            px = PANEL_W + clampi(muldiv_floor(x - r.l, v.cw, r.r - r.l), 0, v.cw - 1);
            py = clampi(muldiv_floor(y - r.t, v.ch, r.b - r.t), 0, v.ch - 1);
        }
        g_last_pos = p;
        rt_mouse_move(clampi((int)(((long long)px * 65536 + 32768) / fw), 0, 65535),
                      clampi((int)(((long long)py * 65536 + 32768) / fh), 0, 65535));
        return;
    }
    {
        NSRect r = px_rect(v.pic, bs);
        if (r.size.width <= 1 || r.size.height <= 1) return;
        g_last_pos = p;
        fx = (p.x - r.origin.x) * 65535.0 / (r.size.width - 1);
        fy = (p.y - r.origin.y) * 65535.0 / (r.size.height - 1);
        if (fx < 0) fx = 0;
        if (fx > 65535) fx = 65535;
        if (fy < 0) fy = 0;
        if (fy > 65535) fy = 65535;
        rt_mouse_move((int)(fx + 0.5), (int)(fy + 0.5));
    }
}

/* the point of the view at `p` in the global display coordinates CGWarpMouseCursorPosition takes (top-left of
 * the main display) */
static CGPoint view_to_global(NSPoint p)
{
    NSPoint w = [g_view convertPoint:p toView:nil];
    NSPoint s = [g_window convertPointToScreen:w];
    CGFloat top = NSMaxY([NSScreen screens][0].frame);
    return CGPointMake(s.x, top - s.y);
}

static NSPoint clamp_to_picture(NSPoint p)
{
    NSRect r = [g_view pictureRect];
    if (p.x < r.origin.x) p.x = r.origin.x;
    if (p.x > NSMaxX(r) - 1) p.x = NSMaxX(r) - 1;
    if (p.y < r.origin.y) p.y = r.origin.y;
    if (p.y > NSMaxY(r) - 1) p.y = NSMaxY(r) - 1;
    return p;
}

/* whether the running program uses the mouse (rt_mouse_used): then it draws its own pointer and the system's is
 * hidden over the picture.  A program that does not (the launcher, the intro) gets the system pointer, which
 * hides itself after two seconds without motion, and no capture. */
static int g_game_mouse;

static void update_capture(void)
{
    int want = (g_full || g_click_cap) && g_game_mouse && !g_fs_transition && !g_minimized && !g_modal &&
               !g_in_menu && !atomic_load(&g_quit) && NSApp.isActive && g_window.isKeyWindow;
    if (want && !g_captured) {
        /* from the system pointer when it is on the picture, else from where the game's pointer is */
        NSPoint m = g_cap_at_click ? g_ptr_pos /* where the click was */
                                   : [g_view convertPoint:[g_window mouseLocationOutsideOfEventStream] fromView:nil];
        g_cap_pos = clamp_to_picture(NSPointInRect(m, [g_view pictureRect]) ? m : g_last_pos);
        CGWarpMouseCursorPosition(view_to_global(g_cap_pos));
        CGAssociateMouseAndMouseCursorPosition(false);
        [NSCursor hide];
        g_captured = 1;
        send_pos(g_cap_pos);
    } else if (!want && g_captured) {
        CGWarpMouseCursorPosition(view_to_global(g_cap_pos)); /* the system pointer shows where the game's was */
        CGAssociateMouseAndMouseCursorPosition(true);
        [NSCursor unhide];
        g_captured = 0;
        g_ptr_pos = g_cap_pos;
    }
}

/* the pointer captured in a window, or released; the title bar says how to release it */
static void set_click_capture(int on)
{
    on = on && !g_full && g_game_mouse;
    if (on != g_click_cap) {
        g_click_cap = on;
        if (g_opt.verbose >= 2) host_log(on ? "mouse: captured by a click" : "mouse: released");
        g_window.title = on ? APP_CAPTION @" - Mouse captured CMD+SHIFT+M to release" : APP_CAPTION;
    }
    update_capture();
}

/* ==== the view =========================================================================================== */
@implementation SynView {
    CALayer *_panel, *_city;       /* the picture (or the mission's panel), and the mission's city view */
    CALayer *_panelCur, *_cityCur; /* smooth motion: the game's pointer over each part */
    NSCursor *_blank;
    View _shown;                   /* where the picture was put last */
    /* the part a layer shows now, when showFrame put it there: the game presents its menus 70 times a second, the
     * same picture mostly, which is not scaled again */
    struct {
        uint32_t *pix;
        size_t cap;
        int ok, sw, sh, crt;
        PxRect r;
    } _last[2];
}

static CALayer *part_layer(void)
{
    CALayer *l = [CALayer layer];
    l.magnificationFilter = kCAFilterNearest; /* the pictures come at the size shown; if not, sharp pixels */
    l.minificationFilter = kCAFilterLinear;
    l.contentsGravity = kCAGravityResize;
    l.masksToBounds = YES;
    l.actions = @{
        @"contents" : [NSNull null],
        @"contentsRect" : [NSNull null],
        @"bounds" : [NSNull null],
        @"position" : [NSNull null],
        @"hidden" : [NSNull null]
    };
    return l;
}

- (instancetype)initWithFrame:(NSRect)frame
{
    NSImage *img;
    self = [super initWithFrame:frame];
    self.wantsLayer = YES;
    self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawNever;
    self.layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
    _panel = part_layer();
    _city = part_layer();
    _panelCur = part_layer();
    _cityCur = part_layer();
    _panel.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
    _city.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
    _city.hidden = YES;
    _panelCur.hidden = YES;
    _cityCur.hidden = YES;
    [_panel addSublayer:_panelCur];
    [_city addSublayer:_cityCur];
    [self.layer addSublayer:_panel];
    [self.layer addSublayer:_city];
    img = [[NSImage alloc] initWithSize:NSMakeSize(16, 16)];
    _blank = [[NSCursor alloc] initWithImage:img hotSpot:NSZeroPoint];
    {
        /* smooth motion: a new picture at every refresh of the screen while a step is being shown */
        NSTimer *t = [NSTimer timerWithTimeInterval:1.0 / 120.0
                                             target:self
                                           selector:@selector(smoothTick:)
                                           userInfo:nil
                                            repeats:YES];
        t.tolerance = 0.001;
        [NSRunLoop.mainRunLoop addTimer:t forMode:NSRunLoopCommonModes];
    }
    return self;
}

- (void)smoothTick:(NSTimer *)t
{
    int animate;
    (void)t;
    os_unfair_lock_lock(&g_frame_lock);
    animate = sm_animating(host_time_us());
    os_unfair_lock_unlock(&g_frame_lock);
    if (animate && !g_minimized) [self showFrame];
}

- (BOOL)isFlipped
{
    return YES;
}

- (BOOL)acceptsFirstResponder
{
    return YES;
}

- (BOOL)wantsUpdateLayer
{
    return YES;
}

- (void)updateLayer
{
}

/* where the picture is in the view (with the mission view, the box around the panel and the city) */
- (NSRect)pictureRect
{
    int vw, vh;
    double bs;
    view_pixels(&vw, &vh, &bs);
    return px_rect(current_view().pic, bs);
}

/* --verbose 2: how long showing a frame takes (with the CRT filter it is the most work the UI thread does) */
static uint64_t g_show_us, g_show_max, g_show_from;
static int g_show_n;

static void show_stats(uint64_t t0, int dw, int dh)
{
    uint64_t t = host_time_us(), d = t - t0;
    g_show_us += d;
    if (d > g_show_max) g_show_max = d;
    g_show_n++;
    if (g_show_from == 0) g_show_from = t;
    if (t - g_show_from >= 5000000u) {
        char line[160];
        snprintf(line, sizeof line, "video: %d frames in %.1f s, %.2f ms each (at most %.2f), %dx%d px, crt %d",
                 g_show_n, (double)(t - g_show_from) / 1e6, (double)g_show_us / g_show_n / 1000.0,
                 (double)g_show_max / 1000.0, dw, dh, g_crt_on);
        host_log(line);
        g_show_us = g_show_max = 0;
        g_show_n = 0;
        g_show_from = t;
    }
}

/* the movie frame for the picture at `dw` x `dh` device pixels (a new reference), or NULL (the game's picture
 * is shown then).  The game's own pixels (g_mv_game) go over it where g_mv_mask says (keep_n of them). */
static CGImageRef movie_image(int dw, int dh, int fade, int keep_n, const char *path)
{
    const uint32_t *pix;
    int w, h, x, y, pass;
    unsigned serial;
    uint32_t *out;
    size_t bytes = (size_t)dw * (size_t)dh * 4u;
    if (dw < 16 || dh < 16) return NULL;
    if (!mmovie_lock(path, &pix, &w, &h, &serial)) return NULL;
    if (g_sc_img == NULL || serial != g_sc_serial || dw != g_sc_w || dh != g_sc_h || fade != g_sc_fade ||
        strcmp(path, g_sc_path) != 0) {
        if (g_sc_img != NULL) CGImageRelease(g_sc_img);
        g_sc_img = NULL;
        g_sc_pix = NULL;
        out = (uint32_t *)malloc(bytes);
        if (g_sc == NULL) g_sc = scale_create();
        if (out == NULL || g_sc == NULL || !scale_prepare(g_sc, pix, w, h, w, dw, dh, fade)) {
            mmovie_unlock();
            free(out);
            return NULL;
        }
        for (pass = 0; pass < scale_passes(g_sc); pass++) {
            /* the rows in chunks over all cores */
            int rows = scale_pass_rows(g_sc, pass);
            Scaler *sc = g_sc;
            dispatch_apply((size_t)(rows + SCALE_CHUNK_ROWS - 1) / SCALE_CHUNK_ROWS, DISPATCH_APPLY_AUTO, ^(size_t i) {
              int y0 = (int)i * SCALE_CHUNK_ROWS, y1 = y0 + SCALE_CHUNK_ROWS < rows ? y0 + SCALE_CHUNK_ROWS : rows;
              scale_run(sc, pass, y0, y1, out, dw);
            });
        }
        g_sc_img = make_image(out, dw, dh); /* owns `out` now */
        if (g_sc_img == NULL) {
            mmovie_unlock();
            return NULL;
        }
        g_sc_pix = out;
        g_sc_serial = serial;
        g_sc_w = dw;
        g_sc_h = dh;
        g_sc_fade = fade;
        snprintf(g_sc_path, sizeof g_sc_path, "%s", path);
    }
    mmovie_unlock();
    if (keep_n <= 0) return CGImageRetain(g_sc_img);
    out = (uint32_t *)malloc(bytes);
    if (out == NULL) return CGImageRetain(g_sc_img);
    memcpy(out, g_sc_pix, bytes);
    {
        /* the game's own pixels on top, each as the block it is at this size */
        for (y = 0; y < dh; y++) {
            int sy = y * MV_H / dh;
            const uint8_t *mrow = g_mv_mask + sy * MV_W;
            const uint32_t *grow = g_mv_game + sy * MV_W;
            uint32_t *o = out + (size_t)y * (size_t)dw;
            if (memchr(mrow, 1, MV_W) == NULL) continue;
            for (x = 0; x < dw; x++) {
                int sx = x * MV_W / dw;
                if (mrow[sx]) o[x] = grow[sx];
            }
        }
    }
    return make_image(out, dw, dh);
}

/* a part's layer at `r` with `img`, of which it shows `crop` (in fractions) */
static void part_show(CALayer *l, PxRect r, double bs, CGImageRef img, CGRect crop)
{
    l.frame = px_rect(r, bs);
    l.contents = (__bridge id)img;
    l.contentsRect = crop;
    l.hidden = NO;
}

/* the pointer's layer in the part at `box`: `img` with its top left at x, y of the view (screen pixels), w x h */
static void cursor_show(CALayer *l, PxRect box, double bs, CGImageRef img, double x, double y, double w, double h)
{
    l.frame = NSMakeRect((x - box.l) / bs, (y - box.t) / bs, w / bs, h / bs);
    l.contents = (__bridge id)img;
    l.hidden = NO;
}

/* the picture went elsewhere in the view: the pointer's rectangle and its confinement follow */
- (void)placed:(const View *)v
{
    if (memcmp(v, &_shown, sizeof *v) == 0) return;
    _shown = *v;
    [self.window invalidateCursorRectsForView:self];
    if (g_captured) {
        g_cap_pos = clamp_to_picture(g_cap_pos);
        send_pos(g_cap_pos);
    }
}

/* smooth motion: the set `set` at `u` of its step into the panel and the city of `v` (as win32_main.c's
 * sm_paint).  The set is marked busy, so its pictures stay while this reads them. */
- (void)showSmooth:(int)set at:(double)u view:(const View *)v scale:(double)bs
{
    const SmSet *s = &g_sms[set];
    HostMotion m = s->m;
    int phase, pw, ph, cwp, chp, rw = m.region_w, rh = m.region_h, W = s->w, cw = s->cw, ch = s->ch, over_city;
    double fx, fy, sx, sy, ps, mx, my;
    const uint32_t *pic;
    NSPoint p = g_captured ? g_cap_pos : g_ptr_pos;
    CGRect unit = CGRectMake(0, 0, 1, 1);
    pw = v->panel.r - v->panel.l;
    ph = v->panel.b - v->panel.t;
    cwp = v->city.r - v->city.l;
    chp = v->city.b - v->city.t;
    if (pw <= 0 || ph <= 0 || cwp <= 0 || chp <= 0 || cw <= 0 || ch <= 0 || rw < cw || rh < ch) return;
    phase = (int)(u * m.phases);
    if (phase > m.phases - 1) phase = m.phases - 1;
    if (phase < 0) phase = 0;
    pic = s->pic[phase];
    /* where the city view is in the region now (game pixels) */
    fx = m.ox - (1.0 - u) * s->from_x;
    fy = m.oy - (1.0 - u) * s->from_y;
    mx = p.x * bs;
    my = p.y * bs;
    over_city = mx >= v->city.l;
    sx = (double)cwp / cw;
    sy = (double)chp / ch;
    ps = (double)pw / PANEL_W;
    if (g_crt_on) {
        /* the CRT filter works on the game's pixels: the parts at the game's size, the city view at the nearest
         * whole pixel of its way, the pointer drawn into them */
        int gx = (int)floor(fx + 0.5), gy = (int)floor(fy + 0.5), y;
        uint32_t *tp = pix_alloc((size_t)PANEL_W * PANEL_H), *tc = pix_alloc((size_t)cw * (size_t)ch);
        CGImageRef ip, ic;
        if (tp == NULL || tc == NULL) {
            free(tp);
            free(tc);
            return;
        }
        if (gx > rw - cw) gx = rw - cw;
        if (gy > rh - ch) gy = rh - ch;
        if (gx < 0) gx = 0;
        if (gy < 0) gy = 0;
        for (y = 0; y < PANEL_H; y++)
            memcpy(tp + y * PANEL_W, s->pic[m.phases - 1] + (size_t)y * (size_t)W, PANEL_W * sizeof *tp);
        for (y = 0; y < ch; y++)
            memcpy(tc + (size_t)y * (size_t)cw, pic + (size_t)(gy + y) * (size_t)W + PANEL_W + gx, (size_t)cw * sizeof *tc);
        if (m.cursor != NULL) { /* at the scale of the part its hot spot is over, on both parts (in their pixels) */
            double cs = over_city ? sx : ps, ct = over_city ? sy : ps;
            double x = mx - m.hot_x * cs, yy = my - m.hot_y * ct;
            sm_draw_cursor(tp, PANEL_W, PANEL_H, 0, 0, m.cursor, m.cursor_w, m.cursor_h, (x - v->panel.l) / ps,
                           (yy - v->panel.t) / ps, cs / ps, ct / ps);
            sm_draw_cursor(tc, cw, ch, 0, 0, m.cursor, m.cursor_w, m.cursor_h, (x - v->city.l) / sx, (yy - v->city.t) / sy,
                           cs / sx, ct / sy);
        }
        ip = part_image(0, tp, PANEL_W, PANEL_H, pw, ph);
        ic = part_image(1, tc, cw, ch, cwp, chp);
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        part_show(_panel, v->panel, bs, ip, unit);
        part_show(_city, v->city, bs, ic, unit);
        _last[0].ok = _last[1].ok = 0;
        _panelCur.hidden = YES;
        _cityCur.hidden = YES;
        [CATransaction commit];
        CGImageRelease(ip);
        CGImageRelease(ic);
        return;
    }
    {
        /* the parts scaled: the panel once a set, each picture's region once; the city view is the part of the
         * region at its place, to the screen pixel */
        int dw = (int)floor(rw * sx + 0.5), dh = (int)floor(rh * sy + 0.5);
        int X = (int)floor(fx * sx + 0.5), Y = (int)floor(fy * sy + 0.5);
        CGImageRef pan, reg, cur = NULL;
        if (dw < cwp || dh < chp) return;
        pan = sm_scaled(&g_smc[HOST_SMOOTH_MAX], m.serial, 0, s->pic[m.phases - 1], W, PANEL_W, PANEL_H, pw, ph);
        reg = sm_scaled(&g_smc[phase], m.serial, phase, pic + PANEL_W, W, rw, rh, dw, dh);
        if (pan == NULL || reg == NULL) return;
        if (X > dw - cwp) X = dw - cwp;
        if (Y > dh - chp) Y = dh - chp;
        if (X < 0) X = 0;
        if (Y < 0) Y = 0;
        if (m.cursor != NULL) cur = cursor_image(m.cursor, m.cursor_w, m.cursor_h);
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        _last[0].ok = _last[1].ok = 0;
        part_show(_panel, v->panel, bs, pan, unit);
        part_show(_city, v->city, bs, reg,
                  CGRectMake((double)X / dw, (double)Y / dh, (double)cwp / dw, (double)chp / dh));
        if (cur != NULL) { /* at the scale of the part its hot spot is over, on both parts */
            double cs = over_city ? sx : ps, ct = over_city ? sy : ps;
            double x = floor(mx - m.hot_x * cs + 0.5), y = floor(my - m.hot_y * ct + 0.5);
            cursor_show(_panelCur, v->panel, bs, cur, x, y, m.cursor_w * cs, m.cursor_h * ct);
            cursor_show(_cityCur, v->city, bs, cur, x, y, m.cursor_w * cs, m.cursor_h * ct);
        } else {
            _panelCur.hidden = YES;
            _cityCur.hidden = YES;
        }
        [CATransaction commit];
    }
}

- (void)showFrame
{
    uint64_t t0 = host_time_us();
    View v;
    double bs, u = 0.0;
    int vw, vh, fw, fh, n = 0, i, set, mv = 0, fade = 256, keep_n = 0;
    char path[1100];
    struct {
        int sx, sw, sh;
        PxRect r;
        uint32_t *copy;
    } part[2];
    CGImageRef img[2] = {NULL, NULL};
    [self checkGameMouse];
    view_pixels(&vw, &vh, &bs);
    os_unfair_lock_lock(&g_frame_lock);
    sm_advance(t0, 0);
    fw = g_fw;
    fh = g_fh;
    v = view_of(fw, fh, g_fcw, g_fch);
    set = v.split ? g_sm_show : -1;
    if (set >= 0) {
        g_sm_busy = set;
        u = sm_progress(t0);
    } else if (fw > 0 && fh > 0) {
        /* the parts are copied: the game goes on while they are scaled */
        n = v.split ? 2 : 1;
        part[0].sx = 0;
        part[0].sw = v.split ? PANEL_W : fw;
        part[0].sh = v.split ? PANEL_H : fh;
        part[0].r = v.split ? v.panel : v.pic;
        part[1].sx = PANEL_W;
        part[1].sw = v.cw;
        part[1].sh = v.ch;
        part[1].r = v.city;
        for (i = 0; i < n; i++) {
            int y;
            if (part[i].sh > fh) part[i].sh = fh;
            part[i].copy = pix_alloc((size_t)part[i].sw * (size_t)part[i].sh);
            if (part[i].copy == NULL) continue;
            for (y = 0; y < part[i].sh; y++)
                memcpy(part[i].copy + (size_t)y * (size_t)part[i].sw, g_frame + (size_t)y * (size_t)fw + part[i].sx,
                       (size_t)part[i].sw * 4u);
        }
        if (n == 1 && g_hd_on && g_movie_dir[0] && g_mv_on && fw == MV_W && fh == MV_H) {
            mv = 1;
            memcpy(path, g_mv_path, sizeof path);
            fade = g_mv_fade;
            keep_n = g_mv_keep_n;
            if (keep_n > 0) {
                memcpy(g_mv_mask, g_mv_keep, sizeof g_mv_mask);
                memcpy(g_mv_game, g_frame, sizeof g_mv_game);
            }
        }
    }
    os_unfair_lock_unlock(&g_frame_lock);
    if (set < 0 && n == 0) return;
    [self placed:&v];
    if (set >= 0) {
        [self showSmooth:set at:u view:&v scale:bs];
        os_unfair_lock_lock(&g_frame_lock);
        g_sm_busy = -1;
        os_unfair_lock_unlock(&g_frame_lock);
        if (g_opt.verbose >= 2) show_stats(t0, vw, vh);
        return;
    }
    for (i = 0; i < n; i++) {
        int dw = part[i].r.r - part[i].r.l, dh = part[i].r.b - part[i].r.t;
        size_t np = (size_t)part[i].sw * (size_t)part[i].sh;
        if (part[i].copy == NULL) continue;
        if (mv && (img[i] = movie_image(dw, dh, fade, keep_n, path)) != NULL) {
            pix_free(part[i].copy, np);
            _last[i].ok = 0;
            continue;
        }
        if (_last[i].ok && _last[i].sw == part[i].sw && _last[i].sh == part[i].sh && _last[i].crt == g_crt_on &&
            memcmp(&_last[i].r, &part[i].r, sizeof part[i].r) == 0 && memcmp(_last[i].pix, part[i].copy, np * 4u) == 0) {
            pix_free(part[i].copy, np); /* the layer shows just this */
            continue;
        }
        _last[i].ok = 0;
        if (np > _last[i].cap) {
            uint32_t *b = (uint32_t *)realloc(_last[i].pix, np * 4u);
            if (b != NULL) {
                _last[i].pix = b;
                _last[i].cap = np;
            }
        }
        if (np <= _last[i].cap) {
            memcpy(_last[i].pix, part[i].copy, np * 4u);
            _last[i].sw = part[i].sw;
            _last[i].sh = part[i].sh;
            _last[i].crt = g_crt_on;
            _last[i].r = part[i].r;
            _last[i].ok = 1;
        }
        img[i] = part_image(i, part[i].copy, part[i].sw, part[i].sh, dw, dh);
    }
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (img[0] != NULL) part_show(_panel, part[0].r, bs, img[0], CGRectMake(0, 0, 1, 1));
    if (n == 2 && img[1] != NULL)
        part_show(_city, part[1].r, bs, img[1], CGRectMake(0, 0, 1, 1));
    else if (n == 1) {
        _city.hidden = YES;
        _last[1].ok = 0;
    }
    _panelCur.hidden = YES;
    _cityCur.hidden = YES;
    [CATransaction commit];
    CGImageRelease(img[0]);
    CGImageRelease(img[1]);
    if (g_opt.verbose >= 2) show_stats(t0, vw, vh);
}

- (void)setFrameSize:(NSSize)size
{
    [super setFrameSize:size];
    [self.window invalidateCursorRectsForView:self];
    apply_wide();
    apply_smooth(); /* the screen's refresh rate may have changed with it */
    [self showFrame];
}

- (void)viewDidChangeBackingProperties
{
    [super viewDidChangeBackingProperties];
    apply_wide(); /* the view has another number of screen pixels */
    apply_smooth();
    [self showFrame];
}

/* a game that uses the mouse draws its own pointer over the picture: the system's is hidden there */
- (void)resetCursorRects
{
    [self addCursorRect:[self pictureRect] cursor:g_game_mouse ? _blank : NSCursor.arrowCursor];
}

/* the running program started or stopped using the mouse (checked with every frame) */
- (void)checkGameMouse
{
    int used = rt_mouse_used() != 0;
    if (used == g_game_mouse) return;
    g_game_mouse = used;
    [self.window invalidateCursorRectsForView:self];
    if (!used) set_click_capture(0);
    update_capture();
    if (!used) [self performSelector:@selector(idleHide) withObject:nil afterDelay:2.0];
}

/* without the game's pointer the system's shows while it moves and hides after two seconds still */
- (void)idleHide
{
    NSPoint p = [self convertPoint:[self.window mouseLocationOutsideOfEventStream] fromView:nil];
    if (!g_game_mouse && NSApp.isActive && NSPointInRect(p, [self pictureRect])) [NSCursor setHiddenUntilMouseMoves:YES];
}

/* ---- keyboard ---- */
/* Control or Command with + (or =), - and 0, on the main keys or the keypad: the zoom, not for the game */
static int zoom_key(NSEvent *e)
{
    NSString *c = e.charactersIgnoringModifiers;
    unichar ch = c.length > 0 ? [c characterAtIndex:0] : 0;
    if (e.keyCode == 0x45 || (e.keyCode != 0x4E && e.keyCode != 0x52 && (ch == '+' || ch == '='))) {
        if (!e.isARepeat) set_zoom(g_zoom + 1);
    } else if (e.keyCode == 0x4E || (e.keyCode != 0x52 && (ch == '-' || ch == '_'))) {
        if (!e.isARepeat) set_zoom(g_zoom - 1);
    } else if (e.keyCode == 0x52 || ch == '0') {
        set_zoom(0);
    } else {
        return 0;
    }
    return 1;
}

- (void)keyDown:(NSEvent *)e
{
    if ((e.modifierFlags & NSEventModifierFlagControl) && !(e.modifierFlags & NSEventModifierFlagOption) && zoom_key(e)) {
        mods_used(); /* Control with + - 0 that did not come as a key equivalent (the keypad's) */
        return;
    }
    key_event(e, 1);
}

- (void)keyUp:(NSEvent *)e
{
    key_event(e, 0);
}

- (void)flagsChanged:(NSEvent *)e
{
    flags_event(e);
}

/* key presses with Control come here before keyDown; they are the game's (Cmd ones go on to the menus) */
- (BOOL)performKeyEquivalent:(NSEvent *)e
{
    if (e.type == NSEventTypeKeyDown && self.window.firstResponder == self &&
        (e.modifierFlags & (NSEventModifierFlagControl | NSEventModifierFlagCommand)) &&
        !(e.modifierFlags & NSEventModifierFlagOption) && zoom_key(e)) {
        mods_used(); /* the Control held belongs to the zoom */
        return YES;
    }
    if (e.type == NSEventTypeKeyDown && !(e.modifierFlags & NSEventModifierFlagCommand) &&
        self.window.firstResponder == self) {
        key_event(e, 1);
        return YES;
    }
    return NO;
}

/* ---- mouse ---- */
- (void)movedTo:(NSEvent *)e
{
    if (g_captured) {
        g_cap_pos.x += e.deltaX;
        g_cap_pos.y += e.deltaY;
        g_cap_pos = clamp_to_picture(g_cap_pos);
        send_pos(g_cap_pos);
        if (g_sm_show >= 0) request_show();
        return;
    }
    g_ptr_pos = [self convertPoint:e.locationInWindow fromView:nil];
    if (!g_game_mouse) {
        [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(idleHide) object:nil];
        [self performSelector:@selector(idleHide) withObject:nil afterDelay:2.0];
    }
    {
        NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
        /* as on Windows: the game follows the pointer over the view, and while a button is held */
        if (NSPointInRect(p, self.bounds) || g_buttons) send_pos(p);
    }
    if (g_sm_show >= 0) request_show(); /* smooth motion: the view draws the game's pointer */
}

- (void)buttons:(int)b event:(NSEvent *)e
{
    [self movedTo:e];
    if (b != g_buttons) {
        /* as on Windows: a click in the window takes the pointer in */
        if (b && !g_buttons && !g_full && !g_click_cap && g_game_mouse) {
            g_cap_at_click = 1;
            set_click_capture(1);
            g_cap_at_click = 0;
        }
        g_buttons = b;
        rt_mouse_buttons(b);
    }
}

- (void)mouseMoved:(NSEvent *)e
{
    [self movedTo:e];
}

- (void)mouseDragged:(NSEvent *)e
{
    [self movedTo:e];
}

- (void)rightMouseDragged:(NSEvent *)e
{
    [self movedTo:e];
}

- (void)otherMouseDragged:(NSEvent *)e
{
    [self movedTo:e];
}

- (void)mouseDown:(NSEvent *)e
{
    /* Control+click is the right button; the Control belongs to the click, not the game */
    if (e.modifierFlags & NSEventModifierFlagControl) {
        int m;
        g_ctrl_click = 1;
        for (m = MOD_LCTRL; m <= MOD_RCTRL; m++)
            if (g_mod_held[m]) g_mod_used[m] = 1;
        mods_flush();
        [self buttons:g_buttons | 2 event:e];
        return;
    }
    mods_flush();
    [self buttons:g_buttons | 1 event:e];
}

- (void)mouseUp:(NSEvent *)e
{
    if (g_ctrl_click) {
        g_ctrl_click = 0;
        [self buttons:g_buttons & ~2 event:e];
        return;
    }
    [self buttons:g_buttons & ~1 event:e];
}

- (void)rightMouseDown:(NSEvent *)e
{
    mods_flush();
    [self buttons:g_buttons | 2 event:e];
}

- (void)rightMouseUp:(NSEvent *)e
{
    [self buttons:g_buttons & ~2 event:e];
}

- (void)otherMouseDown:(NSEvent *)e
{
    if (e.buttonNumber != 2) return;
    mods_flush();
    [self buttons:g_buttons | 4 event:e];
}

- (void)otherMouseUp:(NSEvent *)e
{
    if (e.buttonNumber != 2) return;
    [self buttons:g_buttons & ~4 event:e];
}

/* the wheel zooms the mission's city view: forward closer, a notch a step (a trackpad: two fingers up) */
- (void)scrollWheel:(NSEvent *)e
{
    static double acc;
    double d = e.scrollingDeltaY;
    if (e.directionInvertedFromDevice) d = -d;
    if (e.hasPreciseScrollingDeltas) {
        if (e.momentumPhase != NSEventPhaseNone) return; /* the glide after the fingers left */
        if (e.phase == NSEventPhaseBegan) acc = 0;
        acc += d;
        while (acc >= 40) {
            acc -= 40;
            set_zoom(g_zoom + 1);
        }
        while (acc <= -40) {
            acc += 40;
            set_zoom(g_zoom - 1);
        }
    } else if (d > 0) {
        set_zoom(g_zoom + 1);
    } else if (d < 0) {
        set_zoom(g_zoom - 1);
    }
}

/* a pinch on a trackpad zooms too: a step for each 12% */
- (void)magnifyWithEvent:(NSEvent *)e
{
    static double acc;
    if (e.phase == NSEventPhaseBegan) acc = 0;
    acc += e.magnification;
    while (acc >= 0.12) {
        acc -= 0.12;
        set_zoom(g_zoom + 1);
    }
    while (acc <= -0.12) {
        acc += 0.12;
        set_zoom(g_zoom - 1);
    }
}

/* no context menu: a right click is the game's */
- (NSMenu *)menuForEvent:(NSEvent *)e
{
    (void)e;
    return nil;
}
@end

#ifdef SYN_DEVTEST
void macos_state(char *out, size_t n)
{
    View v = current_view();
    snprintf(out, n,
             "gamemouse=%d full=%d captured=%d modal=%d minimized=%d menu=%d crt=%d wide=%d hd=%d movies=%d "
             "frame=%dx%d movie=%d buttons=%d active=%d key=%d zoom=%d clickcap=%d smooth=%d city=%dx%d "
             "panel=%d,%d-%d,%d cityat=%d,%d-%d,%d title=\"%s\"",
             g_game_mouse, g_full, g_captured, g_modal, g_minimized, g_in_menu, g_crt_on, g_wide_on, g_hd_on,
             g_movie_dir[0] != 0, g_fw, g_fh, g_mv_on, g_buttons, NSApp.isActive ? 1 : 0, g_window.isKeyWindow ? 1 : 0,
             g_zoom, g_click_cap, g_sm_show >= 0, g_fcw, g_fch, v.panel.l, v.panel.t, v.panel.r, v.panel.b, v.city.l,
             v.city.t, v.city.r, v.city.b, g_window.title.UTF8String);
}
#endif

/* how much city, in game pixels, fits beside the panel at a zoom level (at 0 the 400 lines fill the height, as
 * the panel does); cw x ch: the view in screen pixels */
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

/* the mission view fills the view (the window, or the screen in full screen): the core is told how much city
 * fits beside the panel */
static void apply_wide(void)
{
    int cw, ch, vw, vh;
    double bs;
    view_pixels(&cw, &ch, &bs);
    if (!g_wide_on || cw < 1 || ch < 1) {
        rt_set_view(0, 0);
        return;
    }
    if (g_zoom < 0 && g_zoom < zoom_min(cw, ch)) g_zoom = zoom_min(cw, ch); /* the view is smaller now */
    view_size(cw, ch, g_zoom, &vw, &vh);
    rt_set_view(vw, vh);
}

/* zoom levels: 0 as the view fits, up to ZOOM_MAX closer, further out in steps of 2^(1/6) as far as zoom_min
 * (the wheel, a pinch, Control or Command with + - 0, the View menu) */
static void set_zoom(int level)
{
    char v[16];
    int cw, ch;
    double bs;
    view_pixels(&cw, &ch, &bs);
    if (cw < 1 || ch < 1) return;
    if (level > ZOOM_MAX) level = ZOOM_MAX;
    if (level < 0 && level < zoom_min(cw, ch)) level = zoom_min(cw, ch);
    if (level == g_zoom) return;
    g_zoom = level;
    if (g_opt.verbose >= 2) {
        char line[48];
        snprintf(line, sizeof line, "zoom: level %d", level);
        host_log(line);
    }
    snprintf(v, sizeof v, "%d", level);
    ini_set("video", "zoom", v);
    apply_wide();
    [g_view showFrame];
}

/* smooth motion, with the widescreen mission view: about one picture for each refresh of the screen during a step
 * of 50 ms */
static void apply_smooth(void)
{
    NSInteger hz = 60;
    int n;
    if (@available(macOS 12.0, *)) {
        NSScreen *sc = g_window != nil && g_window.screen != nil ? g_window.screen : NSScreen.mainScreen;
        if (sc != nil && sc.maximumFramesPerSecond > 1) hz = sc.maximumFramesPerSecond;
    }
    n = (int)((hz + 19) / 20);
    if (n < 2) n = 2;
    if (n > HOST_SMOOTH_MAX) n = HOST_SMOOTH_MAX;
    rt_set_smooth(g_smooth_on && g_wide_on ? n : 0);
}

/* ==== the About box ====================================================================================== */
static NSString *const g_license =
    @"MIT License\n\n"
    @"Copyright (c) 2026 Onur BUYUKCAGLAR\n\n"
    @"Permission is hereby granted, free of charge, to any person obtaining a copy of this "
    @"software and associated documentation files (the \"Software\"), to deal in the Software "
    @"without restriction, including without limitation the rights to use, copy, modify, merge, "
    @"publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons "
    @"to whom the Software is furnished to do so, subject to the following conditions:\n\n"
    @"The above copyright notice and this permission notice shall be included in all copies or "
    @"substantial portions of the Software.\n\n"
    @"THE SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, "
    @"INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR "
    @"PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE "
    @"FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR "
    @"OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER "
    @"DEALINGS IN THE SOFTWARE.\n\n"
    @"The licence covers this port's own code (" APP_CAPTION @"). Syndicate, Syndicate: American "
    @"Revolt and Syndicate Plus, their programs, sound drivers and data belong to their owners; they are "
    @"not part of this software, which needs a copy of the original game to run.";

/* the About panel ends its modal run however it is closed: OK, Return, Esc or the close button */
@interface AboutPanel : NSPanel
@end
@implementation AboutPanel
- (void)cancelOperation:(id)sender
{
    (void)sender;
    [NSApp stopModal];
}
- (void)close
{
    [NSApp stopModal];
    [super close];
}
@end

static NSTextField *label(NSString *s, NSRect r)
{
    NSTextField *t = [NSTextField labelWithString:s];
    t.frame = r;
    return t;
}

/* the same content and layout as the Windows About box: the icon, the author, the link, the licence and OK */
static void about(void)
{
    NSRect fr = NSMakeRect(0, 0, 460, 360);
    NSPanel *w = [[AboutPanel alloc] initWithContentRect:fr
                                            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
    NSView *c = w.contentView;
    NSImageView *icon = [NSImageView imageViewWithImage:NSApp.applicationIconImage];
    NSTextView *link = [[NSTextView alloc] initWithFrame:NSMakeRect(78, 274, 360, 18)];
    NSScrollView *sv = [[NSScrollView alloc] initWithFrame:NSMakeRect(20, 56, 420, 176)];
    NSTextView *lic;
    NSButton *ok = [NSButton buttonWithTitle:@"OK" target:NSApp action:@selector(stopModal)];
    NSDictionary *la = @{
        NSLinkAttributeName : [NSURL URLWithString:ABOUT_URL],
        NSFontAttributeName : [NSFont systemFontOfSize:NSFont.systemFontSize]
    };

    w.title = @"About " APP_CAPTION @" v" @SYN_VERSION;
    icon.frame = NSMakeRect(20, 276, 48, 48);
    icon.imageScaling = NSImageScaleProportionallyUpOrDown;
    [c addSubview:icon];
    [c addSubview:label(@"64bit version by Onur BUYUKCAGLAR", NSMakeRect(80, 312, 360, 18))];
    [c addSubview:label(@"with Anthropic Claude AI assistance", NSMakeRect(80, 294, 360, 18))];
    /* the link: a text view opens it in the browser and shows the pointing hand over it */
    link.editable = NO;
    link.selectable = YES;
    link.drawsBackground = NO;
    link.textContainerInset = NSZeroSize;
    link.textContainer.lineFragmentPadding = 2;
    [link.textStorage setAttributedString:[[NSAttributedString alloc] initWithString:ABOUT_URL attributes:la]];
    [c addSubview:link];
    [c addSubview:label(@"Licenses:", NSMakeRect(20, 238, 420, 18))];
    sv.hasVerticalScroller = YES;
    sv.borderType = NSBezelBorder;
    lic = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, sv.contentSize.width, sv.contentSize.height)];
    lic.editable = NO;
    lic.selectable = YES;
    lic.verticallyResizable = YES;
    lic.autoresizingMask = NSViewWidthSizable;
    lic.textContainer.widthTracksTextView = YES;
    lic.textContainerInset = NSMakeSize(4, 4);
    lic.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
    lic.string = g_license;
    lic.textColor = NSColor.textColor;
    lic.backgroundColor = NSColor.textBackgroundColor;
    sv.documentView = lic;
    [c addSubview:sv];
    ok.frame = NSMakeRect(350, 14, 90, 30);
    ok.keyEquivalent = @"\r";
    [c addSubview:ok];

    g_modal++;
    update_pause();
    [w center];
    [w makeFirstResponder:ok];
#ifdef SYN_DEVTEST
    devtest_about(w);
#endif
    [NSApp runModalForWindow:w];
    [w orderOut:nil];
    g_modal--;
    update_pause();
    [g_window makeKeyAndOrderFront:nil];
}

/* ==== the app ============================================================================================ */
@interface AppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate, NSMenuItemValidation>
@property(nonatomic) BOOL startFull;
@end

@implementation AppDelegate

- (void)about:(id)sender
{
    (void)sender;
    about();
}

- (void)toggleFull:(id)sender
{
    (void)sender;
    [g_window toggleFullScreen:nil];
}

- (void)toggleCrt:(id)sender
{
    (void)sender;
    g_crt_on = !g_crt_on;
    ini_set("video", "crt", g_crt_on ? "1" : "0");
    [g_view showFrame];
}

- (void)toggleWide:(id)sender
{
    (void)sender;
    g_wide_on = !g_wide_on;
    apply_wide();
    apply_smooth();
    ini_set("video", "widescreen", g_wide_on ? "1" : "0");
    [g_view showFrame];
}

- (void)toggleSmooth:(id)sender
{
    (void)sender;
    g_smooth_on = !g_smooth_on;
    apply_smooth();
    ini_set("video", "smooth", g_smooth_on ? "1" : "0");
    [g_view showFrame];
}

- (void)toggleCapture:(id)sender
{
    (void)sender;
    set_click_capture(!g_click_cap);
}

- (void)zoomIn:(id)sender
{
    (void)sender;
    set_zoom(g_zoom + 1);
}

- (void)zoomOut:(id)sender
{
    (void)sender;
    set_zoom(g_zoom - 1);
}

- (void)zoomReset:(id)sender
{
    (void)sender;
    set_zoom(0);
}

- (void)toggleHd:(id)sender
{
    (void)sender;
    g_hd_on = !g_hd_on;
    movies_set_enabled(g_hd_on);
    ini_set("video", "hdmovies", g_hd_on ? "1" : "0");
    [g_view showFrame];
}

- (BOOL)validateMenuItem:(NSMenuItem *)item
{
    if (item.action == @selector(toggleFull:)) item.state = g_full ? NSControlStateValueOn : NSControlStateValueOff;
    if (item.action == @selector(toggleCrt:)) item.state = g_crt_on ? NSControlStateValueOn : NSControlStateValueOff;
    if (item.action == @selector(toggleWide:)) item.state = g_wide_on ? NSControlStateValueOn : NSControlStateValueOff;
    if (item.action == @selector(toggleHd:)) item.state = g_hd_on ? NSControlStateValueOn : NSControlStateValueOff;
    if (item.action == @selector(toggleCapture:)) {
        item.state = g_click_cap ? NSControlStateValueOn : NSControlStateValueOff;
        return !g_full && g_game_mouse; /* full screen keeps the pointer on the picture anyway */
    }
    if (item.action == @selector(zoomIn:) || item.action == @selector(zoomOut:) || item.action == @selector(zoomReset:))
        return g_wide_on;
    if (item.action == @selector(toggleSmooth:)) {
        item.state = g_smooth_on ? NSControlStateValueOn : NSControlStateValueOff;
        return g_wide_on; /* only with the widescreen mission view */
    }
    return YES;
}

/* ---- the window's state ---- */
- (void)windowWillEnterFullScreen:(NSNotification *)n
{
    g_fs_transition = 1;
    set_click_capture(0); /* full screen keeps the pointer on the picture anyway; in the window a click captures it */
    update_capture();
}

- (void)windowDidEnterFullScreen:(NSNotification *)n
{
    g_full = 1;
    g_fs_transition = 0;
    update_capture();
}

- (void)windowWillExitFullScreen:(NSNotification *)n
{
    g_fs_transition = 1;
    update_capture();
}

- (void)windowDidExitFullScreen:(NSNotification *)n
{
    g_full = 0;
    g_fs_transition = 0;
    update_capture();
}

- (void)windowDidFailToEnterFullScreen:(NSWindow *)w
{
    g_fs_transition = 0;
    update_capture();
}

- (void)windowDidFailToExitFullScreen:(NSWindow *)w
{
    g_fs_transition = 0;
    update_capture();
}

- (void)windowDidMiniaturize:(NSNotification *)n
{
    g_minimized = 1;
    update_pause();
}

- (void)windowDidDeminiaturize:(NSNotification *)n
{
    g_minimized = 0;
    update_pause();
}

- (void)windowDidBecomeKey:(NSNotification *)n
{
    update_capture();
}

- (void)windowDidResignKey:(NSNotification *)n
{
    release_all();
    set_click_capture(0); /* until the next click in the picture */
    update_capture();
}

- (void)applicationDidBecomeActive:(NSNotification *)n
{
    update_capture();
}

- (void)applicationDidResignActive:(NSNotification *)n
{
    release_all();
    set_click_capture(0);
    update_capture();
}

- (void)menuBegan:(NSNotification *)n
{
    g_in_menu = 1;
    release_all();
    update_capture();
}

- (void)menuEnded:(NSNotification *)n
{
    g_in_menu = 0;
    update_capture();
}

- (BOOL)windowShouldClose:(NSWindow *)w
{
    [NSApp terminate:nil];
    return NO;
}

/* ---- quitting: the game thread gets three seconds to end ---- */
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)app
{
    atomic_store(&g_quit, 1);
    g_modal = 0;
    g_minimized = 0;
    rt_set_paused(0);
    g_click_cap = 0;
    if (g_captured) {
        CGAssociateMouseAndMouseCursorPosition(true);
        [NSCursor unhide];
        g_captured = 0;
    }
    if (!g_game_started || atomic_load(&g_game_done)) return NSTerminateNow;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      int i;
      for (i = 0; i < 300 && !atomic_load(&g_game_done); i++) usleep(10000);
      dispatch_async(dispatch_get_main_queue(), ^{
        [NSApp replyToApplicationShouldTerminate:YES];
      });
    });
    return NSTerminateLater;
}

- (void)applicationWillTerminate:(NSNotification *)n
{
    audio_stop();
    mmovie_shutdown();
    if (g_logfile != NULL) fflush(g_logfile);
}
@end

/* ==== the menus ========================================================================================== */
static NSMenuItem *item(NSString *title, SEL action, NSString *key, NSEventModifierFlags mods, id target)
{
    NSMenuItem *i = [[NSMenuItem alloc] initWithTitle:title action:action keyEquivalent:key];
    i.keyEquivalentModifierMask = mods;
    i.target = target;
    return i;
}

static void build_menus(AppDelegate *d)
{
    NSMenu *bar = [[NSMenu alloc] init], *app = [[NSMenu alloc] initWithTitle:APP_NAME];
    NSMenu *view = [[NSMenu alloc] initWithTitle:@"View"], *win = [[NSMenu alloc] initWithTitle:@"Window"];
    NSMenuItem *m;
    const NSEventModifierFlags cmd = NSEventModifierFlagCommand;

    [app addItem:item(@"About " APP_NAME, @selector(about:), @"", 0, d)];
    [app addItem:[NSMenuItem separatorItem]];
    [app addItem:item(@"Hide " APP_NAME, @selector(hide:), @"h", cmd, NSApp)];
    [app addItem:item(@"Hide Others", @selector(hideOtherApplications:), @"h", cmd | NSEventModifierFlagOption, NSApp)];
    [app addItem:item(@"Show All", @selector(unhideAllApplications:), @"", 0, NSApp)];
    [app addItem:[NSMenuItem separatorItem]];
    [app addItem:item(@"Quit " APP_NAME, @selector(terminate:), @"q", cmd, NSApp)];
    m = [[NSMenuItem alloc] init];
    m.submenu = app;
    [bar addItem:m];

    [view addItem:item(@"Full Screen", @selector(toggleFull:), @"f", cmd | NSEventModifierFlagControl, d)];
    [view addItem:item(@"CRT Scanlines", @selector(toggleCrt:), @"s", cmd | NSEventModifierFlagShift, d)];
    [view addItem:item(@"Widescreen Missions", @selector(toggleWide:), @"w", cmd | NSEventModifierFlagShift, d)];
    [view addItem:item(@"Smooth Motion", @selector(toggleSmooth:), @"i", cmd | NSEventModifierFlagShift, d)];
    if (g_movie_dir[0]) /* only with a Movies folder */
        [view addItem:item(@"HD Cutscenes", @selector(toggleHd:), @"h", cmd | NSEventModifierFlagShift, d)];
    [view addItem:[NSMenuItem separatorItem]];
    [view addItem:item(@"Zoom In", @selector(zoomIn:), @"+", cmd, d)];
    [view addItem:item(@"Zoom Out", @selector(zoomOut:), @"-", cmd, d)];
    [view addItem:item(@"Actual Size", @selector(zoomReset:), @"0", cmd, d)];
    [view addItem:[NSMenuItem separatorItem]];
    [view addItem:item(@"Capture Mouse", @selector(toggleCapture:), @"m", cmd | NSEventModifierFlagShift, d)];
    m = [[NSMenuItem alloc] init];
    m.submenu = view;
    [bar addItem:m];

    [win addItem:item(@"Minimize", @selector(performMiniaturize:), @"m", cmd, nil)];
    [win addItem:item(@"Zoom", @selector(performZoom:), @"", 0, nil)];
    m = [[NSMenuItem alloc] init];
    m.submenu = win;
    [bar addItem:m];
    NSApp.windowsMenu = win;
    NSApp.mainMenu = bar;
}

/* ==== where the program reads and writes ================================================================= */
/* the folder that holds Syndicate64.app (or the program itself, when it runs outside a bundle) */
static NSString *app_dir(void)
{
    NSString *b = NSBundle.mainBundle.bundlePath;
    if ([b.pathExtension caseInsensitiveCompare:@"app"] == NSOrderedSame) return b.stringByDeletingLastPathComponent;
    return NSBundle.mainBundle.executablePath.stringByDeletingLastPathComponent;
}

/* the folder exists (made if need be) and a file can be created in it */
static int writable_dir(NSString *dir)
{
    char probe[PATH_MAX];
    int fd;
    [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
    snprintf(probe, sizeof probe, "%s/.syndicate64-%d.tmp", dir.fileSystemRepresentation, (int)getpid());
    fd = open(probe, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) return 0;
    close(fd);
    unlink(probe);
    return 1;
}

static NSString *local_dir(void)
{
    NSString *base = NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES).firstObject;
    NSString *d = [base ?: NSHomeDirectory() stringByAppendingPathComponent:APP_NAME];
    [NSFileManager.defaultManager createDirectoryAtPath:d withIntermediateDirectories:YES attributes:nil error:nil];
    return d;
}

/* the saved games and every other file the game writes: Save next to the app, else Application Support */
static NSString *save_dir(void)
{
    NSString *d = [app_dir() stringByAppendingPathComponent:@"Save"];
    return writable_dir(d) ? d : local_dir();
}

/* the settings: Syndicate64.ini next to the app, else in Application Support */
static NSString *settings_file(void)
{
    NSString *d = app_dir();
    if (!writable_dir(d)) d = local_dir();
    return [d stringByAppendingPathComponent:APP_NAME @".ini"];
}

/* ==== finding the game =================================================================================== */
static int has_game(NSString *dir)
{
    char out[300];
    return dir.length > 0 && host_find_name(dir.fileSystemRepresentation, "SYND.EXE", out, sizeof out);
}

static NSString *pick_folder(void)
{
    NSOpenPanel *p = [NSOpenPanel openPanel];
    NSString *r = nil;
    p.canChooseDirectories = YES;
    p.canChooseFiles = NO;
    p.allowsMultipleSelection = NO;
    p.message = @"Choose the Syndicate Plus folder (the one with SYND.EXE)";
    p.prompt = @"Choose";
    if ([p runModal] == NSModalResponseOK) r = p.URL.path;
    return r;
}

static NSString *find_game(void)
{
    NSString *here = app_dir(), *dir;
    char saved[PATH_MAX];
    int up;
    /* next to the app */
    if (has_game(here)) return here;
    dir = [here stringByAppendingPathComponent:@"SYNDPLUS"];
    if (has_game(dir)) return dir;
    /* a source checkout: _references/dos in the app's folder or above it */
    dir = here;
    for (up = 0; up < 5; up++) {
        NSString *probe = [dir stringByAppendingPathComponent:@"_references/dos"];
        if (has_game(probe)) return probe;
        if ([dir isEqualToString:@"/"]) break;
        dir = dir.stringByDeletingLastPathComponent;
    }
    /* the folder chosen before */
    if (ini_get("game", "folder", saved, sizeof saved) && has_game(@(saved))) return @(saved);
    /* ask */
    for (;;) {
        NSAlert *a;
        dir = pick_folder();
        if (dir == nil) return nil;
        if (has_game(dir)) break;
        a = [[NSAlert alloc] init];
        a.messageText = APP_CAPTION;
        a.informativeText = @"That folder does not hold the original Syndicate Plus (SYND.EXE was not found in it). "
                            @"Choose the folder the game was installed to.";
        a.alertStyle = NSAlertStyleWarning;
        [a addButtonWithTitle:@"OK"];
        [a addButtonWithTitle:@"Cancel"];
        if ([a runModal] != NSAlertFirstButtonReturn) return nil;
    }
    ini_set("game", "folder", dir.fileSystemRepresentation);
    return dir;
}

/* the game files built into the app (Contents/Resources/syndgame.pak of a private build), mapped into memory
 * once; NULL when the app has none */
const uint8_t *host_game_pack(size_t *size)
{
    static const uint8_t *pack;
    static size_t pack_size;
    static int tried;
    if (!tried) {
        NSString *p = [NSBundle.mainBundle pathForResource:@"syndgame" ofType:@"pak"];
        int fd = p != nil ? open(p.fileSystemRepresentation, O_RDONLY) : -1;
        struct stat st;
        tried = 1;
        if (fd >= 0) {
            if (fstat(fd, &st) == 0 && st.st_size > 0) {
                void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
                if (m != MAP_FAILED) {
                    pack = (const uint8_t *)m;
                    pack_size = (size_t)st.st_size;
                }
            }
            close(fd);
        }
    }
    *size = pack_size;
    return pack;
}

/* ==== start ============================================================================================== */
static NSString *g_arg_game_dir, *g_arg_user_dir, *g_arg_movie_dir;

/* the high-resolution movies: the folder Movies next to the app, unless --movie-dir names another */
static void find_movies(void)
{
    NSString *d = g_arg_movie_dir ?: [app_dir() stringByAppendingPathComponent:@"Movies"];
    BOOL isdir = NO;
    if ([NSFileManager.defaultManager fileExistsAtPath:d isDirectory:&isdir] && isdir)
        snprintf(g_movie_dir, sizeof g_movie_dir, "%s", d.fileSystemRepresentation);
}

static void start_game_thread(void)
{
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 16u << 20); /* as on Windows: the core's guest calls nest deeply */
    pthread_attr_set_qos_class_np(&at, QOS_CLASS_USER_INTERACTIVE, 0);
    if (pthread_create(&g_game_thread, &at, game_thread, NULL) == 0) g_game_started = 1;
    pthread_attr_destroy(&at);
}

/* applicationDidFinishLaunching: the settings, the game files, the window, the sound and the game thread */
@implementation AppDelegate (Start)
- (void)applicationDidFinishLaunching:(NSNotification *)n
{
    NSString *game = g_arg_game_dir, *user = g_arg_user_dir;
    NSRect vis = NSScreen.mainScreen.visibleFrame;
    char v[16];
    size_t pack_size;
    int scale;
    (void)n;
    snprintf(g_ini, sizeof g_ini, "%s", settings_file().fileSystemRepresentation);
    [NSApp activateIgnoringOtherApps:YES];
    if (game != nil || host_game_pack(&pack_size) == NULL) { /* else: the built-in files */
        if (game == nil && (game = find_game()) == nil) {
            [NSApp terminate:nil];
            return;
        }
        if (!has_game(game)) {
            alert(@"SYND.EXE was not found in the game folder.", NSAlertStyleCritical);
            [NSApp terminate:nil];
            return;
        }
    }
    if (user == nil) user = save_dir();
    g_crt_on = ini_get("video", "crt", v, sizeof v) && atoi(v) != 0;
    g_wide_on = !ini_get("video", "widescreen", v, sizeof v) || atoi(v) != 0;
    g_smooth_on = ini_get("video", "smooth", v, sizeof v) && atoi(v) != 0;
    g_zoom = ini_get("video", "zoom", v, sizeof v) ? clampi(atoi(v), -8 * ZOOM_STEPS, ZOOM_MAX) : 0; /* limited
                                                                    * further once the view's size is known */
    if (g_movie_dir[0]) {
        g_opt.movie_dir = g_movie_dir;
        g_hd_on = !ini_get("video", "hdmovies", v, sizeof v) || atoi(v) != 0;
        movies_set_enabled(g_hd_on);
        mmovie_set_notify(movie_notify);
    }
    [NSFileManager.defaultManager createDirectoryAtPath:user withIntermediateDirectories:YES attributes:nil error:nil];
    snprintf(g_game_dir, sizeof g_game_dir, "%s", game != nil ? game.fileSystemRepresentation : "");
    snprintf(g_user_dir, sizeof g_user_dir, "%s", user.fileSystemRepresentation);
    g_opt.game_dir = g_game_dir;
    g_opt.user_dir = g_user_dir;
    if (g_opt.verbose == 0) g_opt.verbose = g_logfile != NULL ? 1 : 0;
    if (g_opt.verbose) {
        char line[PATH_MAX * 2];
        snprintf(line, sizeof line, "game folder: %s", g_game_dir[0] ? g_game_dir : "(built in)");
        host_log(line);
        snprintf(line, sizeof line, "user folder: %s", g_user_dir);
        host_log(line);
        snprintf(line, sizeof line, "settings: %s", g_ini);
        host_log(line);
        snprintf(line, sizeof line, "movies: %s", g_movie_dir[0] ? g_movie_dir : "(none)");
        host_log(line);
    }

    /* the largest whole multiple of 320x240 that fits 85% of the screen (in points) */
    for (scale = 6; scale > 1; scale--)
        if (320 * scale <= vis.size.width * 85 / 100 && 240 * scale <= vis.size.height * 85 / 100) break;
    g_window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 320 * scale, 240 * scale)
                                           styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                     NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                             backing:NSBackingStoreBuffered
                                               defer:NO];
    g_window.title = APP_CAPTION;
    g_window.contentMinSize = NSMakeSize(320, 240);
    g_window.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
    g_window.acceptsMouseMovedEvents = YES; /* the moves go to the view (first responder), once each */
    g_window.delegate = self;
    g_window.backgroundColor = NSColor.blackColor;
    g_view = [[SynView alloc] initWithFrame:NSMakeRect(0, 0, 320 * scale, 240 * scale)];
    g_window.contentView = g_view;
    [g_window makeFirstResponder:g_view];
    apply_wide();
    apply_smooth();
    [g_window center];
    [g_window makeKeyAndOrderFront:nil];
    [g_view performSelector:@selector(idleHide) withObject:nil afterDelay:2.0]; /* the launcher has no pointer */
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(menuBegan:)
                                               name:NSMenuDidBeginTrackingNotification object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(menuEnded:)
                                               name:NSMenuDidEndTrackingNotification object:nil];
    if (self.startFull) [g_window toggleFullScreen:nil];

    audio_start();
    start_game_thread();
#ifdef SYN_DEVTEST
    devtest_start(g_window, g_view);
#endif
}
@end

int main(int argc, char **argv)
{
    @autoreleasepool {
        static char start[512];
        int i;
        AppDelegate *d;
        memset(&g_opt, 0, sizeof g_opt);
        NSApplication *app = [NSApplication sharedApplication];
        d = [[AppDelegate alloc] init];
        for (i = 1; i < argc; i++) {
            const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : "";
            if (!strcmp(a, "--game-dir")) {
                g_arg_game_dir = @(v);
                i++;
            } else if (!strcmp(a, "--user-dir")) {
                g_arg_user_dir = @(v);
                i++;
            } else if (!strcmp(a, "--movie-dir")) {
                g_arg_movie_dir = @(v);
                i++;
            } else if (!strcmp(a, "--start")) {
                char *c;
                snprintf(start, sizeof start, "%s", v);
                for (c = start; *c && *c != ' '; c++) /* the program's path; its arguments stay as given */
                    if (*c == '/') *c = '\\';
                g_opt.start = start;
                i++;
            } else if (!strcmp(a, "--log")) {
                g_logfile = fopen(v, "w");
                i++;
            } else if (!strcmp(a, "--verbose")) {
                g_opt.verbose = atoi(v);
                i++;
            } else if (!strcmp(a, "--fullscreen")) {
                d.startFull = YES;
            }
            /* anything else (the -psn_ argument old Finders add, Xcode's -NSDocumentRevisionsDebugMode) is not ours */
        }
        app.activationPolicy = NSApplicationActivationPolicyRegular;
        /* our View menu has its own "Full Screen" item: AppKit is not to add "Enter Full Screen" too */
        [NSUserDefaults.standardUserDefaults setBool:NO forKey:@"NSFullScreenMenuItemEverywhere"];
        NSWindow.allowsAutomaticWindowTabbing = NO;
        app.delegate = d;
        find_movies();
        build_menus(d);
        [app run];
    }
    return 0;
}
