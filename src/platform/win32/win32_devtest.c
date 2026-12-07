/* win32_devtest.c - development checks of the Windows program (built only with -DSYN_DEVTEST=ON), as
 * macos_devtest.m does for the Mac app.  Input is posted to the program's own window from a thread of its own,
 * so nothing reaches another program and the real pointer is not moved; snapshots are painted into a bitmap by the
 * window's own paint code, so they work also where the window is never shown (a service session).
 *
 *   set SYN_TEST_DIR=DIR
 *   set SYN_TEST_SCRIPT=ms:action;ms:action;...
 *   Syndicate64.exe ...
 *
 * ms is the time from the start; the actions:
 *   key:VK             a key (virtual key code in hex) pressed and released 100 ms later
 *   alt:VK             the same with Alt held, as the program's shortcuts are made (alt:49 is Alt+I)
 *   move:X:Y           the pointer at X, Y (0..1 of the client area); it stands for the real pointer from then on
 *   click:X:Y          a left click there, followed by Alt+M, so that the pointer is not kept captured
 *   size:W:H           the client area W x H pixels
 *   snap:NAME          DIR/NAME.bmp: the client area as the window paints it now
 *   paint              the client area painted into a bitmap and dropped (what a paint logs is the point)
 *   close              closes the window
 * Every action is logged with host_log ("devtest: ..."). */
#include "win32_devtest.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../rt/host.h"

static HWND g_win;
static char g_dir[MAX_PATH];
static char *g_script;
static volatile LONG g_have_pointer, g_px, g_py;

static LPARAM lp(int x, int y)
{
    return (LPARAM)(((unsigned)y << 16) | ((unsigned)x & 0xFFFFu));
}

static void client_point(double fx, double fy, int *x, int *y)
{
    RECT r;
    GetClientRect(g_win, &r);
    *x = (int)(fx * (r.right - 1) + 0.5);
    *y = (int)(fy * (r.bottom - 1) + 0.5);
    InterlockedExchange(&g_px, *x);
    InterlockedExchange(&g_py, *y);
    InterlockedExchange(&g_have_pointer, 1);
}

static void key(UINT vk, int alt)
{
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    LPARAM down = 1 | ((LPARAM)sc << 16) | (alt ? (1 << 29) : 0);
    LPARAM up = (LPARAM)(1u | (sc << 16) | (1u << 30) | (1u << 31) | (alt ? (1u << 29) : 0u));
    if (alt) PostMessageW(g_win, WM_SYSKEYDOWN, VK_MENU, 1 | (0x38 << 16) | (1 << 29));
    PostMessageW(g_win, alt ? WM_SYSKEYDOWN : WM_KEYDOWN, vk, down);
    Sleep(100);
    PostMessageW(g_win, alt ? WM_SYSKEYUP : WM_KEYUP, vk, up);
    if (alt) PostMessageW(g_win, WM_KEYUP, VK_MENU, (LPARAM)(1u | (0x38u << 16) | (1u << 30) | (1u << 31)));
}

static void act(const char *a)
{
    char name[200];
    unsigned vk;
    double fx, fy;
    int x, y, w, h;
    char line[300];
    if (strcmp(a, "paint") != 0) {
        snprintf(line, sizeof line, "devtest: %s", a);
        host_log(line);
    }
    if (sscanf(a, "key:%x", &vk) == 1) {
        key(vk, 0);
    } else if (sscanf(a, "alt:%x", &vk) == 1) {
        key(vk, 1);
    } else if (sscanf(a, "move:%lf:%lf", &fx, &fy) == 2) {
        client_point(fx, fy, &x, &y);
        PostMessageW(g_win, WM_MOUSEMOVE, 0, lp(x, y));
    } else if (sscanf(a, "click:%lf:%lf", &fx, &fy) == 2) {
        client_point(fx, fy, &x, &y);
        PostMessageW(g_win, WM_MOUSEMOVE, 0, lp(x, y));
        PostMessageW(g_win, WM_LBUTTONDOWN, MK_LBUTTON, lp(x, y));
        Sleep(150);
        PostMessageW(g_win, WM_LBUTTONUP, 0, lp(x, y));
        key('M', 1);
    } else if (sscanf(a, "size:%d:%d", &w, &h) == 2) {
        RECT r = {0, 0, w, h};
        AdjustWindowRectEx(&r, (DWORD)GetWindowLongW(g_win, GWL_STYLE), FALSE, (DWORD)GetWindowLongW(g_win, GWL_EXSTYLE));
        SetWindowPos(g_win, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    } else if (sscanf(a, "snap:%199s", name) == 1 || strcmp(a, "close") == 0 || strcmp(a, "paint") == 0) {
        size_t n = strlen(a) + 1;
        char *c = (char *)malloc(n);
        if (c != NULL) {
            memcpy(c, a, n);
            PostMessageW(g_win, WM_APP_DEVTEST, 0, (LPARAM)c);
        }
    }
}

static DWORD WINAPI script_thread(LPVOID unused)
{
    DWORD t0 = GetTickCount();
    char *ctx = NULL, *item;
    (void)unused;
    for (item = strtok_s(g_script, ";", &ctx); item != NULL; item = strtok_s(NULL, ";", &ctx)) {
        char *colon = strchr(item, ':');
        DWORD ms, now;
        if (colon == NULL) continue;
        *colon = 0;
        ms = (DWORD)strtoul(item, NULL, 10);
        now = GetTickCount() - t0;
        if (ms > now) Sleep(ms - now);
        act(colon + 1);
    }
    return 0;
}

void devtest_start(HWND h)
{
    static char s[32768];
    g_win = h;
    if (!GetEnvironmentVariableA("SYN_TEST_SCRIPT", s, sizeof s)) return;
    if (!GetEnvironmentVariableA("SYN_TEST_DIR", g_dir, sizeof g_dir)) snprintf(g_dir, sizeof g_dir, ".");
    CreateDirectoryA(g_dir, NULL);
    g_script = _strdup(s);
    if (g_script != NULL) CloseHandle(CreateThread(NULL, 0, script_thread, NULL, 0, NULL));
}

int devtest_pointer(POINT *p)
{
    if (!g_have_pointer) return 0;
    p->x = g_px;
    p->y = g_py;
    return 1;
}

static void snap(HWND h, const char *name) /* NULL: painted only */
{
    RECT r;
    BITMAPINFO bi;
    BITMAPFILEHEADER fh;
    void *bits = NULL;
    HDC dc;
    HBITMAP bm, old;
    char path[MAX_PATH + 256];
    FILE *f;
    GetClientRect(h, &r);
    if (r.right <= 0 || r.bottom <= 0) return;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = r.right;
    bi.bmiHeader.biHeight = -r.bottom;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    dc = CreateCompatibleDC(NULL);
    bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (dc == NULL || bm == NULL || bits == NULL) {
        if (bm != NULL) DeleteObject(bm);
        if (dc != NULL) DeleteDC(dc);
        return;
    }
    old = (HBITMAP)SelectObject(dc, bm);
    win32_paint_to(h, dc);
    GdiFlush();
    snprintf(path, sizeof path, "%s/%s.bmp", g_dir, name != NULL ? name : "");
    if (name != NULL && (f = fopen(path, "wb")) != NULL) {
        DWORD size = (DWORD)r.right * (DWORD)r.bottom * 4u;
        memset(&fh, 0, sizeof fh);
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof fh + sizeof bi.bmiHeader;
        fh.bfSize = fh.bfOffBits + size;
        fwrite(&fh, sizeof fh, 1, f);
        fwrite(&bi.bmiHeader, sizeof bi.bmiHeader, 1, f);
        fwrite(bits, 1, size, f);
        fclose(f);
    }
    SelectObject(dc, old);
    DeleteObject(bm);
    DeleteDC(dc);
}

void devtest_action(HWND h, char *action)
{
    char name[200];
    if (sscanf(action, "snap:%199s", name) == 1)
        snap(h, name);
    else if (strcmp(action, "paint") == 0)
        snap(h, NULL);
    else if (strcmp(action, "close") == 0)
        PostMessageW(h, WM_CLOSE, 0, 0);
    free(action);
}
