/* wide.h - the widescreen mission view (wide.c). */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void wide_init(void);
/* the picture about to be presented (`pixels`, *w x *h palette indices): returns it, or during a mission the
 * wide picture in its place, with its size in *w and *h */
const uint8_t *wide_frame(const uint8_t *pixels, int *w, int *h);

#ifdef __cplusplus
}
#endif
