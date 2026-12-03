/* The menu as a picture: drawn in plain C with its own letters, and laid over a linear
 * 32-bit frame buffer. */
#ifndef HUD_H
#define HUD_H
#include <stdint.h>

#define HUD_WIDTH 960
#define HUD_HEIGHT 304
#define HUD_TILES 6

struct hud {
    char state[12];             /* "LIVE", "READY", ... */
    char format[16];            /* "VP9 1080P60" */
    long long uptime, drops;
    double mbps;
    char tiles[HUD_TILES][20];  /* labels */
    int selected, confirm, video, audio;
    char note[96];              /* an answer to the last action, or "" */
    char hotkey[24];
};

/* Pixels are 0xAARRGGBB, HUD_WIDTH * HUD_HEIGHT of them. */
void hud_render(const struct hud *h, uint32_t *pixels);
/* Blends one row of the picture over a row of the frame. rgba: the frame stores red first. */
void hud_blend(uint32_t *frame, const uint32_t *picture, int count, int rgba);

/* The console's tiled display buffers (64KB_R_X, 32-bit texels): 128 x 128 texels to a 64 KiB
 * tile, tiles in rows; inside a tile a texel's byte offset is a fixed XOR of bits of x and of y.
 * The bit pattern is the one ps5-mvfg (github.com/Swordpdf/ps5-mvfg, menu_draw.h) draws its menu
 * with on a PS5 Pro's 3840 x 2160 buffers; written here from that pattern. */
#define HUD_TILE 128
#define HUD_TILE_BYTES 65536u
uint32_t hud_tile_offset(uint32_t x, uint32_t y); /* x, y below HUD_TILE: byte offset in the tile */
#endif
