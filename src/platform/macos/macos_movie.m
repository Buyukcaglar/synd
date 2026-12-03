/* macos_movie.m - decodes the frames of a movie file with AVFoundation (see macos_movie.h); the counterpart of
 * platform/win32/win32_movie.c, and it works the same way.
 *
 * One thread owns the reader.  The game thread says which picture it wants (mmovie_want); the thread decodes
 * forward to it (or seeks when it lies behind or far ahead), publishes it and then decodes the one after it
 * ahead of time, since the game mostly asks for the next frame next.  An AVAssetReader cannot seek: a seek is a
 * new reader whose time range starts there (it begins at the key frame before; the frames up to the wanted one
 * are read and dropped).  The frames come as 32-bit BGRA, which in memory is 0xAARRGGBB: the alpha byte is
 * ignored by everything that reads them. */
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "macos_movie.h"

#include "../../rt/host.h"

#define PATH_LEN 1100

typedef struct Frame {
    uint32_t *pix;
    size_t cap;
    int w, h, valid;
    double ts, dur; /* seconds */
} Frame;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER; /* the wanted picture and the published frame */
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static pthread_t g_thread;
static int g_thread_started, g_quit;
static void (*g_notify)(void);

static char g_want_path[PATH_LEN];
static int g_want_frame, g_want_frames;
static unsigned g_want_serial;

static Frame g_shown; /* published: read under the lock */
static char g_shown_path[PATH_LEN];
static unsigned g_shown_serial; /* changes with every published frame */
static double g_shown_total;    /* the length of the movie the published frame is of */
static char g_fail_path[PATH_LEN]; /* the movie that could not be opened last */

/* the thread's own */
static AVURLAsset *g_asset;
static AVAssetTrack *g_track;
static AVAssetReader *g_reader;
static AVAssetReaderTrackOutput *g_output;
static char g_open_path[PATH_LEN];
static int g_open_failed;
static double g_duration, g_frame_dur, g_pos; /* g_pos: the end of the sample read last */
static int g_eos;
static Frame g_next, g_spare;

static void mlog(const char *fmt, ...)
{
    char buf[1400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    host_log(buf);
}

static void stop_reader(void)
{
    if (g_reader != nil && g_reader.status == AVAssetReaderStatusReading) [g_reader cancelReading];
    g_reader = nil;
    g_output = nil;
}

static void close_movie(void)
{
    stop_reader();
    g_track = nil;
    g_asset = nil;
    g_next.valid = 0;
    g_pos = 0;
    g_eos = 0;
}

/* a reader from `t` seconds to the end */
static int start_reader(double t)
{
    NSError *err = nil;
    NSDictionary *settings = @{(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA)};
    stop_reader();
    g_reader = [AVAssetReader assetReaderWithAsset:g_asset error:&err];
    if (g_reader == nil) {
        mlog("movie: no reader for %s (%s)", g_open_path, err != nil ? err.localizedDescription.UTF8String : "?");
        return 0;
    }
    if (t > 0) g_reader.timeRange = CMTimeRangeMake(CMTimeMakeWithSeconds(t, 600000), kCMTimePositiveInfinity);
    g_output = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:g_track outputSettings:settings];
    g_output.alwaysCopiesSampleData = NO;
    if (![g_reader canAddOutput:g_output]) {
        mlog("movie: %s cannot be decoded here: the codec or the picture size is not supported", g_open_path);
        stop_reader();
        return 0;
    }
    [g_reader addOutput:g_output];
    if (![g_reader startReading]) {
        mlog("movie: %s cannot be decoded here (%s)", g_open_path,
             g_reader.error != nil ? g_reader.error.localizedDescription.UTF8String : "?");
        stop_reader();
        return 0;
    }
    return 1;
}

static int open_movie(const char *path)
{
    NSURL *url = [NSURL fileURLWithPath:@(path)];
    NSArray<AVAssetTrack *> *tracks;
    CGSize size;
    close_movie();
    snprintf(g_open_path, sizeof g_open_path, "%s", path);
    g_open_failed = 1;
    if (url == nil) return 0;
    g_asset = [AVURLAsset URLAssetWithURL:url options:@{AVURLAssetPreferPreciseDurationAndTimingKey : @YES}];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    tracks = [g_asset tracksWithMediaType:AVMediaTypeVideo]; /* the asynchronous loading is macOS 12 */
#pragma clang diagnostic pop
    if (tracks.count == 0) {
        mlog("movie: cannot open %s (no video in it)", path);
        close_movie();
        return 0;
    }
    g_track = tracks[0];
    size = g_track.naturalSize;
    if (size.width <= 0 || size.height <= 0 || size.width > 8192 || size.height > 8192) {
        mlog("movie: %s has an unsupported picture size", path);
        close_movie();
        return 0;
    }
    g_duration = CMTimeGetSeconds(g_asset.duration);
    if (!(g_duration > 0)) {
        mlog("movie: %s has no length", path);
        close_movie();
        return 0;
    }
    g_frame_dur = g_track.nominalFrameRate > 0 ? 1.0 / g_track.nominalFrameRate : 0.04; /* 25 a second */
    if (!start_reader(0)) {
        close_movie();
        return 0;
    }
    g_open_failed = 0;
    mlog("movie: %s opened, %dx%d, %.2f s", path, (int)size.width, (int)size.height, g_duration);
    return 1;
}

/* the next sample into `f`; 0 at the end of the file or on an error */
static int read_frame(Frame *f)
{
    for (;;) {
        CMSampleBufferRef sample;
        CVImageBufferRef img;
        CMTime pts, dur;
        int w, h, y, ok = 0;
        size_t need;
        if (g_output == nil) {
            g_eos = 1;
            return 0;
        }
        sample = [g_output copyNextSampleBuffer];
        if (sample == NULL) {
            if (g_reader.status == AVAssetReaderStatusFailed)
                mlog("movie: decoding failed (%s)",
                     g_reader.error != nil ? g_reader.error.localizedDescription.UTF8String : "?");
            g_eos = 1;
            return 0;
        }
        img = CMSampleBufferGetImageBuffer(sample);
        if (img == NULL) { /* a sample without a picture */
            CFRelease(sample);
            continue;
        }
        pts = CMSampleBufferGetPresentationTimeStamp(sample);
        dur = CMSampleBufferGetDuration(sample);
        w = (int)CVPixelBufferGetWidth(img);
        h = (int)CVPixelBufferGetHeight(img);
        need = (size_t)w * (size_t)h;
        if (w > 0 && h > 0 && need > f->cap) {
            uint32_t *p = (uint32_t *)realloc(f->pix, need * sizeof *p);
            if (p != NULL) {
                f->pix = p;
                f->cap = need;
            }
        }
        if (w > 0 && h > 0 && need <= f->cap &&
            CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
            const uint8_t *base = (const uint8_t *)CVPixelBufferGetBaseAddress(img);
            size_t pitch = CVPixelBufferGetBytesPerRow(img);
            if (base != NULL && pitch >= (size_t)w * 4u) {
                for (y = 0; y < h; y++) memcpy(f->pix + (size_t)y * (size_t)w, base + (size_t)y * pitch, (size_t)w * 4u);
                ok = 1;
            }
            CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
        }
        CFRelease(sample);
        if (!ok) {
            g_eos = 1;
            return 0;
        }
        f->w = w;
        f->h = h;
        f->ts = CMTIME_IS_NUMERIC(pts) ? CMTimeGetSeconds(pts) : g_pos;
        f->dur = CMTIME_IS_NUMERIC(dur) && CMTimeGetSeconds(dur) > 0 ? CMTimeGetSeconds(dur) : g_frame_dur;
        f->valid = 1;
        g_pos = f->ts + f->dur;
        return 1;
    }
}

static void seek_to(double t)
{
    g_next.valid = 0;
    g_eos = 0;
    g_pos = t;
    if (!start_reader(t)) g_eos = 1;
}

static int holds(const Frame *f, double t)
{
    return f->valid && f->ts <= t && t < f->ts + f->dur;
}

static void publish(Frame *f, const char *path)
{
    Frame old;
    pthread_mutex_lock(&g_lock);
    old = g_shown;
    g_shown = *f;
    g_shown_total = g_duration;
    snprintf(g_shown_path, sizeof g_shown_path, "%s", path);
    g_shown_serial++;
    pthread_mutex_unlock(&g_lock);
    *f = old;
    f->valid = 0;
    if (g_notify != NULL) g_notify();
}

static void *movie_thread(void *unused)
{
    unsigned seen = 0;
    (void)unused;
    for (;;) {
        @autoreleasepool {
            char path[PATH_LEN];
            int frame, frames, shown_ok;
            double t;
            pthread_mutex_lock(&g_lock);
            /* nothing new is wanted: wait, unless the frame after the shown one is still to be read ahead */
            while (!g_quit && g_want_serial == seen && (g_reader == nil || g_next.valid || g_eos || g_want_path[0] == 0))
                pthread_cond_wait(&g_cv, &g_lock);
            if (g_quit) {
                pthread_mutex_unlock(&g_lock);
                break;
            }
            seen = g_want_serial;
            memcpy(path, g_want_path, sizeof path);
            frame = g_want_frame;
            frames = g_want_frames;
            shown_ok = strcmp(g_shown_path, path) == 0;
            pthread_mutex_unlock(&g_lock);
            if (path[0] == 0 || frames <= 0) continue;
            if (strcmp(path, g_open_path) != 0 || (g_asset == nil && !g_open_failed)) {
                if (!open_movie(path)) {
                    pthread_mutex_lock(&g_lock);
                    memcpy(g_fail_path, path, sizeof path);
                    pthread_mutex_unlock(&g_lock);
                    continue;
                }
            }
            if (g_asset == nil) continue;
            t = ((double)frame + 0.5) * g_duration / (double)frames;
            if (t >= g_duration) t = g_duration - 1e-6;
            if (!(shown_ok && holds(&g_shown, t))) { /* only this thread writes g_shown: reading it here is safe */
                if (holds(&g_next, t)) {
                    publish(&g_next, path);
                } else {
                    Frame *f = &g_spare;
                    double start = g_next.valid ? g_next.ts : g_pos;
                    int got = 0;
                    if (t < start || t > start + 2.0 || g_eos) seek_to(t);
                    if (g_next.valid && g_next.ts + g_next.dur <= t) g_next.valid = 0;
                    while (read_frame(f)) {
                        got = 1;
                        if (f->ts + f->dur > t) break;
                    }
                    if (got) publish(f, path); /* at the end of the file: its last frame */
                }
            }
            if (!g_next.valid && !g_eos) read_frame(&g_next);
        }
    }
    close_movie();
    return NULL;
}

void mmovie_set_notify(void (*fn)(void))
{
    g_notify = fn;
}

void mmovie_want(const char *path_utf8, int frame, int frames)
{
    char path[PATH_LEN];
    snprintf(path, sizeof path, "%s", path_utf8 != NULL ? path_utf8 : "");
    pthread_mutex_lock(&g_lock);
    if (strcmp(path, g_want_path) != 0 || frame != g_want_frame || frames != g_want_frames) {
        memcpy(g_want_path, path, sizeof path);
        g_want_frame = frame;
        g_want_frames = frames;
        g_want_serial++;
        if (!g_thread_started && path[0] != 0) {
            pthread_attr_t at;
            pthread_attr_init(&at);
            pthread_attr_set_qos_class_np(&at, QOS_CLASS_USER_INITIATED, 0);
            if (pthread_create(&g_thread, &at, movie_thread, NULL) == 0) g_thread_started = 1;
            pthread_attr_destroy(&at);
        }
        pthread_cond_broadcast(&g_cv);
    }
    pthread_mutex_unlock(&g_lock);
}

/* under the lock: the published frame is of this movie and is the wanted picture or one right beside it.  An
 * older one (the decoder is still opening the file or catching up, or the movie is played again) is not shown:
 * the game's own picture is the right one then. */
static int fresh(const char *path)
{
    double t, slack;
    if (!g_shown.valid || strcmp(path, g_shown_path) != 0) return 0;
    if (strcmp(path, g_want_path) != 0 || g_want_frames <= 0) return 1;
    t = ((double)g_want_frame + 0.5) * g_shown_total / (double)g_want_frames;
    if (t >= g_shown_total) t = g_shown_total - 1e-6;
    slack = 3 * g_shown.dur;
    return g_shown.ts - slack <= t && t < g_shown.ts + g_shown.dur + slack;
}

void mmovie_wait(const char *path_utf8, int ms)
{
    struct timespec t0, now;
    if (path_utf8 == NULL) return;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        int done;
        pthread_mutex_lock(&g_lock);
        done = !g_thread_started || g_quit || fresh(path_utf8) || strcmp(path_utf8, g_fail_path) == 0;
        pthread_mutex_unlock(&g_lock);
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (done || (now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000 >= ms) return;
        usleep(2000);
    }
}

int mmovie_lock(const char *path_utf8, const uint32_t **pix, int *w, int *h, unsigned *serial)
{
    pthread_mutex_lock(&g_lock);
    if (!fresh(path_utf8)) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    *pix = g_shown.pix;
    *w = g_shown.w;
    *h = g_shown.h;
    *serial = g_shown_serial;
    return 1;
}

void mmovie_unlock(void)
{
    pthread_mutex_unlock(&g_lock);
}

void mmovie_shutdown(void)
{
    pthread_mutex_lock(&g_lock);
    g_quit = 1;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_lock);
    if (g_thread_started) {
        pthread_join(g_thread, NULL);
        g_thread_started = 0;
    }
}
