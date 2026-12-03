/* macos_movie.h - the frames of a movie file, decoded with AVFoundation on a thread of its own
 * (macos_movie.m).  Used for the high-resolution cutscenes (src/game/movies.c); the counterpart of
 * platform/win32/win32_movie.h, with the same calls. */
#pragma once

#include <stdint.h>

/* called (on the decoding thread) whenever another frame can be shown */
void mmovie_set_notify(void (*fn)(void));

/* the picture wanted now: source frame `frame` of `frames` of the movie `path_utf8` (see HostMovie in host.h).
 * NULL: none; the file stays open for the next time.  Returns at once: the frame comes later. */
void mmovie_want(const char *path_utf8, int frame, int frames);

/* waits, at most `ms` milliseconds, until the wanted picture of this movie is decoded (or the file turned out
 * unusable): so that an animation starts with its movie, not with some frames of the game's own picture */
void mmovie_wait(const char *path_utf8, int ms);

/* the newest decoded frame of this movie (0x00RRGGBB, row stride `w`, top row first); `serial` changes with
 * every frame.  Returns 0 when there is none yet or only one from another moment of the movie; after 1 the frame stays valid until mmovie_unlock(). */
int mmovie_lock(const char *path_utf8, const uint32_t **pix, int *w, int *h, unsigned *serial);
void mmovie_unlock(void);

void mmovie_shutdown(void);
