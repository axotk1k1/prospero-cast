/* Anti-aliased 2D SDF renderer + minimal stored-block PNG writer for the ProsperoCast HUD.
 * Reproduces the rounded dark-glass pills, cyan-to-purple glowing deck border, glowing blue
 * active card, and crisp vector icons from dump_work/overlay_mockup.jpg.
 *
 * Copyright (C) 2026 ProsperoCast. GPL-3.0-or-later. */
#include "hud_gfx.h"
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
static int gen_bg(const char *path) {
    /* Canvas covers x=196..1724 (w=1528), y=156..806 (h=650) in 1920x1080 space. */
    struct canvas c = canvas_new(1528, 650);
    if (!c.px) return -1;

    /* 1. Top-left pill (x=24, y=20, w=820, h=76, rx=38) */
    draw_rbox_glass(&c, 24, 20, 820, 76, 38,
                    0.05f, 0.07f, 0.14f, 0.88f,
                    0.22f, 0.30f, 0.48f, 0.28f, 0.25f, 0.45f, 1.5f, 6.0f);
    /* Broadcast icon ((•)) at (68, 58) */
    draw_circle(&c, 68, 58, 6.0f, 0.35f, 0.78f, 1.0f, 1.0f);
    draw_ring(&c, 68, 58, 14.0f, 2.6f, 0.20f, 0.72f, 1.0f, 0.90f);
    draw_ring(&c, 68, 58, 22.0f, 2.4f, 0.65f, 0.35f, 0.98f, 0.85f);
    /* Vertical dividers in top-left pill */
    draw_line(&c, 338, 36, 338, 80, 1.5f, 0.55f, 0.65f, 0.85f, 0.35f);
    draw_line(&c, 534, 36, 534, 80, 1.5f, 0.55f, 0.65f, 0.85f, 0.35f);

    /* 2. Top-right timer pill (x=1244, y=20, w=260, h=76, rx=38) */
    draw_rbox_glass(&c, 1244, 20, 260, 76, 38,
                    0.05f, 0.07f, 0.14f, 0.88f,
                    0.22f, 0.30f, 0.48f, 0.35f, 0.28f, 0.52f, 1.5f, 6.0f);
    /* Clock icon at (1286, 58) */
    draw_ring(&c, 1286, 58, 14.0f, 2.4f, 0.88f, 0.92f, 1.0f, 0.95f);
    draw_line(&c, 1286, 58, 1286, 49, 2.2f, 0.88f, 0.92f, 1.0f, 0.95f);
    draw_line(&c, 1286, 58, 1293, 62, 2.2f, 0.88f, 0.92f, 1.0f, 0.95f);

    /* 3. Main card deck with cyan -> purple glowing neon border (x=24, y=126, w=1480, h=272, rx=28) */
    draw_rbox_glass(&c, 24, 126, 1480, 272, 28,
                    0.06f, 0.09f, 0.19f, 0.84f,
                    0.08f, 0.72f, 1.0f, 0.68f, 0.28f, 0.98f, 3.0f, 16.0f);

    /* 4. Bottom status bar pill (x=24, y=432, w=1480, h=90, rx=45) */
    draw_rbox_glass(&c, 24, 432, 1480, 90, 45,
                    0.05f, 0.08f, 0.16f, 0.88f,
                    0.18f, 0.30f, 0.52f, 0.36f, 0.24f, 0.50f, 1.6f, 8.0f);
    /* Red YouTube play badge */
    draw_rbox_glass(&c, 66, 455, 62, 44, 11,
                    0.90f, 0.10f, 0.14f, 1.0f,
                    1.0f, 0.25f, 0.25f, 0.90f, 0.10f, 0.14f, 0.0f, 0.0f);
    /* White play triangle inside YouTube badge */
    for (int py = 466; py <= 488; py++) {
        float t = fabsf((float)py - 477.0f) / 11.0f;
        int rx = 90 + (int)((1.0f - t) * 16.0f);
        for (int px = 90; px <= rx; px++) blend_px(&c, px, py, 1.0f, 1.0f, 1.0f, 1.0f);
    }
    draw_line(&c, 396, 450, 396, 504, 1.5f, 0.55f, 0.65f, 0.85f, 0.35f);
    /* Signal bars icon next to bitrate (shifted right for YouTube DASH breathing room) */
    for (int b = 0; b < 4; b++) {
        float bh = 10.0f + (float)b * 6.0f;
        draw_rbox_glass(&c, 454.0f + (float)b * 9.0f, 492.0f - bh, 5.0f, bh, 2.0f,
                        0.78f, 0.85f, 0.96f, 0.95f, 0.78f, 0.85f, 0.96f, 0.78f, 0.85f, 0.96f, 0, 0);
    }
    draw_line(&c, 728, 450, 728, 504, 1.5f, 0.55f, 0.65f, 0.85f, 0.35f);
    /* Cyan VP9 filmstrip icon */
    draw_rbox_glass(&c, 774, 458, 48, 38, 6,
                    0.06f, 0.76f, 0.96f, 0.95f, 0.25f, 0.90f, 1.0f, 0.06f, 0.76f, 0.96f, 0, 0);
    for (int py = 468; py <= 486; py++) {
        float t = fabsf((float)py - 477.0f) / 9.0f;
        int rx = 793 + (int)((1.0f - t) * 12.0f);
        for (int px = 793; px <= rx; px++) blend_px(&c, px, py, 0.05f, 0.08f, 0.16f, 1.0f);
    }
    /* Purple Opus waveform icon */
    static const float wave[5] = {12, 26, 36, 22, 14};
    for (int b = 0; b < 5; b++) {
        draw_rbox_glass(&c, 1118.0f + (float)b * 9.0f, 477.0f - wave[b] * 0.5f, 5.0f, wave[b], 2.5f,
                        0.68f, 0.35f, 0.98f, 0.96f, 0.68f, 0.35f, 0.98f, 0.68f, 0.35f, 0.98f, 0, 0);
    }

    /* 5. Bottom key hints pill (wider: x=244, y=566, w=1040, h=58, rx=29) */
    draw_rbox_glass(&c, 244, 566, 1040, 58, 29,
                    0.05f, 0.07f, 0.13f, 0.86f,
                    0.22f, 0.28f, 0.42f, 0.28f, 0.24f, 0.42f, 1.3f, 4.0f);
    /* Blue X circle */
    draw_ring(&c, 294, 595, 13.0f, 2.2f, 0.35f, 0.65f, 1.0f, 0.95f);
    draw_line(&c, 288, 589, 300, 601, 2.2f, 0.35f, 0.65f, 1.0f, 0.95f);
    draw_line(&c, 300, 589, 288, 601, 2.2f, 0.35f, 0.65f, 1.0f, 0.95f);
    /* Red O circle */
    draw_ring(&c, 472, 595, 13.0f, 2.2f, 0.95f, 0.32f, 0.36f, 0.95f);
    draw_ring(&c, 472, 595, 7.0f, 2.0f, 0.95f, 0.32f, 0.36f, 0.95f);

    int err = save_png(path, &c);
    canvas_free(&c);
    return err;
}

static int gen_card(const char *path, int kind) {
    /* 236x230 with 10px glow margin around 216x210 rounded card */
    struct canvas c = canvas_new(236, 230);
    if (!c.px) return -1;
    if (kind == 1) { /* Selected: glowing blue card */
        draw_rbox_glass(&c, 10, 10, 216, 210, 22,
                        0.10f, 0.28f, 0.68f, 0.92f,
                        0.28f, 0.78f, 1.0f, 0.38f, 0.56f, 1.0f, 3.0f, 10.0f);
    } else if (kind == 2) { /* Confirm: glowing amber card */
        draw_rbox_glass(&c, 10, 10, 216, 210, 22,
                        0.36f, 0.22f, 0.05f, 0.94f,
                        1.0f, 0.76f, 0.20f, 0.96f, 0.48f, 0.14f, 3.0f, 10.0f);
    } else { /* Idle: dark translucent slate card */
        draw_rbox_glass(&c, 10, 10, 216, 210, 22,
                        0.11f, 0.14f, 0.25f, 0.78f,
                        0.26f, 0.32f, 0.48f, 0.32f, 0.28f, 0.48f, 1.5f, 0.0f);
    }
    int err = save_png(path, &c);
    canvas_free(&c);
    return err;
}

static int gen_icon(const char *path, int kind) {
    /* 80x80 crisp white vector icon */
    struct canvas c = canvas_new(80, 80);
    if (!c.px) return -1;
    if (kind == 0) { /* Stop square (rounded) */
        draw_rbox_glass(&c, 16, 16, 48, 48, 8, 0.96f, 0.98f, 1.0f, 1.0f, 1, 1, 1, 1, 1, 1, 0, 0);
    } else if (kind == 1) { /* Play triangle */
        for (int py = 16; py <= 64; py++) {
            float t = fabsf((float)py - 40.0f) / 24.0f;
            int rx = 22 + (int)((1.0f - t) * 40.0f);
            for (int px = 22; px <= rx; px++) blend_px(&c, px, py, 0.96f, 0.98f, 1.0f, 1.0f);
        }
    } else if (kind == 2) { /* Pause bars */
        draw_rbox_glass(&c, 20, 16, 14, 48, 4, 0.95f, 0.97f, 1.0f, 1.0f, 1, 1, 1, 1, 1, 1, 0, 0);
        draw_rbox_glass(&c, 46, 16, 14, 48, 4, 0.95f, 0.97f, 1.0f, 1.0f, 1, 1, 1, 1, 1, 1, 0, 0);
    } else if (kind == 3) { /* Padlock */
        draw_ring(&c, 40, 30, 13.0f, 5.5f, 0.92f, 0.95f, 1.0f, 1.0f);
        draw_rbox_glass(&c, 18, 34, 44, 32, 7, 0.92f, 0.95f, 1.0f, 1.0f, 1, 1, 1, 1, 1, 1, 0, 0);
        draw_circle(&c, 40, 49, 4.5f, 0.12f, 0.16f, 0.28f, 1.0f);
    } else if (kind == 4) { /* QR matrix */
        draw_rbox_glass(&c, 12, 12, 22, 22, 3, 0.95f, 0.97f, 1.0f, 1.0f, 1, 1, 1, 1, 1, 1, 0, 0);
        draw_rbox_glass(&c, 17, 17, 12, 12, 2, 0.12f, 0.16f, 0.28f, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0);
        draw_rbox_glass(&c, 46, 12, 22, 22, 3, 0.95f, 0.97f, 1.0f, 1.0f, 1, 1, 1, 1, 1, 1, 0, 0);
        draw_rbox_glass(&c, 51, 17, 12, 12, 2, 0.12f, 0.16f, 0.28f, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0);
        draw_rbox_glass(&c, 12, 46, 22, 22, 3, 0.95f, 0.97f, 1.0f, 1.0f, 1, 1, 1, 1, 1, 1, 0, 0);
        draw_rbox_glass(&c, 17, 51, 12, 12, 2, 0.12f, 0.16f, 0.28f, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0);
        draw_rbox_glass(&c, 46, 46, 10, 10, 2, 0.95f, 0.97f, 1.0f, 1.0f, 1, 1, 1, 1, 1, 1, 0, 0);
        draw_rbox_glass(&c, 58, 58, 10, 10, 2, 0.95f, 0.97f, 1.0f, 1.0f, 1, 1, 1, 1, 1, 1, 0, 0);
        draw_rbox_glass(&c, 36, 36, 8, 8, 2, 0.95f, 0.97f, 1.0f, 1.0f, 1, 1, 1, 1, 1, 1, 0, 0);
    } else if (kind == 5) { /* Telemetry 3 bars */
        draw_rbox_glass(&c, 16, 44, 12, 22, 3, 0.95f, 0.97f, 1.0f, 1.0f, 1, 1, 1, 1, 1, 1, 0, 0);
        draw_rbox_glass(&c, 34, 30, 12, 36, 3, 0.95f, 0.97f, 1.0f, 1.0f, 1, 1, 1, 1, 1, 1, 0, 0);
        draw_rbox_glass(&c, 52, 16, 12, 50, 3, 0.95f, 0.97f, 1.0f, 1.0f, 1, 1, 1, 1, 1, 1, 0, 0);
    } else { /* Power symbol */
        draw_ring(&c, 40, 44, 21.0f, 5.0f, 0.95f, 0.97f, 1.0f, 1.0f);
        /* Top gap + vertical stem */
        for (int py = 14; py <= 32; py++)
            for (int px = 31; px <= 49; px++) {
                uint8_t *p = c.px + ((size_t)py * 80 + (size_t)px) * 4;
                p[0] = p[1] = p[2] = p[3] = 0;
            }
        draw_line(&c, 40, 14, 40, 38, 5.5f, 0.95f, 0.97f, 1.0f, 1.0f);
    }
    int err = save_png(path, &c);
    canvas_free(&c);
    return err;
}

static int gen_dot(const char *path, float r, float g, float b) {
    struct canvas c = canvas_new(24, 24);
    if (!c.px) return -1;
    draw_circle(&c, 12, 12, 8.5f, r, g, b, 1.0f);
    int err = save_png(path, &c);
    canvas_free(&c);
    return err;
}

int hud_gfx_generate(const char *dir) {
    char p[512];
    snprintf(p, sizeof p, "%s/hud_bg.png", dir);
    if (gen_bg(p)) return -1;
    snprintf(p, sizeof p, "%s/hud_card_idle.png", dir);
    if (gen_card(p, 0)) return -1;
    snprintf(p, sizeof p, "%s/hud_card_sel.png", dir);
    if (gen_card(p, 1)) return -1;
    snprintf(p, sizeof p, "%s/hud_card_conf.png", dir);
    if (gen_card(p, 2)) return -1;
    static const char *const INAMES[7] = {"stop", "play", "pause", "lock", "qr", "stat", "power"};
    for (int i = 0; i < 7; i++) {
        snprintf(p, sizeof p, "%s/hud_ico_%s.png", dir, INAMES[i]);
        if (gen_icon(p, i)) return -1;
    }
    snprintf(p, sizeof p, "%s/hud_dot_green.png", dir);
    if (gen_dot(p, 0.13f, 0.90f, 0.42f)) return -1;
    snprintf(p, sizeof p, "%s/hud_dot_amber.png", dir);
    if (gen_dot(p, 0.96f, 0.62f, 0.05f)) return -1;
    snprintf(p, sizeof p, "%s/hud_dot_red.png", dir);
    if (gen_dot(p, 0.94f, 0.26f, 0.26f)) return -1;
    snprintf(p, sizeof p, "%s/hud_dot_gray.png", dir);
    if (gen_dot(p, 0.48f, 0.56f, 0.70f)) return -1;
    return 0;
}
