/* win32_devtest.h - development checks of the Windows program (win32_devtest.c, only with -DSYN_DEVTEST=ON). */
#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define WM_APP_DEVTEST (WM_APP + 9) /* lParam: an action for the window's own thread (malloc'ed, freed there) */

/* starts the script of SYN_TEST_SCRIPT, if there is one, for the window `h` */
void devtest_start(HWND h);
/* the window's thread: an action posted with WM_APP_DEVTEST */
void devtest_action(HWND h, char *action);
/* 1 and the pointer (client coordinates) when the script has moved it: it stands for the real one */
int devtest_pointer(POINT *p);

/* win32_main.c: paints the client area into `dc`, as WM_PAINT does */
void win32_paint_to(HWND h, HDC dc);
