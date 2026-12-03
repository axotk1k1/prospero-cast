/* Host-only DASH source: replays records saved by ps5-shm-watch from the two recording
 * rings, named by PS5STREAM_VP9_REC and PS5STREAM_OPUS_REC. It takes the longest stretch
 * where both are complete, from one video key frame to another, and repeats it.
 * PS5STREAM_FILE_PAUSE=AFTER,LENGTH (seconds) imitates one stop of the recording. */
#include "media.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define FILE_MAX (512 * 1024 * 1024)
#define TICKS 240000       /* pts ticks a second */
#define VIDEO_STEP 4004
#define AUDIO_STEP 4800

struct unit { const uint8_t *data; size_t length; uint64_t pts; uint32_t frame; int key; };
struct track { uint8_t *file; struct unit *units; size_t count, first, end, at; };
struct media {
    struct track video, audio;
    uint64_t start, period, loop; /* ticks; loops done */
    int64_t began;
    int64_t pause_after, pause_length, resume; /* us; pause_length 0: no pause (left) */
    int width, height;
};

static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static int64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

/* File: {"SREC", u32 length, u64 time} then the ring record: prefix, meta, data. */
static int load(struct track *t, const char *path, int video, int *width, int *height) {
    FILE *f = path ? fopen(path, "rb") : NULL;
    long size = -1;
    if (f && !fseek(f, 0, SEEK_END)) size = ftell(f);
    if (size <= 0 || size > FILE_MAX || fseek(f, 0, SEEK_SET) || !(t->file = malloc((size_t)size)) ||
        fread(t->file, 1, (size_t)size, f) != (size_t)size) {
        if (f) fclose(f);
        return -1;
    }
    fclose(f);
    size_t room = 0;
    for (size_t at = 0; at + 32 <= (size_t)size;) {
        const uint8_t *p = t->file + at;
        size_t length = u32(p + 4);
        if (memcmp(p, "SREC", 4) || length < 16 || length > (size_t)size - at - 16) break;
        at += 16 + length;
        const uint8_t *record = p + 16, *meta = record + 16;
        size_t meta_size = u32(record), data_size = u32(record + 8);
        if (meta_size < (video ? 0x60 : 0x10) || meta_size > length || data_size > length - meta_size ||
            16 + meta_size + data_size != length || !data_size)
            continue;
        const uint8_t *data = meta + meta_size;
        struct unit u = {data, data_size, u64(meta + (video ? 0x18 : 8)), video ? u32(meta + 0x30) : 0, 0};
        if (video) {
            if ((data[0] & 0xC0) != 0x80) continue; /* not a VP9 frame */
            u.key = data_size > 4 && !(data[0] & 0x0C) && !memcmp(data + 1, "\x49\x83\x42", 3);
            *width = (int)u32(meta + 0x4C);
            *height = (int)u32(meta + 0x50);
        }
        if (t->count == room) {
            room = room ? room * 2 : 1024;
            struct unit *more = realloc(t->units, room * sizeof *more);
            if (!more) return -1;
            t->units = more;
        }
        t->units[t->count++] = u;
    }
    return t->count ? 0 : -1;
}

/* End of the stretch without gaps that starts at from. */
static size_t stretch(const struct track *t, size_t from, int video) {
    size_t i = from + 1;
    while (i < t->count && t->units[i].pts - t->units[i - 1].pts == (video ? VIDEO_STEP : AUDIO_STEP) &&
           (!video || t->units[i].frame == t->units[i - 1].frame + 1))
        i++;
    return i;
}

/* Chooses the longest loop: video between two key frames, audio complete alongside. */
static int choose(struct media *m) {
    struct track *v = &m->video, *a = &m->audio;
    for (size_t as = 0; as < a->count;) {
        size_t ae = stretch(a, as, 0);
        uint64_t low = a->units[as].pts, high = a->units[ae - 1].pts + AUDIO_STEP;
        for (size_t vs = 0; vs < v->count;) {
            size_t ve = stretch(v, vs, 1), first = ve, last = ve;
            for (size_t i = vs; i < ve; i++) {
                if (!v->units[i].key || v->units[i].pts < low || v->units[i].pts > high) continue;
                if (first == ve) first = i;
                last = i;
            }
            if (first < last && v->units[last].pts - v->units[first].pts > m->period) {
                m->start = v->units[first].pts;
                m->period = v->units[last].pts - m->start;
                v->first = first;
                v->end = last;
                size_t i = as;
                while (i < ae && a->units[i].pts < m->start) i++;
                a->first = i;
                while (i < ae && a->units[i].pts < m->start + m->period) i++;
                a->end = i;
            }
            vs = ve;
        }
        as = ae;
    }
    return m->period && a->end > a->first ? 0 : -1;
}

struct media *media_open(char *error, size_t max) {
    struct media *m = calloc(1, sizeof *m);
    if (!m || load(&m->video, getenv("PS5STREAM_VP9_REC"), 1, &m->width, &m->height) ||
        load(&m->audio, getenv("PS5STREAM_OPUS_REC"), 0, NULL, NULL) || choose(m)) {
        snprintf(error, max, "set PS5STREAM_VP9_REC and PS5STREAM_OPUS_REC to recordings that overlap");
        media_close(m);
        return NULL;
    }
    m->video.at = m->video.first;
    m->audio.at = m->audio.first;
    m->began = now_us();
    const char *pause = getenv("PS5STREAM_FILE_PAUSE");
    double after = 0, length = 0;
    if (pause && sscanf(pause, "%lf,%lf", &after, &length) == 2) {
        m->pause_after = (int64_t)(after * 1e6);
        m->pause_length = (int64_t)(length * 1e6);
    }
    return m;
}
void media_restart(struct media *m) {
    m->video.at = m->video.first;
    m->audio.at = m->audio.first;
    m->loop = 0;
    m->began = now_us();
    m->resume = 0;
}
void media_status(const struct media *m, struct media_status *out) {
    int on = now_us() >= m->resume;
    *out = (struct media_status){on, on, m->width, m->height, 0, 0, 0};
}
const char *media_error(const struct media *m) { (void)m; return ""; }
const char *media_name(void) { return "file"; }

int media_next(struct media *m, struct media_packet *out) {
    struct track *v = &m->video, *a = &m->audio;
    if (v->at == v->end && a->at == a->end) {
        v->at = v->first;
        a->at = a->first;
        m->loop++;
    }
    int audio = a->at < a->end && (v->at == v->end || a->units[a->at].pts < v->units[v->at].pts);
    struct track *t = audio ? a : v;
    const struct unit *u = &t->units[t->at];
    int64_t pts = (int64_t)((m->loop * m->period + (u->pts - m->start)) * 1000000 / TICKS);
    /* The pause begins before a key frame and is cut out of the timeline. */
    if (m->pause_length && !audio && u->key && pts >= m->pause_after) {
        m->resume = now_us() + m->pause_length;
        m->began += m->pause_length;
        m->pause_length = 0;
    }
    if (now_us() < m->resume) {
        struct timespec nap = {0, 20000000};
        nanosleep(&nap, NULL);
        return 0;
    }
    int64_t early = m->began + pts - now_us();
    if (early > 0) {
        struct timespec nap = {0, (long)(early > 20000 ? 20000 : early) * 1000};
        nanosleep(&nap, NULL);
        if (early > 20000) return 0;
    }
    *out = (struct media_packet){audio, audio || u->key, pts, u->data, u->length};
    t->at++;
    return 1;
}

void media_close(struct media *m) {
    if (!m) return;
    free(m->video.file); free(m->video.units);
    free(m->audio.file); free(m->audio.units);
    free(m);
}
