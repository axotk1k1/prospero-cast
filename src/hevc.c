#include "hevc.h"
#include <string.h>

int annexb_next(const uint8_t *d, size_t n, size_t *at, const uint8_t **nal, size_t *length) {
    size_t i = *at;
    while (i + 3 <= n && (d[i] || d[i + 1] || d[i + 2] != 1)) i++;
    if (i + 3 > n) return 0;
    size_t start = i + 3, end = start;
    while (end + 3 <= n && (d[end] || d[end + 1] || d[end + 2] > 1)) end++;
    if (end + 3 > n) end = n;
    *at = end;
    while (end > start && !d[end - 1]) end--;
    *nal = d + start;
    *length = end - start;
    return 1;
}

static int type_of(const uint8_t *nal) { return nal[0] >> 1 & 63; }

size_t hevc_frame(const uint8_t *annexb, size_t n, uint8_t *out, size_t max, int *is_key) {
    const uint8_t *nal;
    size_t at = 0, length, used = 0;
    int pictures = 0;
    *is_key = 0;
    while (annexb_next(annexb, n, &at, &nal, &length)) {
        if (length < 2) continue;
        int type = type_of(nal);
        if (type >= 32 && type <= 35) continue; /* VPS, SPS, PPS, access unit delimiter */
        if (length > max || used + 4 > max - length) return 0;
        for (int i = 0; i < 4; i++) out[used + (size_t)i] = (uint8_t)(length >> (8 * (3 - i)));
        memcpy(out + used + 4, nal, length);
        used += 4 + length;
        if (type < 32) pictures++;
        if (type >= 16 && type <= 23) *is_key = 1;
    }
    return pictures ? used : 0;
}

/* Bit reader over a NAL payload without its emulation prevention bytes. */
struct reader { const uint8_t *p; size_t n, bit; int bad; };
static uint32_t take(struct reader *r, int count) {
    uint32_t v = 0;
    while (count--) {
        if (r->bit >= r->n * 8) { r->bad = 1; return 0; }
        v = v << 1 | (r->p[r->bit / 8] >> (7 - r->bit % 8) & 1);
        r->bit++;
    }
    return v;
}
static uint32_t ue(struct reader *r) {
    int zeros = 0;
    while (!take(r, 1)) {
        if (r->bad || ++zeros > 31) { r->bad = 1; return 0; }
    }
    return (1u << zeros) - 1 + take(r, zeros);
}

struct sps { uint8_t general[12]; unsigned layers, nested, chroma, luma_depth, chroma_depth; };

static int parse_sps(const uint8_t *nal, size_t n, struct sps *s) {
    uint8_t plain[256];
    size_t m = 0, zeros = 0;
    for (size_t i = 2; i < n && m < sizeof plain; i++) {
        if (zeros >= 2 && nal[i] == 3) { zeros = 0; continue; }
        plain[m++] = nal[i];
        zeros = nal[i] ? 0 : zeros + 1;
    }
    if (m < 13) return -1;
    struct reader r = {plain, m, 0, 0};
    take(&r, 4);
    unsigned sub_layers = take(&r, 3);
    s->nested = take(&r, 1);
    s->layers = sub_layers + 1;
    memcpy(s->general, plain + 1, 12); /* profile, compatibility, constraints, level */
    r.bit += 96;
    unsigned profile_present[8] = {0}, level_present[8] = {0};
    for (unsigned i = 0; i < sub_layers; i++) {
        profile_present[i] = take(&r, 1);
        level_present[i] = take(&r, 1);
    }
    if (sub_layers)
        for (unsigned i = sub_layers; i < 8; i++) take(&r, 2);
    for (unsigned i = 0; i < sub_layers; i++) {
        if (profile_present[i]) r.bit += 88;
        if (level_present[i]) r.bit += 8;
    }
    ue(&r); /* sequence parameter set id */
    s->chroma = ue(&r);
    if (s->chroma == 3) take(&r, 1);
    ue(&r); /* width */
    ue(&r); /* height */
    if (take(&r, 1))
        for (int i = 0; i < 4; i++) ue(&r);
    s->luma_depth = ue(&r);
    s->chroma_depth = ue(&r);
    return r.bad || s->chroma > 3 || s->luma_depth > 7 || s->chroma_depth > 7 ? -1 : 0;
}

size_t hevc_config(const uint8_t *annexb, size_t n, uint8_t *out, size_t max) {
    const uint8_t *nal, *set[3] = {0};
    size_t at = 0, length, size[3] = {0};
    while (annexb_next(annexb, n, &at, &nal, &length)) {
        if (length < 3) continue;
        int i = type_of(nal) - 32;
        if (i >= 0 && i < 3 && !set[i] && length <= 0xFFFF) { set[i] = nal; size[i] = length; }
    }
    struct sps s;
    if (!set[0] || !set[1] || !set[2] || parse_sps(set[1], size[1], &s)) return 0;
    size_t need = 23 + 3 * 5 + size[0] + size[1] + size[2];
    if (need > max) return 0;
    out[0] = 1;
    memcpy(out + 1, s.general, 12);
    out[13] = 0xF0; out[14] = 0; /* minimum spatial segmentation: unknown */
    out[15] = 0xFC;              /* parallelism: unknown */
    out[16] = (uint8_t)(0xFC | s.chroma);
    out[17] = (uint8_t)(0xF8 | s.luma_depth);
    out[18] = (uint8_t)(0xF8 | s.chroma_depth);
    out[19] = out[20] = 0;       /* average frame rate: unspecified */
    out[21] = (uint8_t)(s.layers << 3 | s.nested << 2 | 3); /* 4-byte lengths */
    out[22] = 3;
    size_t used = 23;
    for (int i = 0; i < 3; i++) {
        out[used++] = (uint8_t)(0x80 | (32 + i));
        out[used++] = 0; out[used++] = 1;
        out[used++] = (uint8_t)(size[i] >> 8); out[used++] = (uint8_t)size[i];
        memcpy(out + used, set[i], size[i]);
        used += size[i];
    }
    return used;
}
