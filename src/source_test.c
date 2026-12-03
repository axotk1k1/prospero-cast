/* Test signal: colour bars with a block moving along the bottom, silent sound.
 * A minimal H.264 baseline writer using only raw (I_PCM), predicted and skipped
 * macroblocks, so it needs almost no CPU or memory. Filler NAL units pad each frame to
 * the preset's bitrate, which makes the stream a real test of the uplink. */
#include "source.h"
#include <stdlib.h>
#include <string.h>

#define AUDIO_KBPS 2 /* silent AAC frames are tiny */
#define SQUARE 3     /* side of the moving block, in macroblocks */

struct source {
    int width, height, mbw, mbh, fps, kbps, level;
    unsigned frame, since_key, idr_id;
    int square_x;
    uint8_t sps[64], pps[16];
    size_t sps_len, pps_len;
    uint8_t raw[64 * 1024]; /* one slice before escaping */
};

struct bits { uint8_t *p; size_t max, len; unsigned acc, n; int overflow; };
static void bit(struct bits *b, unsigned v) {
    b->acc = b->acc << 1 | (v & 1);
    if (++b->n == 8) {
        if (b->len < b->max) b->p[b->len++] = (uint8_t)b->acc;
        else b->overflow = 1;
        b->n = b->acc = 0;
    }
}
static void put_bits(struct bits *b, uint32_t v, int n) { while (n--) bit(b, v >> n); }
static void ue(struct bits *b, uint32_t v) {
    int n = 0;
    v++;
    while (v >> n) n++;
    put_bits(b, 0, n - 1);
    put_bits(b, v, n);
}
static void trailing(struct bits *b) {
    bit(b, 1);
    while (b->n) bit(b, 0);
}

/* NAL header plus payload with emulation prevention. */
static size_t nal(uint8_t *out, size_t max, uint8_t header, const uint8_t *in, size_t n) {
    size_t at = 0, zeros = 0;
    if (!max) return 0;
    out[at++] = header;
    for (size_t i = 0; i < n; i++) {
        if (at + 2 > max) return 0;
        if (zeros >= 2 && in[i] <= 3) { out[at++] = 3; zeros = 0; }
        out[at++] = in[i];
        zeros = in[i] ? 0 : zeros + 1;
    }
    return at;
}

static void make_headers(struct source *s) {
    uint8_t raw[64];
    struct bits b = {raw, sizeof raw, 0, 0, 0, 0};
    put_bits(&b, 66, 8);   /* baseline */
    put_bits(&b, 0xC0, 8); /* constrained baseline */
    put_bits(&b, (uint32_t)s->level, 8);
    ue(&b, 0);             /* sps id */
    ue(&b, 0);             /* log2_max_frame_num - 4 */
    ue(&b, 2);             /* picture order follows decoding order */
    ue(&b, 1);             /* one reference frame */
    bit(&b, 0);
    ue(&b, (uint32_t)s->mbw - 1);
    ue(&b, (uint32_t)s->mbh - 1);
    bit(&b, 1);            /* frames only */
    bit(&b, 1);
    int crop_x = s->mbw * 16 - s->width, crop_y = s->mbh * 16 - s->height;
    bit(&b, crop_x || crop_y);
    if (crop_x || crop_y) { ue(&b, 0); ue(&b, (uint32_t)crop_x / 2); ue(&b, 0); ue(&b, (uint32_t)crop_y / 2); }
    bit(&b, 1);            /* VUI */
    put_bits(&b, 0, 4);    /* no aspect, overscan, signal type, chroma location */
    bit(&b, 1);            /* timing */
    put_bits(&b, 1, 32);
    put_bits(&b, (uint32_t)s->fps * 2, 32);
    bit(&b, 1);
    put_bits(&b, 0, 3);    /* no HRD, no picture structure */
    bit(&b, 1);            /* restrictions: no reordering */
    bit(&b, 1);
    ue(&b, 0); ue(&b, 0); ue(&b, 10); ue(&b, 10); ue(&b, 0); ue(&b, 1);
    trailing(&b);
    s->sps_len = nal(s->sps, sizeof s->sps, 0x67, raw, b.len);

    struct bits p = {raw, sizeof raw, 0, 0, 0, 0};
    ue(&p, 0); ue(&p, 0);
    bit(&p, 0); bit(&p, 0);          /* CAVLC */
    ue(&p, 0); ue(&p, 0); ue(&p, 0);
    put_bits(&p, 0, 3);
    ue(&p, 0); ue(&p, 0); ue(&p, 0); /* signed zeros */
    bit(&p, 1);                      /* deblocking control in slices */
    bit(&p, 0); bit(&p, 0);
    trailing(&p);
    s->pps_len = nal(s->pps, sizeof s->pps, 0x68, raw, p.len);
}

static const uint8_t BARS[8][3] = { /* Y, Cb, Cr: 75 % colour bars and black */
    {180, 128, 128}, {162, 44, 142}, {131, 156, 44}, {112, 72, 58},
    {84, 184, 198},  {65, 100, 212}, {35, 212, 114}, {16, 128, 128}};
static int bar(const struct source *s, int x) { return x * 8 / s->mbw; }

static void pcm(struct bits *b, unsigned mb_type, const uint8_t c[3]) {
    ue(b, mb_type);
    while (b->n) bit(b, 0);
    for (int i = 0; i < 384; i++) put_bits(b, c[i < 256 ? 0 : i < 320 ? 1 : 2], 8);
}

/* Key frame: the first macroblock of each bar is raw; the rest of the top row predicts
 * from the left and every other row from above. */
static void key_slice(struct source *s, struct bits *b) {
    ue(b, 0); ue(b, 7); ue(b, 0);
    put_bits(b, 0, 4);
    ue(b, s->idr_id & 1);
    bit(b, 0); bit(b, 0);
    ue(b, 0); /* qp delta */
    ue(b, 1); /* no deblocking */
    for (int y = 0; y < s->mbh; y++)
        for (int x = 0; x < s->mbw; x++) {
            int left_raw_here = !y && (!x || bar(s, x) != bar(s, x - 1));
            if (left_raw_here) { pcm(b, 25, BARS[bar(s, x)]); continue; }
            ue(b, y ? 1 : 2);        /* I_16x16: vertical or horizontal, no residual */
            ue(b, y ? 2 : 1);        /* chroma prediction to match */
            ue(b, 0);                /* qp delta */
            /* Empty luma DC block: its code depends on raw neighbours. */
            int raw_left = !y && x && (x == 1 || bar(s, x - 1) != bar(s, x - 2));
            int raw_top = y == 1 && (!x || bar(s, x) != bar(s, x - 1));
            if (raw_left || raw_top) put_bits(b, 3, 6);
            else bit(b, 1);
        }
}

static void next_slice(struct source *s, struct bits *b, int square_x) {
    static const uint8_t white[3] = {235, 128, 128};
    ue(b, 0); ue(b, 5); ue(b, 0);
    put_bits(b, s->since_key & 15, 4);
    bit(b, 0); bit(b, 0); bit(b, 0);
    ue(b, 0);
    ue(b, 1);
    uint32_t skip = 0;
    for (int y = 0; y < s->mbh; y++)
        for (int x = 0; x < s->mbw; x++) {
            int row = y >= s->mbh - SQUARE - 1 && y < s->mbh - 1;
            int now = row && x >= square_x && x < square_x + SQUARE;
            int before = row && x >= s->square_x && x < s->square_x + SQUARE;
            if (now == before) { skip++; continue; }
            ue(b, skip);
            skip = 0;
            pcm(b, 30, now ? white : BARS[bar(s, x)]);
        }
    if (skip) ue(b, skip);
}

struct source *source_open(int width, int height, int fps, int kbps, int level) {
    struct source *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->width = width; s->height = height; s->fps = fps; s->kbps = kbps; s->level = level;
    s->mbw = (width + 15) / 16;
    s->mbh = (height + 15) / 16;
    s->square_x = -SQUARE;
    make_headers(s);
    return s;
}
const char *source_name(void) { return "test"; }
enum source_codec source_codec(void) { return SOURCE_H264; }

size_t source_video_config(const struct source *s, uint8_t *out, size_t max) {
    size_t need = 11 + s->sps_len + s->pps_len, n = 0;
    if (need > max) return 0;
    out[n++] = 1; out[n++] = s->sps[1]; out[n++] = s->sps[2]; out[n++] = s->sps[3];
    out[n++] = 0xFF; out[n++] = 0xE1;
    out[n++] = 0; out[n++] = (uint8_t)s->sps_len;
    memcpy(out + n, s->sps, s->sps_len); n += s->sps_len;
    out[n++] = 1; out[n++] = 0; out[n++] = (uint8_t)s->pps_len;
    memcpy(out + n, s->pps, s->pps_len); n += s->pps_len;
    return n;
}

static void length_prefix(uint8_t *p, size_t n) {
    p[0] = (uint8_t)(n >> 24); p[1] = (uint8_t)(n >> 16); p[2] = (uint8_t)(n >> 8); p[3] = (uint8_t)n;
}

size_t source_video(struct source *s, int force_key, uint8_t *out, size_t max, int *is_key) {
    int key = force_key || !s->frame || s->since_key + 1 >= (unsigned)s->fps * 2;
    struct bits b = {s->raw, sizeof s->raw, 0, 0, 0, 0};
    /* The block crosses the picture once in four seconds. */
    int span = s->mbw - SQUARE;
    int x = (int)((uint64_t)s->frame * (unsigned)span / ((unsigned)s->fps * 4) % (unsigned)span);
    if (key) {
        s->since_key = 0;
        s->idr_id++;
        key_slice(s, &b);
        s->square_x = -SQUARE; /* a key frame has no block; the next frame draws it */
    } else {
        s->since_key++;
        next_slice(s, &b, x);
        s->square_x = x;
    }
    trailing(&b);
    if (b.overflow || max < 8) return 0;
    size_t n = nal(out + 4, max - 4, key ? 0x65 : 0x41, s->raw, b.len);
    if (!n) return 0;
    length_prefix(out, n);
    n += 4;
    size_t target = (size_t)(s->kbps - AUDIO_KBPS) * 125 / (unsigned)s->fps;
    if (target > max) target = max;
    if (target > n + 8) {
        size_t filler = target - n - 4; /* header, 0xFF run, stop byte */
        length_prefix(out + n, filler);
        out[n + 4] = 0x0C;
        memset(out + n + 5, 0xFF, filler - 2);
        out[n + 4 + filler - 1] = 0x80;
        n = target;
    }
    s->frame++;
    *is_key = key;
    return n;
}

size_t source_audio_config(uint8_t *out, size_t max) {
    if (max < 2) return 0;
    out[0] = 0x11; out[1] = 0x90; /* AAC-LC, 48 kHz, stereo */
    return 2;
}
size_t source_audio(uint8_t *out, size_t max) {
    static const uint8_t silence[] = {0x21, 0x10, 0x04, 0x60, 0x8C, 0x1C};
    if (max < sizeof silence) return 0;
    memcpy(out, silence, sizeof silence);
    return sizeof silence;
}
void source_close(struct source *s) { free(s); }
