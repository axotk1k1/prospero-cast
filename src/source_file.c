/* Host-only source for testing the HEVC path: replays an Annex-B file named by
 * PS5STREAM_HEVC_FILE, one access unit per picture, from the start again at its end or
 * when a key frame is asked for. Pictures must have one slice and no reordering, as the
 * console's capture does. Sound is silence. */
#include "source.h"
#include "hevc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FILE_MAX (256 * 1024 * 1024)

struct source { uint8_t *data; size_t size, at; };

struct source *source_open(int width, int height, int fps, int kbps, int level) {
    (void)width; (void)height; (void)fps; (void)kbps; (void)level;
    const char *path = getenv("PS5STREAM_HEVC_FILE");
    FILE *f = path ? fopen(path, "rb") : NULL;
    struct source *s = f ? calloc(1, sizeof *s) : NULL;
    long n = -1;
    if (s && !fseek(f, 0, SEEK_END)) n = ftell(f);
    if (n > 0 && n <= FILE_MAX && !fseek(f, 0, SEEK_SET) && (s->data = malloc((size_t)n)))
        s->size = fread(s->data, 1, (size_t)n, f);
    if (f) fclose(f);
    if (s && !s->size) { source_close(s); s = NULL; }
    return s;
}
const char *source_name(void) { return "file"; }
enum source_codec source_codec(void) { return SOURCE_HEVC; }

size_t source_video_config(const struct source *s, uint8_t *out, size_t max) {
    return hevc_config(s->data, s->size, out, max);
}

/* Offset of the next access unit after the one starting at from. */
static size_t unit_end(const struct source *s, size_t from) {
    const uint8_t *nal;
    size_t at = from, length;
    int picture = 0;
    for (;;) {
        size_t before = at;
        if (!annexb_next(s->data, s->size, &at, &nal, &length)) return s->size;
        if (length < 3) continue;
        int type = nal[0] >> 1 & 63;
        /* A new unit begins at a picture's first slice, or at what may only precede it. */
        int starts = type < 32 ? nal[2] >> 7 : (type >= 32 && type <= 35) || type == 39;
        if (picture && starts) return before;
        if (type < 32) picture = 1;
    }
}

size_t source_video(struct source *s, int force_key, uint8_t *out, size_t max, int *is_key) {
    if (force_key || s->at >= s->size) s->at = 0;
    size_t end = unit_end(s, s->at);
    size_t n = hevc_frame(s->data + s->at, end - s->at, out, max, is_key);
    s->at = end;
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
void source_close(struct source *s) {
    if (s) free(s->data);
    free(s);
}
