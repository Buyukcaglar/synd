/* win32_movie.c - decodes the frames of a movie file with Media Foundation (see win32_movie.h).
 *
 * One thread owns the reader.  The game thread says which picture it wants (wmovie_want); the thread decodes
 * forward to it (or seeks when it lies behind or far ahead), publishes it and then decodes the one after it
 * ahead of time, since the game mostly asks for the next frame next.  Media Foundation is loaded at the first
 * use, so the program starts on a Windows without it (the N editions): there is then no movie. */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "win32_movie.h"

#include "../../rt/host.h"

typedef struct Frame {
    uint32_t *pix;
    size_t cap;
    int w, h, valid;
    LONGLONG ts, dur; /* 100 ns units */
} Frame;

static SRWLOCK g_lock = SRWLOCK_INIT; /* the wanted picture and the published frame */
static CONDITION_VARIABLE g_cv = CONDITION_VARIABLE_INIT;
static HANDLE g_thread;
static int g_quit;
static void (*g_notify)(void);

static wchar_t g_want_path[1100];
static int g_want_frame, g_want_frames;
static unsigned g_want_serial;

static Frame g_shown;              /* published: read under the lock */
static wchar_t g_shown_path[1100];
static unsigned g_shown_serial;    /* changes with every published frame */
static LONGLONG g_shown_total;     /* the length of the movie the published frame is of */
static wchar_t g_fail_path[1100];  /* the movie that could not be opened last */

/* the thread's own */
static IMFSourceReader *g_reader;
static wchar_t g_open_path[1100];
static int g_open_failed;
static LONGLONG g_duration, g_frame_dur, g_pos; /* g_pos: the end of the sample read last */
static int g_w, g_h, g_eos;
static LONG g_stride;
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

static void close_reader(void)
{
    if (g_reader != NULL) IMFSourceReader_Release(g_reader);
    g_reader = NULL;
    g_next.valid = 0;
    g_pos = 0;
    g_eos = 0;
}

static int read_type(void)
{
    IMFMediaType *mt = NULL;
    UINT64 size = 0, rate = 0;
    UINT32 stride = 0;
    if (FAILED(IMFSourceReader_GetCurrentMediaType(g_reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &mt))) return 0;
    IMFMediaType_GetUINT64(mt, &MF_MT_FRAME_SIZE, &size);
    g_w = (int)(size >> 32);
    g_h = (int)(size & 0xFFFFFFFFu);
    g_stride = g_w * 4;
    if (SUCCEEDED(IMFMediaType_GetUINT32(mt, &MF_MT_DEFAULT_STRIDE, &stride))) g_stride = (LONG)stride;
    if (SUCCEEDED(IMFMediaType_GetUINT64(mt, &MF_MT_FRAME_RATE, &rate)) && (rate >> 32) != 0)
        g_frame_dur = (LONGLONG)(10000000ull * (rate & 0xFFFFFFFFu) / (rate >> 32));
    IMFMediaType_Release(mt);
    return g_w > 0 && g_h > 0 && g_w <= 8192 && g_h <= 8192;
}

static int open_reader(const wchar_t *path)
{
    IMFAttributes *attr = NULL;
    IMFMediaType *mt = NULL;
    PROPVARIANT var;
    HRESULT hr;
    close_reader();
    wcsncpy(g_open_path, path, 1099);
    g_open_failed = 1;
    if (FAILED(MFCreateAttributes(&attr, 2))) return 0;
    IMFAttributes_SetUINT32(attr, &MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
    IMFAttributes_SetUINT32(attr, &MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    hr = MFCreateSourceReaderFromURL(path, attr, &g_reader);
    IMFAttributes_Release(attr);
    if (FAILED(hr)) {
        mlog("movie: cannot open %ls (%08lx)", path, (unsigned long)hr);
        g_reader = NULL;
        return 0;
    }
    IMFSourceReader_SetStreamSelection(g_reader, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    IMFSourceReader_SetStreamSelection(g_reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    hr = MFCreateMediaType(&mt);
    if (SUCCEEDED(hr)) {
        IMFMediaType_SetGUID(mt, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
        IMFMediaType_SetGUID(mt, &MF_MT_SUBTYPE, &MFVideoFormat_RGB32);
        hr = IMFSourceReader_SetCurrentMediaType(g_reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, mt);
        IMFMediaType_Release(mt);
    }
    if (FAILED(hr) || !read_type()) {
        mlog("movie: %ls cannot be decoded here (%08lx): the codec or the picture size is not supported", path,
             (unsigned long)hr);
        close_reader();
        return 0;
    }
    g_duration = 0;
    memset(&var, 0, sizeof var);
    if (SUCCEEDED(IMFSourceReader_GetPresentationAttribute(g_reader, (DWORD)MF_SOURCE_READER_MEDIASOURCE, &MF_PD_DURATION,
                                                           &var)) && var.vt == VT_UI8)
        g_duration = (LONGLONG)var.uhVal.QuadPart;
    PropVariantClear(&var);
    if (g_duration <= 0) {
        mlog("movie: %ls has no length", path);
        close_reader();
        return 0;
    }
    if (g_frame_dur <= 0) g_frame_dur = 400000; /* 25 a second, when the file does not say */
    g_open_failed = 0;
    mlog("movie: %ls opened, %dx%d, %.2f s", path, g_w, g_h, (double)g_duration / 1e7);
    return 1;
}

/* the next sample into `f`; 0 at the end of the file or on an error */
static int read_frame(Frame *f)
{
    for (;;) {
        IMFSample *sample = NULL;
        IMFMediaBuffer *buf = NULL;
        IMF2DBuffer *buf2 = NULL;
        DWORD flags = 0, index = 0;
        LONGLONG ts = 0, dur = 0;
        BYTE *data = NULL;
        LONG pitch = 0;
        size_t need;
        int y, ok = 0;
        HRESULT hr = IMFSourceReader_ReadSample(g_reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &index, &flags, &ts,
                                                &sample);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) {
            if (sample != NULL) IMFSample_Release(sample);
            mlog("movie: decoding failed (%08lx)", (unsigned long)hr);
            g_eos = 1;
            return 0;
        }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) read_type();
        if (sample == NULL) {
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                g_eos = 1;
                return 0;
            }
            continue; /* a gap in the stream */
        }
        if (FAILED(IMFSample_GetSampleDuration(sample, &dur)) || dur <= 0) dur = g_frame_dur;
        need = (size_t)g_w * (size_t)g_h;
        if (need > f->cap) {
            uint32_t *p = (uint32_t *)realloc(f->pix, need * sizeof *p);
            if (p == NULL) {
                IMFSample_Release(sample);
                g_eos = 1;
                return 0;
            }
            f->pix = p;
            f->cap = need;
        }
        if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(sample, &buf))) {
            if (SUCCEEDED(IMFMediaBuffer_QueryInterface(buf, &IID_IMF2DBuffer, (void **)&buf2)) &&
                SUCCEEDED(IMF2DBuffer_Lock2D(buf2, &data, &pitch))) {
                for (y = 0; y < g_h; y++) memcpy(f->pix + (size_t)y * (size_t)g_w, data + (ptrdiff_t)y * pitch, (size_t)g_w * 4u);
                IMF2DBuffer_Unlock2D(buf2);
                ok = 1;
            } else {
                DWORD len = 0;
                if (SUCCEEDED(IMFMediaBuffer_Lock(buf, &data, NULL, &len))) {
                    LONG st = g_stride;
                    if ((size_t)len >= (size_t)(st < 0 ? -st : st) * (size_t)g_h) {
                        const BYTE *row = st < 0 ? data + (ptrdiff_t)(-st) * (g_h - 1) : data;
                        for (y = 0; y < g_h; y++) memcpy(f->pix + (size_t)y * (size_t)g_w, row + (ptrdiff_t)y * st, (size_t)g_w * 4u);
                        ok = 1;
                    }
                    IMFMediaBuffer_Unlock(buf);
                }
            }
            if (buf2 != NULL) IMF2DBuffer_Release(buf2);
            IMFMediaBuffer_Release(buf);
        }
        IMFSample_Release(sample);
        if (!ok) {
            g_eos = 1;
            return 0;
        }
        f->w = g_w;
        f->h = g_h;
        f->ts = ts;
        f->dur = dur;
        f->valid = 1;
        g_pos = ts + dur;
        return 1;
    }
}

static void seek_to(LONGLONG t)
{
    PROPVARIANT var;
    memset(&var, 0, sizeof var);
    var.vt = VT_I8;
    var.hVal.QuadPart = t;
    IMFSourceReader_SetCurrentPosition(g_reader, &GUID_NULL, &var);
    g_next.valid = 0;
    g_eos = 0;
    g_pos = t; /* the reader starts at the key frame before; the frames up to `t` are read and dropped */
}

static int holds(const Frame *f, LONGLONG t)
{
    return f->valid && f->ts <= t && t < f->ts + f->dur;
}

static void publish(Frame *f, const wchar_t *path)
{
    Frame old;
    AcquireSRWLockExclusive(&g_lock);
    old = g_shown;
    g_shown = *f;
    g_shown_total = g_duration;
    wcsncpy(g_shown_path, path, 1099);
    g_shown_serial++;
    ReleaseSRWLockExclusive(&g_lock);
    *f = old;
    f->valid = 0;
    if (g_notify != NULL) g_notify();
}

static DWORD WINAPI movie_thread(LPVOID unused)
{
    unsigned seen = 0;
    int mf = 0;
    (void)unused;
    if (SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED)) && SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) mf = 1;
    if (!mf) mlog("movie: Media Foundation is not available");
    for (;;) {
        wchar_t path[1100];
        int frame, frames, shown_ok;
        LONGLONG t;
        AcquireSRWLockExclusive(&g_lock);
        /* nothing new is wanted: wait, unless the frame after the shown one is still to be read ahead */
        while (!g_quit && g_want_serial == seen && (g_reader == NULL || g_next.valid || g_eos || g_want_path[0] == 0))
            SleepConditionVariableSRW(&g_cv, &g_lock, INFINITE, 0);
        if (g_quit) {
            ReleaseSRWLockExclusive(&g_lock);
            break;
        }
        seen = g_want_serial;
        wcscpy(path, g_want_path);
        frame = g_want_frame;
        frames = g_want_frames;
        shown_ok = wcscmp(g_shown_path, path) == 0;
        ReleaseSRWLockExclusive(&g_lock);
        if (!mf && path[0] != 0) {
            AcquireSRWLockExclusive(&g_lock);
            wcscpy(g_fail_path, path);
            ReleaseSRWLockExclusive(&g_lock);
        }
        if (!mf || path[0] == 0 || frames <= 0) continue;
        if (wcscmp(path, g_open_path) != 0 || (g_reader == NULL && !g_open_failed)) {
            if (!open_reader(path)) {
                AcquireSRWLockExclusive(&g_lock);
                wcscpy(g_fail_path, path);
                ReleaseSRWLockExclusive(&g_lock);
                continue;
            }
        }
        if (g_reader == NULL) continue;
        t = (LONGLONG)(((double)frame + 0.5) * (double)g_duration / (double)frames);
        if (t >= g_duration) t = g_duration - 1;
        if (!(shown_ok && holds(&g_shown, t))) { /* only this thread writes g_shown: reading it here is safe */
            if (holds(&g_next, t)) {
                publish(&g_next, path);
            } else {
                Frame *f = &g_spare;
                LONGLONG start = g_next.valid ? g_next.ts : g_pos;
                int got = 0;
                if (t < start || t > start + 20000000 || g_eos) seek_to(t);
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
    close_reader();
    if (mf) MFShutdown();
    CoUninitialize();
    return 0;
}

static int have_media_foundation(void)
{
    static int state; /* 0 not tried, 1 yes, -1 no */
    if (state == 0)
        state = LoadLibraryW(L"mfplat.dll") != NULL && LoadLibraryW(L"mfreadwrite.dll") != NULL ? 1 : -1;
    return state > 0;
}

void wmovie_set_notify(void (*fn)(void))
{
    g_notify = fn;
}

void wmovie_want(const char *path_utf8, int frame, int frames)
{
    wchar_t path[1100];
    path[0] = 0;
    if (path_utf8 != NULL) {
        if (!have_media_foundation()) return;
        MultiByteToWideChar(CP_UTF8, 0, path_utf8, -1, path, 1100);
        path[1099] = 0;
    }
    AcquireSRWLockExclusive(&g_lock);
    if (wcscmp(path, g_want_path) != 0 || frame != g_want_frame || frames != g_want_frames) {
        wcscpy(g_want_path, path);
        g_want_frame = frame;
        g_want_frames = frames;
        g_want_serial++;
        if (g_thread == NULL && path[0] != 0) g_thread = CreateThread(NULL, 0, movie_thread, NULL, 0, NULL);
        WakeAllConditionVariable(&g_cv);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

/* under the lock: the published frame is of this movie and is the wanted picture or one right beside it.  An
 * older one (the decoder is still opening the file or catching up, or the movie is played again) is not shown:
 * the game's own picture is the right one then. */
static int fresh(const wchar_t *path)
{
    LONGLONG t, slack;
    if (!g_shown.valid || wcscmp(path, g_shown_path) != 0) return 0;
    if (wcscmp(path, g_want_path) != 0 || g_want_frames <= 0) return 1;
    t = (LONGLONG)(((double)g_want_frame + 0.5) * (double)g_shown_total / (double)g_want_frames);
    if (t >= g_shown_total) t = g_shown_total - 1;
    slack = 3 * g_shown.dur;
    return g_shown.ts - slack <= t && t < g_shown.ts + g_shown.dur + slack;
}

void wmovie_wait(const char *path_utf8, int ms)
{
    wchar_t path[1100];
    DWORD t0 = GetTickCount();
    MultiByteToWideChar(CP_UTF8, 0, path_utf8, -1, path, 1100);
    path[1099] = 0;
    for (;;) {
        int done;
        AcquireSRWLockShared(&g_lock);
        done = g_thread == NULL || g_quit || fresh(path) || wcscmp(path, g_fail_path) == 0;
        ReleaseSRWLockShared(&g_lock);
        if (done || (int)(GetTickCount() - t0) >= ms) return;
        Sleep(2);
    }
}

int wmovie_lock(const char *path_utf8, const uint32_t **pix, int *w, int *h, unsigned *serial)
{
    wchar_t path[1100];
    MultiByteToWideChar(CP_UTF8, 0, path_utf8, -1, path, 1100);
    path[1099] = 0;
    AcquireSRWLockShared(&g_lock);
    if (!fresh(path)) {
        ReleaseSRWLockShared(&g_lock);
        return 0;
    }
    *pix = g_shown.pix;
    *w = g_shown.w;
    *h = g_shown.h;
    *serial = g_shown_serial;
    return 1;
}

void wmovie_unlock(void)
{
    ReleaseSRWLockShared(&g_lock);
}

void wmovie_shutdown(void)
{
    AcquireSRWLockExclusive(&g_lock);
    g_quit = 1;
    WakeAllConditionVariable(&g_cv);
    ReleaseSRWLockExclusive(&g_lock);
    if (g_thread != NULL) {
        WaitForSingleObject(g_thread, 3000);
        CloseHandle(g_thread);
        g_thread = NULL;
    }
}
