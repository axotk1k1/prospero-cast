/* Anti-aliased 2D SDF renderer + minimal stored-block PNG writer for the ProsperoCast HUD.
 * Reproduces the rounded dark-glass pills, cyan-to-purple glowing deck border, glowing blue
 * active card, and crisp vector icons from dump_work/overlay_mockup.jpg.
 *
 * Copyright (C) 2026 ProsperoCast. GPL-3.0-or-later. */
#include "hud_gfx.h"
#include "hud_font.h"
#include "hud_layout.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct rgba { uint8_t r, g, b, a; };
struct canvas { int w, h; uint8_t *px; };

static struct canvas canvas_new(int w, int h) {
    struct canvas c = {w, h, calloc((size_t)w * (size_t)h, 4)};
    return c;
}
static void canvas_free(struct canvas *c) { free(c->px); c->px = NULL; }

static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline float smoothstep(float e0, float e1, float x) {
    float t = clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

/* Porter-Duff source-over alpha blending (straight alpha). */
static void blend_px(struct canvas *c, int x, int y, float r, float g, float b, float a) {
    if (x < 0 || y < 0 || x >= c->w || y >= c->h || a <= 0.001f) return;
    a = clampf(a, 0.0f, 1.0f);
    uint8_t *p = c->px + ((size_t)y * (size_t)c->w + (size_t)x) * 4;
    float da = p[3] / 255.0f;
    float oa = a + da * (1.0f - a);
    if (oa <= 0.0001f) return;
    float dr = p[0] / 255.0f, dg = p[1] / 255.0f, db = p[2] / 255.0f;
    float or_ = (r * a + dr * da * (1.0f - a)) / oa;
    float og_ = (g * a + dg * da * (1.0f - a)) / oa;
    float ob_ = (b * a + db * da * (1.0f - a)) / oa;
    p[0] = (uint8_t)(clampf(or_, 0.0f, 1.0f) * 255.0f + 0.5f);
    p[1] = (uint8_t)(clampf(og_, 0.0f, 1.0f) * 255.0f + 0.5f);
    p[2] = (uint8_t)(clampf(ob_, 0.0f, 1.0f) * 255.0f + 0.5f);
    p[3] = (uint8_t)(clampf(oa, 0.0f, 1.0f) * 255.0f + 0.5f);
}

/* Signed distance to rounded box centered at (cx, cy) with half-extents (hx, hy) and radius rad. */
static inline float sd_rbox(float px, float py, float cx, float cy, float hx, float hy, float rad) {
    float qx = fabsf(px - cx) - (hx - rad);
    float qy = fabsf(py - cy) - (hy - rad);
    float ax = qx > 0.0f ? qx : 0.0f;
    float ay = qy > 0.0f ? qy : 0.0f;
    float m = qx > qy ? qx : qy;
    return sqrtf(ax * ax + ay * ay) + (m < 0.0f ? m : 0.0f) - rad;
}

static inline float sd_circle(float px, float py, float cx, float cy, float rad) {
    float dx = px - cx, dy = py - cy;
    return sqrtf(dx * dx + dy * dy) - rad;
}

static inline float sd_seg(float px, float py, float ax, float ay, float bx, float by) {
    float pax = px - ax, pay = py - ay, bax = bx - ax, bay = by - ay;
    float d = bax * bax + bay * bay;
    float h = d > 1e-6f ? clampf((pax * bax + pay * bay) / d, 0.0f, 1.0f) : 0.0f;
    float dx = pax - bax * h, dy = pay - bay * h;
    return sqrtf(dx * dx + dy * dy);
}

static void draw_rbox_glass(struct canvas *c, float x, float y, float w, float h, float rad,
                            float r0, float g0, float b0, float a0,
                            float br0, float bg0, float bb0, float br1, float bg1, float bb1,
                            float border_w, float glow_w) {
    float cx = x + w * 0.5f, cy = y + h * 0.5f, hx = w * 0.5f, hy = h * 0.5f;
    int x0 = (int)floorf(x - glow_w - 2), y0 = (int)floorf(y - glow_w - 2);
    int x1 = (int)ceilf(x + w + glow_w + 2), y1 = (int)ceilf(y + h + glow_w + 2);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > c->w) x1 = c->w;
    if (y1 > c->h) y1 = c->h;
    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            float d = sd_rbox((float)px + 0.5f, (float)py + 0.5f, cx, cy, hx, hy, rad);
            float tx = clampf(((float)px - x) / w, 0.0f, 1.0f);
            float ty = clampf(((float)py - y) / h, 0.0f, 1.0f);
            float br = br0 + (br1 - br0) * tx;
            float bg = bg0 + (bg1 - bg0) * tx;
            float bb = bb0 + (bb1 - bb0) * tx;

            /* Outer glow */
            if (glow_w > 0.5f && d > 0.0f && d < glow_w) {
                float ga = (1.0f - d / glow_w);
                ga = ga * ga * 0.42f;
                blend_px(c, px, py, br, bg, bb, ga);
            }
            /* Interior dark glass with subtle top sheen */
            float fill = 1.0f - smoothstep(-0.7f, 0.7f, d);
            if (fill > 0.0f) {
                float sheen = (1.0f - ty) * 0.07f;
                blend_px(c, px, py, r0 + sheen, g0 + sheen, b0 + sheen * 1.4f, a0 * fill);
            }
            /* Crisp anti-aliased border */
            if (border_w > 0.1f) {
                float bd = fabsf(d + border_w * 0.5f) - border_w * 0.5f;
                float ba = 1.0f - smoothstep(-0.7f, 0.7f, bd);
                if (ba > 0.0f) blend_px(c, px, py, br, bg, bb, ba * 0.92f);
            }
        }
    }
}

static void draw_circle(struct canvas *c, float cx, float cy, float rad, float r, float g, float b, float a) {
    int x0 = (int)floorf(cx - rad - 2), y0 = (int)floorf(cy - rad - 2);
    int x1 = (int)ceilf(cx + rad + 2), y1 = (int)ceilf(cy + rad + 2);
    for (int py = y0; py <= y1; py++)
        for (int px = x0; px <= x1; px++) {
            float d = sd_circle((float)px + 0.5f, (float)py + 0.5f, cx, cy, rad);
            float cov = 1.0f - smoothstep(-0.7f, 0.7f, d);
            if (cov > 0.0f) blend_px(c, px, py, r, g, b, a * cov);
        }
}

static void draw_ring(struct canvas *c, float cx, float cy, float rad, float thick, float r, float g, float b, float a) {
    int x0 = (int)floorf(cx - rad - thick - 2), y0 = (int)floorf(cy - rad - thick - 2);
    int x1 = (int)ceilf(cx + rad + thick + 2), y1 = (int)ceilf(cy + rad + thick + 2);
    for (int py = y0; py <= y1; py++)
        for (int px = x0; px <= x1; px++) {
            float d = fabsf(sd_circle((float)px + 0.5f, (float)py + 0.5f, cx, cy, rad)) - thick * 0.5f;
            float cov = 1.0f - smoothstep(-0.7f, 0.7f, d);
            if (cov > 0.0f) blend_px(c, px, py, r, g, b, a * cov);
        }
}

static void draw_line(struct canvas *c, float ax, float ay, float bx, float by, float thick,
                      float r, float g, float b, float a) {
    float lo_x = ax < bx ? ax : bx, hi_x = ax > bx ? ax : bx;
    float lo_y = ay < by ? ay : by, hi_y = ay > by ? ay : by;
    int x0 = (int)floorf(lo_x - thick - 2), y0 = (int)floorf(lo_y - thick - 2);
    int x1 = (int)ceilf(hi_x + thick + 2), y1 = (int)ceilf(hi_y + thick + 2);
    for (int py = y0; py <= y1; py++)
        for (int px = x0; px <= x1; px++) {
            float d = sd_seg((float)px + 0.5f, (float)py + 0.5f, ax, ay, bx, by) - thick * 0.5f;
            float cov = 1.0f - smoothstep(-0.7f, 0.7f, d);
            if (cov > 0.0f) blend_px(c, px, py, r, g, b, a * cov);
        }
}

/* ---------- minimal stored-block PNG writer (zero external libs) ---------- */
static uint32_t crc32_buf(const uint8_t *buf, size_t len) {
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

static int write_chunk(FILE *f, const char type[4], const uint8_t *data, size_t len) {
    uint8_t head[8];
    put_be32(head, (uint32_t)len);
    memcpy(head + 4, type, 4);
    uint8_t *crc_buf = malloc(4 + len);
    if (!crc_buf) return -1;
    memcpy(crc_buf, type, 4);
    if (len) memcpy(crc_buf + 4, data, len);
    uint32_t crc = crc32_buf(crc_buf, 4 + len);
    free(crc_buf);
    uint8_t tail[4];
    put_be32(tail, crc);
    if (fwrite(head, 1, 8, f) != 8) return -1;
    if (len && fwrite(data, 1, len, f) != len) return -1;
    return fwrite(tail, 1, 4, f) == 4 ? 0 : -1;
}

static int save_png(const char *path, const struct canvas *c) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (fwrite(sig, 1, 8, f) != 8) { fclose(f); return -1; }

    uint8_t ihdr[13];
    put_be32(ihdr, (uint32_t)c->w);
    put_be32(ihdr + 4, (uint32_t)c->h);
    ihdr[8] = 8; ihdr[9] = 6; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0; /* 8-bit RGBA */
    if (write_chunk(f, "IHDR", ihdr, 13)) { fclose(f); return -1; }

    /* Raw scanlines: 1 filter byte (0) + w*4 RGBA bytes per row. */
    size_t row = 1 + (size_t)c->w * 4;
    size_t raw_len = row * (size_t)c->h;
    uint8_t *raw = malloc(raw_len);
    if (!raw) { fclose(f); return -1; }
    uint32_t s1 = 1, s2 = 0;
    for (int y = 0; y < c->h; y++) {
        uint8_t *dst = raw + (size_t)y * row;
        dst[0] = 0;
        memcpy(dst + 1, c->px + (size_t)y * (size_t)c->w * 4, (size_t)c->w * 4);
        for (size_t i = 0; i < row; i++) {
            s1 = (s1 + dst[i]) % 65521u;
            s2 = (s2 + s1) % 65521u;
        }
    }
    uint32_t adler = (s2 << 16) | s1;

    /* Zlib stream using uncompressed stored blocks (<= 65535 bytes each). */
    size_t nblocks = (raw_len + 65534) / 65535;
    size_t zlen = 2 + raw_len + nblocks * 5 + 4;
    uint8_t *zbuf = malloc(zlen);
    if (!zbuf) { free(raw); fclose(f); return -1; }
    size_t at = 0;
    zbuf[at++] = 0x78; zbuf[at++] = 0x01;
    for (size_t off = 0; off < raw_len;) {
        size_t chunk = raw_len - off;
        if (chunk > 65535) chunk = 65535;
        uint8_t final = (off + chunk >= raw_len) ? 1 : 0;
        uint16_t len16 = (uint16_t)chunk, nlen16 = (uint16_t)~len16;
        zbuf[at++] = final;
        zbuf[at++] = (uint8_t)(len16 & 0xff); zbuf[at++] = (uint8_t)(len16 >> 8);
        zbuf[at++] = (uint8_t)(nlen16 & 0xff); zbuf[at++] = (uint8_t)(nlen16 >> 8);
        memcpy(zbuf + at, raw + off, chunk);
        at += chunk;
        off += chunk;
    }
    put_be32(zbuf + at, adler);
    at += 4;
    free(raw);

    int err = write_chunk(f, "IDAT", zbuf, at) || write_chunk(f, "IEND", NULL, 0);
    free(zbuf);
    fclose(f);
    return err;
}

/* ---------- HUD Asset Generators ---------- */
struct color { float r, g, b; };
static const struct color WHITE = {0.97f, 0.98f, 1.0f}, SOFT = {0.80f, 0.82f, 0.95f}, GREY = {0.62f, 0.65f, 0.82f};

/* One glyph, its cell's top left corner at (x, y); the colour runs from c0 to c1 across `span` pixels from `from`. */
static void draw_glyph(struct canvas *c, int face, int glyph, int x, int y, struct color c0, struct color c1,
                       float from, float span) {
    const struct hud_face *f = &HUD_FONT[face];
    const unsigned char *alpha = f->alpha + f->at[glyph];
    for (int row = 0; row < f->height; row++)
        for (int col = 0; col < f->w[glyph]; col++) {
            float t = span > 0 ? clampf(((float)(x + col) - from) / span, 0.0f, 1.0f) : 0.0f;
            blend_px(c, x + col, y + row, c0.r + (c1.r - c0.r) * t, c0.g + (c1.g - c0.g) * t,
                     c0.b + (c1.b - c0.b) * t, (float)alpha[row * f->w[glyph] + col] / 255.0f);
        }
}

static int text_width(int face, const char *text) {
    int q = 0;
    for (const char *p = text; *p; p++)
        if (*p >= 32 && *p < 127) q += HUD_FONT[face].adv[*p - 32];
    return (q + 3) / 4;
}

/* ASCII text with its left edge at x, centred on the line y. */
static void draw_text_gradient(struct canvas *c, int face, int x, int mid, const char *text, struct color c0,
                               struct color c1) {
    int q = 0, y = mid - HUD_FONT[face].height / 2;
    float span = (float)text_width(face, text);
    for (const char *p = text; *p; p++) {
        if (*p < 32 || *p >= 127) continue;
        draw_glyph(c, face, *p - 32, x + (q + 2) / 4 - HUD_GLYPH_PAD, y, c0, c1, (float)x, span);
        q += HUD_FONT[face].adv[*p - 32];
    }
}
static void draw_text(struct canvas *c, int face, int x, int mid, const char *text, struct color color) {
    draw_text_gradient(c, face, x, mid, text, color, color);
}

static void fill_rbox(struct canvas *c, float x, float y, float w, float h, float rad, float r, float g, float b,
                      float a) {
    draw_rbox_glass(c, x, y, w, h, rad, r, g, b, a, 0, 0, 0, 0, 0, 0, 0, 0);
}

static void divider(struct canvas *c, float x, float mid, float half) {
    fill_rbox(c, x, mid - half, 1.0f, half * 2, 0.0f, 0.60f, 0.64f, 0.90f, 0.38f);
}

static int finish(const char *dir, const char *name, struct canvas *c) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s.png", dir, name);
    int err = save_png(path, c);
    canvas_free(c);
    return err;
}

static int gen_bg(const char *dir) {
    struct canvas c = canvas_new(BG_W, BG_H);
    if (!c.px) return -1;
    /* screen pixels to picture pixels */
#define PX(x) ((float)((x) - BG_X))
#define PY(y) ((float)((y) - BG_Y))
    /* Top left pill: broadcast mark, name, state, format */
    draw_rbox_glass(&c, PX(TOP_X), PY(TOP_Y), TOP_W, TOP_H, TOP_H * 0.5f, 0.06f, 0.06f, 0.13f, 0.90f,
                    0.24f, 0.28f, 0.46f, 0.30f, 0.24f, 0.44f, 1.0f, 4.0f);
    float ix = PX(HX(344)), iy = PY(TOP_MID);
    for (int y = -20; y <= 20; y++)
        for (int x = -32; x <= 32; x++) {
            float fx = (float)x, fy = (float)y, d = sqrtf(fx * fx + fy * fy);
            float arc1 = fabsf(d - 15.0f) - 1.7f, arc2 = fabsf(d - 25.0f) - 1.7f;
            float arc = arc1 < arc2 ? arc1 : arc2;
            if (fabsf(fy) > fabsf(fx) * 0.78f) arc = 10.0f; /* open above and below */
            float shape = arc < d - 6.0f ? arc : d - 6.0f;
            float t = clampf((fx + 28.0f) / 56.0f, 0.0f, 1.0f);
            blend_px(&c, (int)ix + x, (int)iy + y, 0.10f + 0.60f * t, 0.62f - 0.34f * t, 1.0f,
                     1.0f - smoothstep(-0.7f, 0.7f, shape));
        }
    draw_text(&c, HUD_FACE_BRAND, (int)PX(BRAND_X), (int)PY(TOP_MID), "Prospero", WHITE);
    draw_text_gradient(&c, HUD_FACE_BRAND, (int)PX(BRAND_X) + HUD_W_PROSPERO, (int)PY(TOP_MID), "Cast",
                       (struct color){0.72f, 0.38f, 0.98f}, (struct color){0.18f, 0.76f, 1.0f});
    divider(&c, PX(TOP_DIV1), PY(TOP_MID), 17);
    divider(&c, PX(TOP_DIV2), PY(TOP_MID), 17);

    /* Timer pill, flush with the deck's right edge */
    draw_rbox_glass(&c, PX(TIMER_X), PY(TOP_Y + 3), TIMER_W, TOP_H - 6, (TOP_H - 6) * 0.5f, 0.06f, 0.06f, 0.13f,
                    0.90f, 0.24f, 0.28f, 0.46f, 0.34f, 0.26f, 0.48f, 1.0f, 4.0f);
    float cx = PX(TIMER_ICON_X), cy = PY(TOP_MID);
    draw_ring(&c, cx, cy, 12.0f, 2.2f, 0.92f, 0.94f, 1.0f, 1.0f);
    draw_line(&c, cx, cy, cx, cy - 7, 2.2f, 0.92f, 0.94f, 1.0f, 1.0f);
    draw_line(&c, cx, cy, cx + 6, cy, 2.2f, 0.92f, 0.94f, 1.0f, 1.0f);

    /* The deck: cyan to violet glowing edge */
    draw_rbox_glass(&c, PX(DECK_X), PY(DECK_Y), DECK_W, DECK_H, 30, 0.04f, 0.05f, 0.16f, 0.90f,
                    0.10f, 0.74f, 1.0f, 0.74f, 0.26f, 1.0f, 2.0f, 14.0f);

    /* Status bar */
    draw_rbox_glass(&c, PX(DECK_X), PY(BAR_Y), DECK_W, BAR_H, 30, 0.05f, 0.06f, 0.15f, 0.92f,
                    0.12f, 0.34f, 0.58f, 0.34f, 0.20f, 0.52f, 1.0f, 3.0f);
    divider(&c, PX(BAR_DIV1), PY(BAR_MID), 27);
    divider(&c, PX(BAR_DIV2), PY(BAR_MID), 27);
    divider(&c, PX(BAR_DIV3), PY(BAR_MID), 27);
    /* YouTube badge */
    float bx = PX(YT_ICON_X), by = PY(BAR_MID) - 19;
    fill_rbox(&c, bx, by, 54, 38, 10, 0.93f, 0.05f, 0.08f, 1.0f);
    for (int y = -8; y <= 8; y++) {
        int tip = (int)((1.0f - fabsf((float)y) / 9.0f) * 15.0f);
        for (int x = 0; x <= tip; x++) blend_px(&c, (int)bx + 21 + x, (int)by + 19 + y, 1, 1, 1, 1);
    }
    /* Signal bars */
    for (int i = 0; i < 4; i++) {
        float h = 8.0f + (float)i * 5.0f;
        fill_rbox(&c, PX(SIGNAL_X) + (float)i * 8, PY(RATE_MID) + 11 - h, 5, h, 1.5f, 0.76f, 0.79f, 0.94f, 1.0f);
    }
    /* Film strip */
    float vx = PX(VIDEO_ICON_X), vy = PY(BAR_MID) - 19;
    fill_rbox(&c, vx, vy, 48, 38, 6, 0.04f, 0.82f, 0.94f, 1.0f);
    for (int i = 0; i < 4; i++) {
        fill_rbox(&c, vx + 4, vy + 4 + (float)i * 8.5f, 5, 5, 1, 0.05f, 0.08f, 0.18f, 1.0f);
        fill_rbox(&c, vx + 39, vy + 4 + (float)i * 8.5f, 5, 5, 1, 0.05f, 0.08f, 0.18f, 1.0f);
    }
    for (int y = -9; y <= 9; y++) {
        int tip = (int)((1.0f - fabsf((float)y) / 10.0f) * 14.0f);
        for (int x = 0; x <= tip; x++) blend_px(&c, (int)vx + 19 + x, (int)vy + 19 + y, 0.05f, 0.08f, 0.18f, 1.0f);
    }
    draw_text(&c, HUD_FACE_STATUS, (int)PX(VIDEO_TEXT_X), (int)PY(BAR_MID), "VP9 Ring", WHITE);
    /* Waveform */
    static const float wave[7] = {10, 22, 38, 18, 30, 20, 8};
    for (int i = 0; i < 7; i++)
        fill_rbox(&c, PX(AUDIO_ICON_X) + (float)i * 7, PY(BAR_MID) - wave[i] * 0.5f, 4, wave[i], 2,
                  0.70f, 0.38f, 0.98f, 1.0f);
    draw_text(&c, HUD_FACE_STATUS, (int)PX(AUDIO_TEXT_X), (int)PY(BAR_MID), "Opus 48k", WHITE);

    /* Hints capsule; the third hint is written live, as the shortcut can be changed. */
    draw_rbox_glass(&c, PX(HINT_X), PY(HINT_Y), HINT_W, HINT_H, HINT_H * 0.5f, 0.05f, 0.06f, 0.13f, 0.90f,
                    0.20f, 0.24f, 0.40f, 0.24f, 0.20f, 0.40f, 1.0f, 3.0f);
    float mid = PY(HINT_Y) + HINT_H * 0.5f, at = PX(HINT_X) + HINT_PAD;
    float r = HINT_ICON * 0.5f, ox = at + r;
    draw_ring(&c, ox, mid, r - 1, 2.0f, 0.36f, 0.62f, 1.0f, 1.0f);
    draw_line(&c, ox - 4, mid - 4, ox + 4, mid + 4, 2.0f, 0.36f, 0.62f, 1.0f, 1.0f);
    draw_line(&c, ox + 4, mid - 4, ox - 4, mid + 4, 2.0f, 0.36f, 0.62f, 1.0f, 1.0f);
    at += HINT_ICON + HINT_GAP;
    draw_text(&c, HUD_FACE_BODY, (int)at, (int)mid, "Select", SOFT);
    at += HUD_W_SELECT + HINT_SEP;
    divider(&c, at, mid, 12);
    at += 1 + HINT_SEP;
    ox = at + r;
    draw_ring(&c, ox, mid, r - 1, 2.0f, 0.95f, 0.30f, 0.36f, 1.0f);
    draw_ring(&c, ox, mid, r - 6, 2.0f, 0.95f, 0.30f, 0.36f, 1.0f);
    at += HINT_ICON + HINT_GAP;
    draw_text(&c, HUD_FACE_BODY, (int)at, (int)mid, "Back", SOFT);
    at += HUD_W_BACK + HINT_SEP;
    divider(&c, at, mid, 12);
#undef PX
#undef PY
    return finish(dir, "hud_bg", &c);
}

static int gen_card(const char *dir, const char *name, int kind) {
    struct canvas c = canvas_new(TILE_W + 2 * TILE_GLOW, TILE_H + 2 * TILE_GLOW);
    if (!c.px) return -1;
    float g = TILE_GLOW, w = TILE_W, h = TILE_H;
    if (kind == 1) { /* selected: bright blue, light blue edge, a lit strip below */
        draw_rbox_glass(&c, g, g, w, h, 20, 0.07f, 0.24f, 0.72f, 0.96f,
                        0.42f, 0.82f, 1.0f, 0.40f, 0.56f, 1.0f, 2.5f, 10.0f);
        fill_rbox(&c, g + w * 0.25f, g + h - 3, w * 0.5f, 4, 2, 0.45f, 0.90f, 1.0f, 1.0f);
    } else if (kind == 2) { /* waiting for the second press */
        draw_rbox_glass(&c, g, g, w, h, 20, 0.36f, 0.22f, 0.05f, 0.95f,
                        1.0f, 0.78f, 0.22f, 0.96f, 0.52f, 0.16f, 2.5f, 10.0f);
    } else if (kind == 3) { /* Quit: violet tint */
        draw_rbox_glass(&c, g, g, w, h, 20, 0.20f, 0.11f, 0.40f, 0.86f,
                        0.30f, 0.24f, 0.55f, 0.52f, 0.24f, 0.72f, 1.0f, 0.0f);
    } else {
        draw_rbox_glass(&c, g, g, w, h, 20, 0.13f, 0.14f, 0.29f, 0.86f,
                        0.24f, 0.27f, 0.47f, 0.28f, 0.26f, 0.47f, 1.0f, 0.0f);
    }
    return finish(dir, name, &c);
}

static int gen_icon(const char *dir, const char *name, int kind) {
    struct canvas c = canvas_new(ICON_SIZE, ICON_SIZE);
    if (!c.px) return -1;
#define S(v) ((float)(v) * (ICON_SIZE / 80.0f))
#define BOX(x, y, w, h, rad) fill_rbox(&c, S(x), S(y), S(w), S(h), S(rad), 0.86f, 0.87f, 1.0f, 1.0f)
#define HOLE(x, y, w, h, rad) fill_rbox(&c, S(x), S(y), S(w), S(h), S(rad), 0.12f, 0.16f, 0.30f, 1.0f)
    if (kind == 0) {
        BOX(14, 14, 52, 52, 8);
    } else if (kind == 1) {
        for (int py = (int)S(14); py <= (int)S(66); py++) {
            float t = fabsf((float)py - S(40)) / S(26);
            for (int px = (int)S(22); px <= (int)(S(22) + (1.0f - t) * S(44)); px++)
                blend_px(&c, px, py, 0.86f, 0.87f, 1.0f, 1.0f);
        }
    } else if (kind == 2) {
        BOX(18, 12, 16, 56, 5);
        BOX(46, 12, 16, 56, 5);
    } else if (kind == 3) {
        draw_ring(&c, S(40), S(28), S(15), S(7), 0.86f, 0.87f, 1.0f, 1.0f);
        BOX(14, 32, 52, 40, 8);
        draw_circle(&c, S(40), S(50), S(5.5f), 0.12f, 0.16f, 0.30f, 1.0f);
        HOLE(37.5f, 51, 5, 11, 2);
    } else if (kind == 4) {
        BOX(8, 8, 28, 28, 3); HOLE(14, 14, 16, 16, 1); BOX(18, 18, 8, 8, 1);
        BOX(44, 8, 28, 28, 3); HOLE(50, 14, 16, 16, 1); BOX(54, 18, 8, 8, 1);
        BOX(8, 44, 28, 28, 3); HOLE(14, 50, 16, 16, 1); BOX(18, 54, 8, 8, 1);
        BOX(44, 44, 10, 10, 1); BOX(62, 44, 10, 10, 1); BOX(53, 53, 10, 10, 1);
        BOX(44, 62, 10, 10, 1); BOX(62, 62, 10, 10, 1);
    } else if (kind == 5) {
        BOX(10, 48, 16, 22, 5);
        BOX(32, 28, 16, 42, 5);
        BOX(54, 10, 16, 60, 5);
    } else {
        draw_ring(&c, S(40), S(43), S(26), S(7), 0.86f, 0.87f, 1.0f, 1.0f);
        for (int py = 0; py <= (int)S(34); py++)
            for (int px = (int)S(29); px <= (int)S(51); px++) memset(c.px + (py * ICON_SIZE + px) * 4, 0, 4);
        draw_line(&c, S(40), S(10), S(40), S(40), S(7), 0.86f, 0.87f, 1.0f, 1.0f);
    }
#undef S
#undef BOX
#undef HOLE
    return finish(dir, name, &c);
}

static int gen_dot(const char *dir, const char *name, float r, float g, float b) {
    struct canvas c = canvas_new(DOT_SIZE, DOT_SIZE);
    if (!c.px) return -1;
    draw_circle(&c, DOT_SIZE * 0.5f, DOT_SIZE * 0.5f, DOT_SIZE * 0.5f - 1, r, g, b, 1.0f);
    return finish(dir, name, &c);
}

static int gen_output(const char *dir, const char *name, const char *kind) {
    struct canvas c = canvas_new(HUD_W_YOUTUBE + text_width(HUD_FACE_THIN, kind) + 4, HUD_H_BRAND);
    if (!c.px) return -1;
    draw_text(&c, HUD_FACE_BRAND, 2, HUD_H_BRAND / 2, "YouTube", WHITE);
    draw_text(&c, HUD_FACE_THIN, 2 + HUD_W_YOUTUBE, HUD_H_BRAND / 2, kind, SOFT);
    return finish(dir, name, &c);
}

static int gen_plate(const char *dir, const char *name, int h, float rad, float r, float g, float b) {
    struct canvas c = canvas_new(DECK_W, h);
    if (!c.px) return -1;
    draw_rbox_glass(&c, 0, 0, DECK_W, (float)h, rad, r, g, b, 1.0f, 0.24f, 0.60f, 1.0f, 0.62f, 0.34f, 1.0f, 1.5f, 0.0f);
    return finish(dir, name, &c);
}

static int gen_glyphs(const char *dir) {
    for (int face = 0; face < HUD_LIVE_FACES; face++) {
        struct color color = face == HUD_FACE_SMALL ? GREY : WHITE;
        for (int g = 0; g < HUD_GLYPHS; g++) {
            struct canvas c = canvas_new(HUD_FONT[face].w[g], HUD_FONT[face].height);
            if (!c.px) return -1;
            draw_glyph(&c, face, g, 0, 0, color, color, 0, 0);
            char name[32];
            snprintf(name, sizeof name, "hud_g%d_%d", face, g);
            if (finish(dir, name, &c)) return -1;
        }
    }
    return 0;
}

int hud_gfx_generate(const char *dir) {
    static const char *const ICONS[7] = {"hud_ico_stop", "hud_ico_play", "hud_ico_pause", "hud_ico_lock",
                                         "hud_ico_qr", "hud_ico_stat", "hud_ico_power"};
    if (gen_bg(dir) || gen_card(dir, "hud_card_idle", 0) || gen_card(dir, "hud_card_sel", 1) ||
        gen_card(dir, "hud_card_conf", 2) || gen_card(dir, "hud_card_quit", 3))
        return -1;
    for (int i = 0; i < 7; i++)
        if (gen_icon(dir, ICONS[i], i)) return -1;
    if (gen_dot(dir, "hud_dot_green", 0.13f, 0.92f, 0.50f) || gen_dot(dir, "hud_dot_amber", 0.96f, 0.64f, 0.08f) ||
        gen_dot(dir, "hud_dot_red", 0.94f, 0.26f, 0.28f) || gen_dot(dir, "hud_dot_gray", 0.50f, 0.56f, 0.72f))
        return -1;
    if (gen_output(dir, "hud_yt_dash", "DASH") || gen_output(dir, "hud_yt_rtmp", "RTMP") ||
        gen_plate(dir, "hud_banner", BANNER_H, BANNER_H * 0.5f, 0.10f, 0.16f, 0.38f) ||
        gen_plate(dir, "hud_sub", SUB_H, 30, 0.05f, 0.06f, 0.16f))
        return -1;
    return gen_glyphs(dir);
}
