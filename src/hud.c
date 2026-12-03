#include "hud.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

#define CYAN 0x00d2ffu
#define VIOLET 0x8a2be2u
#define WHITE 0xf4f6fau
#define DIM 0x8a94a6u
#define GREEN 0x2ee66bu
#define RED 0xff4060u

/* 5 x 7 letters, one byte a row, bit 4 on the left. */
static const struct { char c; uint8_t rows[7]; } FONT[] = {
    {'A', {14, 17, 17, 31, 17, 17, 17}}, {'B', {30, 17, 17, 30, 17, 17, 30}}, {'C', {14, 17, 16, 16, 16, 17, 14}},
    {'D', {30, 17, 17, 17, 17, 17, 30}}, {'E', {31, 16, 16, 30, 16, 16, 31}}, {'F', {31, 16, 16, 30, 16, 16, 16}},
    {'G', {14, 17, 16, 23, 17, 17, 15}}, {'H', {17, 17, 17, 31, 17, 17, 17}}, {'I', {14, 4, 4, 4, 4, 4, 14}},
    {'J', {7, 2, 2, 2, 2, 18, 12}},      {'K', {17, 18, 20, 24, 20, 18, 17}}, {'L', {16, 16, 16, 16, 16, 16, 31}},
    {'M', {17, 27, 21, 21, 17, 17, 17}}, {'N', {17, 25, 21, 19, 17, 17, 17}}, {'O', {14, 17, 17, 17, 17, 17, 14}},
    {'P', {30, 17, 17, 30, 16, 16, 16}}, {'Q', {14, 17, 17, 17, 21, 18, 13}}, {'R', {30, 17, 17, 30, 20, 18, 17}},
    {'S', {15, 16, 16, 14, 1, 1, 30}},   {'T', {31, 4, 4, 4, 4, 4, 4}},       {'U', {17, 17, 17, 17, 17, 17, 14}},
    {'V', {17, 17, 17, 17, 17, 10, 4}},  {'W', {17, 17, 17, 21, 21, 21, 10}}, {'X', {17, 17, 10, 4, 10, 17, 17}},
    {'Y', {17, 17, 10, 4, 4, 4, 4}},     {'Z', {31, 1, 2, 4, 8, 16, 31}},     {'0', {14, 17, 19, 21, 25, 17, 14}},
    {'1', {4, 12, 4, 4, 4, 4, 14}},      {'2', {14, 17, 1, 2, 4, 8, 31}},     {'3', {31, 2, 4, 2, 1, 17, 14}},
    {'4', {2, 6, 10, 18, 31, 2, 2}},     {'5', {31, 16, 30, 1, 1, 17, 14}},   {'6', {6, 8, 16, 30, 17, 17, 14}},
    {'7', {31, 1, 2, 4, 8, 8, 8}},       {'8', {14, 17, 17, 14, 17, 17, 14}}, {'9', {14, 17, 17, 15, 1, 2, 12}},
    {'.', {0, 0, 0, 0, 0, 12, 12}},      {':', {0, 12, 12, 0, 12, 12, 0}},    {'/', {1, 1, 2, 4, 8, 16, 16}},
    {'|', {4, 4, 4, 4, 4, 4, 4}},        {'-', {0, 0, 0, 31, 0, 0, 0}},       {'+', {0, 4, 4, 31, 4, 4, 0}},
    {'?', {14, 17, 1, 2, 4, 0, 4}},      {'!', {4, 4, 4, 4, 4, 0, 4}},        {'(', {2, 4, 8, 8, 8, 4, 2}},
    {')', {8, 4, 2, 2, 2, 4, 8}},        {'_', {0, 0, 0, 0, 0, 0, 31}},       {'=', {0, 0, 31, 0, 31, 0, 0}},
    {',', {0, 0, 0, 0, 12, 4, 8}},
};
/* Signs the labels use, as UTF-8. */
static const struct { const char *utf8; uint8_t rows[7]; } SIGNS[] = {
    {"◀", {1, 3, 7, 15, 7, 3, 1}},       {"▶", {16, 24, 28, 30, 28, 24, 16}}, {"▲", {0, 4, 4, 14, 14, 31, 31}},
    {"▼", {31, 31, 14, 14, 4, 4, 0}},    {"×", {0, 17, 10, 4, 10, 17, 0}},    {"○", {0, 14, 17, 17, 17, 14, 0}},
    {"●", {0, 14, 31, 31, 31, 14, 0}},
};
/* The tiles' pictures, 12 x 12. */
static const uint16_t ICONS[HUD_TILES][12] = {
    {0x300, 0x3c0, 0x3f0, 0x3fc, 0x3ff, 0x3ff, 0x3ff, 0x3ff, 0x3fc, 0x3f0, 0x3c0, 0x300}, /* play */
    {0x39c, 0x39c, 0x39c, 0x39c, 0x39c, 0x39c, 0x39c, 0x39c, 0x39c, 0x39c, 0x39c, 0x39c}, /* pause */
    {0x0f0, 0x198, 0x30c, 0x30c, 0x30c, 0x7fe, 0x7fe, 0x79e, 0x79e, 0x7fe, 0x7fe, 0x7fe}, /* lock */
    {0xf9f, 0x999, 0x999, 0xf9f, 0x000, 0x000, 0xf9a, 0x995, 0x99a, 0xf95, 0x000, 0x000}, /* code */
    {0x003, 0x003, 0x003, 0x033, 0x033, 0x033, 0x333, 0x333, 0x333, 0x333, 0x333, 0xfff}, /* bars */
    {0x060, 0x060, 0x264, 0x666, 0xc63, 0xc63, 0xc03, 0xc03, 0xc03, 0x606, 0x39c, 0x0f0}, /* power */
};

static void dot(uint32_t *p, int x, int y, uint32_t argb) {
    if (x >= 0 && y >= 0 && x < HUD_WIDTH && y < HUD_HEIGHT) p[y * HUD_WIDTH + x] = argb;
}
static uint32_t mix(uint32_t a, uint32_t b, int part, int whole) {
    uint32_t out = 0;
    for (int shift = 0; shift < 24; shift += 8) {
        int x = (a >> shift) & 255, y = (b >> shift) & 255;
        out |= (uint32_t)(x + (y - x) * part / whole) << shift;
    }
    return out;
}
/* A rounded box: its inside in fill, a rim two pixels wide running from `left` to `right`. */
static void box(uint32_t *p, int x, int y, int w, int h, int radius, uint32_t fill, uint32_t left, uint32_t right) {
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            int dx = i < radius ? radius - i : i >= w - radius ? i - (w - radius - 1) : 0;
            int dy = j < radius ? radius - j : j >= h - radius ? j - (h - radius - 1) : 0;
            float out = sqrtf((float)(dx * dx + dy * dy));
            if (out > (float)radius) continue;
            int rim = i < 2 || j < 2 || i >= w - 2 || j >= h - 2 || (dx && dy && out > (float)radius - 2);
            dot(p, x + i, y + j, rim ? 0xff000000u | mix(left, right, i, w) : fill);
        }
}
static const uint8_t *glyph(const char **text) {
    static const uint8_t blank[7];
    const char *s = *text;
    for (size_t i = 0; i < sizeof SIGNS / sizeof *SIGNS; i++)
        if (!strncmp(s, SIGNS[i].utf8, strlen(SIGNS[i].utf8))) {
            *text += strlen(SIGNS[i].utf8);
            return SIGNS[i].rows;
        }
    char c = *s >= 'a' && *s <= 'z' ? (char)(*s - 32) : *s;
    ++*text;
    while ((**text & 0xc0) == 0x80) ++*text; /* the rest of a character there is no letter for */
    for (size_t i = 0; i < sizeof FONT / sizeof *FONT; i++)
        if (FONT[i].c == c) return FONT[i].rows;
    return blank;
}
static int width(const char *s, int scale) {
    int n = 0;
    while (*s) { (void)glyph(&s); n++; }
    return n ? n * 6 * scale - scale : 0;
}
static int write_text(uint32_t *p, int x, int y, int scale, uint32_t rgb, const char *s) {
    while (*s) {
        const uint8_t *rows = glyph(&s);
        for (int j = 0; j < 7 * scale; j++)
            for (int i = 0; i < 5 * scale; i++)
                if (rows[j / scale] & (16 >> (i / scale))) dot(p, x + i, y + j, 0xff000000u | rgb);
        x += 6 * scale;
    }
    return x;
}
static void centred(uint32_t *p, int middle, int y, int scale, uint32_t rgb, const char *s) {
    write_text(p, middle - width(s, scale) / 2, y, scale, rgb, s);
}

void hud_render(const struct hud *h, uint32_t *p) {
    const uint32_t panel = 0xd80c0f1eu, tile = 0xe01a1f3au, chosen = 0xf0242c55u, edge = 0x283050u;
    char text[160];
    memset(p, 0, HUD_WIDTH * HUD_HEIGHT * sizeof *p);

    box(p, 0, 0, 660, 52, 24, panel, edge, edge);
    write_text(p, 24, 19, 2, WHITE, "Prospero");
    write_text(p, 120, 19, 2, CYAN, "Cast");
    int live = !strcmp(h->state, "LIVE");
    int x = write_text(p, 208, 19, 2, live ? RED : GREEN, "●");
    write_text(p, x + 4, 19, 2, WHITE, h->state);
    write_text(p, 400, 19, 2, WHITE, h->format);
    box(p, 780, 0, 180, 52, 24, panel, edge, edge);
    snprintf(text, sizeof text, "%02lld:%02lld:%02lld", h->uptime / 3600 % 100, h->uptime / 60 % 60, h->uptime % 60);
    centred(p, 870, 19, 2, WHITE, text);

    box(p, 0, 60, HUD_WIDTH, 128, 24, panel, CYAN, VIOLET);
    for (int i = 0; i < HUD_TILES; i++) {
        int left = 18 + i * 155, on = i == h->selected;
        box(p, left, 74, 149, 100, 14, on ? chosen : tile, on ? CYAN : edge, on ? CYAN : edge);
        for (int j = 0; j < 36; j++)
            for (int k = 0; k < 36; k++)
                if (ICONS[i][j / 3] & (0x800 >> (k / 3))) dot(p, left + 56 + k, 88 + j, 0xff000000u | (on ? WHITE : DIM));
        centred(p, left + 74, 146, width(h->tiles[i], 2) <= 146 ? 2 : 1, on ? WHITE : DIM, h->tiles[i]);
    }

    box(p, 0, 196, HUD_WIDTH, 60, 20, panel, edge, edge);
    write_text(p, 28, 219, 2, WHITE, "YouTube DASH");
    snprintf(text, sizeof text, "%.1f Mbps / %lld Drops", h->mbps, h->drops);
    write_text(p, 220, 219, 2, WHITE, text);
    x = write_text(p, 590, 219, 2, WHITE, "VP9 Ring ");
    write_text(p, x, 219, 2, h->video ? GREEN : DIM, "●");
    x = write_text(p, 770, 219, 2, WHITE, "Opus 48k ");
    write_text(p, x, 219, 2, h->audio ? GREEN : DIM, "●");

    box(p, 90, 264, 780, 40, 18, panel, edge, edge);
    if (h->confirm) snprintf(text, sizeof text, "%s?   × Yes  |  ○ No", h->tiles[h->selected % HUD_TILES]);
    else if (*h->note) snprintf(text, sizeof text, "%s", h->note);
    else snprintf(text, sizeof text, "× Select  |  ○ Close  |  %s Hide", h->hotkey);
    centred(p, 480, 277, width(text, 2) <= 750 ? 2 : 1, h->confirm ? CYAN : WHITE, text);
}

void hud_blend(uint32_t *frame, const uint32_t *picture, int count, int rgba) {
    for (int i = 0; i < count; i++) {
        uint32_t s = picture[i], a = s >> 24, d = frame[i], out = d & 0xff000000u;
        if (!a) continue;
        if (rgba) s = (s & 0xff00ff00u) | ((s >> 16) & 255) | ((s & 255) << 16);
        for (int shift = 0; shift < 24; shift += 8)
            out |= ((((s >> shift) & 255) * a + ((d >> shift) & 255) * (255 - a)) / 255) << shift;
        frame[i] = out;
    }
}

uint32_t hud_tile_offset(uint32_t x, uint32_t y) {
    uint32_t dx = ((x << 2) & 0x0cu) ^ ((x << 5) & 0x380u) ^ ((x << 4) & 0x400u) ^ ((x << 6) & 0x800u) ^ ((x << 9) & 0xa000u);
    uint32_t dy = ((y << 4) & 0x70u) ^ ((y << 5) & 0xf00u) ^ ((y << 9) & 0x1000u) ^ ((y << 8) & 0x4000u);
    return dx ^ dy;
}
