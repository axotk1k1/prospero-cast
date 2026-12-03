/* The menu drawn into the running game's frames, where that is possible: the game's flips
 * must pass sceVideoOutSubmitFlip and it must show linear 32-bit buffers that were
 * registered while the hook was in place. Otherwise nothing is written to the picture; if
 * the buffers are known, a read-only copy of one is saved for finding out their layout.
 * Opt-in, apart from the controller hook. */
#ifndef VIDEO_OVERLAY_H
#define VIDEO_OVERLAY_H
#include "hud.h"
#include <stdint.h>

void video_start(const char *data_dir); /* a thread of its own */
void video_stop(void);  /* gives the game its functions back */
void video_show(const struct hud *h); /* NULL: hide */
int video_can_draw(void);             /* 1: what is shown does reach the game's picture */
#endif
