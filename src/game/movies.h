/* movies.h - high-resolution cutscenes (movies.c): which frame of which animation the game is showing. */
#pragma once

#include <stdint.h>

#include "../rt/host.h"

#ifdef __cplusplus
extern "C" {
#endif

/* `dir`: the folder with NAME.mp4 for the animation files NAME.DAT (NULL, "" or a missing folder: none) */
void movies_init(const char *dir);
int movies_available(void);
/* the player's switch (any thread) */
void movies_set_enabled(int on);
/* the game opened a file (the host path it was found at) */
void movies_file_opened(const char *host_path);
/* the picture about to be presented; returns the movie frame to show in its place, or NULL.  The result is
 * valid until the next call. */
const HostMovie *movies_track(const uint8_t *pixels, int w, int h, const uint32_t *palette);

#ifdef __cplusplus
}
#endif
