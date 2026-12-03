#include "webm.h"
#include <string.h>

/* EBML: an element is its ID, a variable length size and the payload. */
static size_t id_bytes(uint8_t *out, uint32_t id) {
    size_t n = id > 0xFFFFFF ? 4 : id > 0xFFFF ? 3 : id > 0xFF ? 2 : 1;
    for (size_t i = 0; i < n; i++) out[i] = (uint8_t)(id >> (8 * (n - 1 - i)));
    return n;
}
static size_t size_bytes(uint8_t *out, uint64_t size) {
    size_t n = 1;
    while (n < 8 && size >= (1ULL << (7 * n)) - 1) n++;
    uint64_t v = size | 1ULL << (7 * n);
    for (size_t i = 0; i < n; i++) out[i] = (uint8_t)(v >> (8 * (n - 1 - i)));
    return n;
}

struct writer { uint8_t *p; size_t n, max; };
static void raw(struct writer *w, const void *data, size_t n) {
    if (w->n <= w->max && n <= w->max - w->n) memcpy(w->p + w->n, data, n);
    w->n += n; /* past max: reported by the caller */
}
static void element(struct writer *w, uint32_t id, const void *data, size_t n) {
    uint8_t head[12];
    size_t used = id_bytes(head, id);
    used += size_bytes(head + used, n);
    raw(w, head, used);
    raw(w, data, n);
}
static void number(struct writer *w, uint32_t id, uint64_t value) {
    uint8_t b[8];
    size_t n = 1;
    while (n < 8 && value >> (8 * n)) n++;
    for (size_t i = 0; i < n; i++) b[i] = (uint8_t)(value >> (8 * (n - 1 - i)));
    element(w, id, b, n);
}
static void text(struct writer *w, uint32_t id, const char *s) { element(w, id, s, strlen(s)); }
static void real(struct writer *w, uint32_t id, double value) {
    uint64_t bits;
    memcpy(&bits, &value, 8);
    uint8_t b[8];
    for (int i = 0; i < 8; i++) b[i] = (uint8_t)(bits >> (8 * (7 - i)));
    element(w, id, b, 8);
}

size_t webm_init(uint8_t *out, size_t max, int width, int height) {
    uint8_t a[64], b[64], c[256];
    struct writer w = {out, 0, max};

    struct writer head = {c, 0, sizeof c};
    number(&head, 0x4286, 1); number(&head, 0x42F7, 1); /* EBML version, read version */
    number(&head, 0x42F2, 4); number(&head, 0x42F3, 8); /* maximum ID and size lengths */
    text(&head, 0x4282, "webm");
    number(&head, 0x4287, 4); number(&head, 0x4285, 2); /* document type versions */
    element(&w, 0x1A45DFA3, c, head.n);

    static const uint8_t segment[] = {0x18, 0x53, 0x80, 0x67, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    raw(&w, segment, sizeof segment); /* of unknown size: it never ends */

    struct writer info = {c, 0, sizeof c};
    number(&info, 0x2AD7B1, 1000000); /* one tick is a millisecond */
    text(&info, 0x4D80, "ProsperoCast");
    text(&info, 0x5741, "ProsperoCast");
    element(&w, 0x1549A966, c, info.n);

    struct writer tracks = {c, 0, sizeof c};
    struct writer video = {a, 0, sizeof a};
    number(&video, 0xB0, (uint64_t)width);
    number(&video, 0xBA, (uint64_t)height);
    struct writer entry = {b, 0, sizeof b};
    number(&entry, 0xD7, WEBM_VIDEO); number(&entry, 0x73C5, WEBM_VIDEO);
    number(&entry, 0x83, 1); /* video */
    text(&entry, 0x86, "V_VP9");
    element(&entry, 0xE0, a, video.n);
    element(&tracks, 0xAE, b, entry.n);

    static const uint8_t opus_head[19] = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, 2, 0, 0, 0x80, 0xBB, 0, 0, 0, 0, 0};
    struct writer audio = {a, 0, sizeof a};
    real(&audio, 0xB5, 48000.0);
    number(&audio, 0x9F, 2);
    entry.n = 0;
    number(&entry, 0xD7, WEBM_AUDIO); number(&entry, 0x73C5, WEBM_AUDIO);
    number(&entry, 0x83, 2); /* audio */
    text(&entry, 0x86, "A_OPUS");
    element(&entry, 0x63A2, opus_head, sizeof opus_head);
    number(&entry, 0x56BB, 80000000); /* seek pre-roll, ns */
    element(&entry, 0xE1, a, audio.n);
    element(&tracks, 0xAE, b, entry.n);
    element(&w, 0x1654AE6B, c, tracks.n);
    return w.n <= max ? w.n : 0;
}

size_t webm_cluster_head(uint8_t out[WEBM_CLUSTER_HEAD_MAX], uint64_t time, size_t blocks) {
    uint8_t t[16];
    struct writer stamp = {t, 0, sizeof t};
    number(&stamp, 0xE7, time);
    size_t n = id_bytes(out, 0x1F43B675);
    n += size_bytes(out + n, stamp.n + blocks);
    memcpy(out + n, t, stamp.n);
    return n + stamp.n;
}

size_t webm_block_head(uint8_t out[WEBM_BLOCK_HEAD_MAX], int track, int relative, int key, size_t length) {
    size_t n = id_bytes(out, 0xA3); /* SimpleBlock */
    n += size_bytes(out + n, length + 4);
    out[n++] = (uint8_t)(0x80 | track);
    out[n++] = (uint8_t)((uint16_t)relative >> 8);
    out[n++] = (uint8_t)relative;
    out[n++] = key ? 0x80 : 0;
    return n;
}
