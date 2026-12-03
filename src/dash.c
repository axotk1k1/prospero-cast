#include "dash.h"
#include "app.h"
#include "net.h"
#include "webm.h"
#include <openssl/rand.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define SEGMENT_MS 2000       /* the nominal length, as the manifest says */
#define SEGMENT_CUT_MS 1900   /* cut at the first key frame from here on */
#define SEGMENT_LIMIT_MS 5000 /* cut without a key frame rather than grow past these */
#define SEGMENT_LIMIT (9 * 1024 * 1024) /* YouTube refuses requests over 10 MB */
#define SEGMENT_FULL (6 * 1024 * 1024)  /* from here on the next key frame cuts */
#define RATE_SEGMENTS 3
#define RATE_STALE_MS 8000
#define QUEUE DASH_QUEUE      /* segments waiting; the oldest is dropped beyond this */
#define MANIFEST_EVERY_MS 50000 /* YouTube wants it at least every 60 s */
#define REFUSALS_MAX 8
#define DRAIN_MS 4000

struct segment {
    uint8_t *data;
    size_t length, room;
    unsigned number, frames;
    int64_t time, end, wall; /* ms in the stream; seconds since 1970 at its start */
};

struct dash {
    struct dash_url url;
    const char *ca;
    size_t ca_len;
    int width, height;
    /* packet side */
    struct segment *building;
    int64_t origin_us;
    int started;
    unsigned next_number;
    /* shared */
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    struct segment *queue[QUEUE];
    unsigned queued;
    int closing, resized;
    struct { size_t bytes; int64_t ms; } recent[RATE_SEGMENTS];
    unsigned accepted;
    int64_t accepted_at;
    struct dash_stats stats;
    atomic_int abort;
    pthread_t thread;
    /* uploader side */
    struct net net;
    int connected;
};

int dash_url_parse(const char *url, struct dash_url *u) {
    memset(u, 0, sizeof *u);
    for (const char *p = url; *p; p++)
        if ((unsigned char)*p <= 0x20 || (unsigned char)*p >= 0x7f || strchr("\"'<>\\", *p)) return -1;
    if (!strncasecmp(url, "https://", 8)) { url += 8; u->tls = 1; u->port = 443; }
    else if (!strncasecmp(url, "http://", 7)) { url += 7; u->port = 80; }
    else return -1;
    const char *slash = strchr(url, '/');
    if (!slash || slash == url) return -1;
    const char *host = url, *end = slash, *port = NULL;
    if (*host == '[') {
        host++;
        end = memchr(host, ']', (size_t)(slash - host));
        if (!end) return -1;
        if (end[1] == ':') port = end + 2;
        else if (end + 1 != slash) return -1;
    } else {
        const char *colon = memchr(host, ':', (size_t)(slash - host));
        if (colon) { end = colon; port = colon + 1; }
    }
    size_t n = (size_t)(end - host), length = strlen(slash);
    if (!n || n >= sizeof u->host || memchr(host, '@', n)) return -1;
    memcpy(u->host, host, n);
    if (port) {
        char *stop;
        long v = strtol(port, &stop, 10);
        if (stop != slash || v < 1 || v > 65535) return -1;
        u->port = (int)v;
    }
    /* Names are appended to the URL, so it has to end where a name belongs. */
    if (length >= sizeof u->path || (slash[length - 1] != '=' && slash[length - 1] != '/')) return -1;
    memcpy(u->path, slash, length);
    if (!u->tls && strcmp(u->host, "127.0.0.1") && strcmp(u->host, "localhost") && strcmp(u->host, "::1")) return -1;
    return 0;
}

/* ---------- manifest ---------- */
static size_t xml_escape(char *out, size_t max, const char *in) {
    size_t n = 0;
    for (; *in && n + 6 < max; in++) {
        if (*in == '&') { memcpy(out + n, "&amp;", 5); n += 5; }
        else out[n++] = *in;
    }
    out[n] = 0;
    return n;
}
static void base64(char *out, const uint8_t *in, size_t n) {
    static const char set[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        *out++ = set[v >> 18];
        *out++ = set[v >> 12 & 63];
        *out++ = i + 1 < n ? set[v >> 6 & 63] : '=';
        *out++ = i + 2 < n ? set[v & 63] : '=';
    }
    *out = 0;
}
static size_t manifest(const struct dash *d, const struct segment *from, char *out, size_t max) {
    uint8_t init[WEBM_INIT_MAX];
    char encoded[(WEBM_INIT_MAX + 2) / 3 * 4 + 1], path[sizeof d->url.path * 5], when[32];
    size_t n = webm_init(init, sizeof init, d->width, d->height);
    if (!n) return 0;
    base64(encoded, init, n);
    xml_escape(path, sizeof path, d->url.path);
    time_t at = (time_t)from->wall;
    struct tm parts;
    if (!gmtime_r(&at, &parts) || !strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%SZ", &parts)) return 0;
    int m = snprintf(out, max,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\" type=\"dynamic\""
        " profiles=\"urn:mpeg:dash:profile:isoff-live:2011\" availabilityStartTime=\"%s\""
        " minimumUpdatePeriod=\"PT60S\" minBufferTime=\"PT12S\">\n"
        " <Period start=\"PT0S\" id=\"1\">\n"
        "  <AdaptationSet mimeType=\"video/webm\" segmentAlignment=\"true\">\n"
        "   <ContentComponent contentType=\"video\" id=\"1\"/>\n"
        "   <ContentComponent contentType=\"audio\" id=\"2\"/>\n"
        "   <SegmentTemplate timescale=\"1000\" duration=\"%d\" startNumber=\"%u\""
        " initialization=\"data:video/webm;base64,%s\" media=\"%smedia-$Number%%09d$.webm\"/>\n"
        "   <Representation id=\"1\" codecs=\"vp9,opus\" width=\"%d\" height=\"%d\" bandwidth=\"20000000\">\n"
        "    <SubRepresentation contentComponent=\"1\"/>\n"
        "    <SubRepresentation contentComponent=\"2\" audioSamplingRate=\"48000\"/>\n"
        "   </Representation>\n"
        "  </AdaptationSet>\n"
        " </Period>\n"
        "</MPD>\n",
        when, SEGMENT_MS, from->number, encoded, path, d->width, d->height);
    return m < 0 || (size_t)m >= max ? 0 : (size_t)m;
}

/* ---------- HTTP ---------- */
static void disconnect(struct dash *d) {
    if (d->connected) net_close(&d->net);
    d->connected = 0;
}

static int exchange(struct dash *d, const char *name, const void *data, size_t length);
/* Sends one PUT and reads the whole answer. Returns the status, -1 on a network error
 * (d->net.error says which). */
static int request(struct dash *d, const char *name, const void *data, size_t length) {
    int kept = d->connected;
    int status = exchange(d, name, data, length);
    if (status < 0 && kept && !atomic_load(&d->abort)) { /* closed while it idled: once more */
        disconnect(d);
        status = exchange(d, name, data, length);
    }
    return status;
}
static int exchange(struct dash *d, const char *name, const void *data, size_t length) {
    if (!d->connected) {
        d->connected = 1;
        if (net_open(&d->net, d->url.host, d->url.port, d->url.tls, d->ca, d->ca_len, &d->abort)) return -1;
    }
    char head[1200];
    int v6 = strchr(d->url.host, ':') != NULL;
    int n = snprintf(head, sizeof head,
                     "PUT %s%s HTTP/1.1\r\nHost: %s%s%s:%d\r\nUser-Agent: " APP_NAME "/" APP_VERSION "\r\n"
                     "Content-Length: %zu\r\n\r\n",
                     d->url.path, name, v6 ? "[" : "", d->url.host, v6 ? "]" : "", d->url.port, length);
    if (n < 0 || (size_t)n >= sizeof head) return net_fail(&d->net, "request too long");
    if (net_write(&d->net, head, (size_t)n) || net_write(&d->net, data, length)) return -1;
    char answer[8192];
    size_t got = 0;
    char *body = NULL;
    int status = 0;
    while (!body) {
        if (got + 1 >= sizeof answer) return net_fail(&d->net, "answer headers too long");
        long r = net_read_some(&d->net, answer + got, sizeof answer - 1 - got);
        if (r < 0) return -1;
        got += (size_t)r;
        answer[got] = 0;
        body = strstr(answer, "\r\n\r\n");
        if (body) {
            if (sscanf(answer, "HTTP/1.%*d %d", &status) != 1 || status < 100 || status > 599)
                return net_fail(&d->net, "not an HTTP server");
            if (status < 200) { /* an interim answer: drop it and read on */
                got -= (size_t)(body + 4 - answer);
                memmove(answer, body + 4, got + 1);
                body = NULL;
            }
        }
    }
    *body = 0;
    body += 4;
    /* Read the body so the connection can serve the next request, or give it up. */
    long expected = -1;
    int close_after = 0;
    for (char *line = strstr(answer, "\r\n"); line; line = strstr(line + 2, "\r\n")) {
        if (!strncasecmp(line + 2, "Content-Length:", 15)) expected = strtol(line + 17, NULL, 10);
        if (!strncasecmp(line + 2, "Connection:", 11) && strcasestr(line + 13, "close")) close_after = 1;
    }
    if (status == 204) expected = 0;
    if (expected < 0 || expected > 65536) close_after = 1;
    else {
        long have = (long)(got - (size_t)(body - answer));
        while (have < expected) {
            char rest[1024];
            long r = net_read_some(&d->net, rest, sizeof rest);
            if (r < 0) { close_after = 1; break; }
            have += r;
        }
    }
    if (close_after) disconnect(d);
    return status;
}

/* ---------- uploader ---------- */
static void note(struct dash *d, int healthy, int fatal, const char *error) {
    pthread_mutex_lock(&d->mutex);
    d->stats.healthy = healthy;
    if (fatal) d->stats.fatal = 1;
    if (!healthy) d->stats.failures++;
    snprintf(d->stats.error, sizeof d->stats.error, "%s", error);
    pthread_mutex_unlock(&d->mutex);
}

static void nap_ms(struct dash *d, unsigned ms) {
    for (unsigned i = 0; i < ms && !atomic_load(&d->abort); i += 10) {
        struct timespec t = {0, 10000000};
        nanosleep(&t, NULL);
    }
}

static void release(struct segment *s) {
    if (s) free(s->data);
    free(s);
}

static void *upload(void *argument) {
    struct dash *d = argument;
    struct segment *s = NULL;
    int need_manifest = 1;
    int64_t manifest_at = 0;
    unsigned failures = 0, refusals = 0;
    char text[4096];
    while (!atomic_load(&d->abort)) {
        pthread_mutex_lock(&d->mutex);
        while (!s && !d->queued && !d->closing && !atomic_load(&d->abort)) pthread_cond_wait(&d->cond, &d->mutex);
        /* A segment that keeps failing gives way once newer ones fill the queue. */
        if (s && d->queued == QUEUE) {
            d->stats.dropped_frames += s->frames;
            release(s);
            s = NULL;
        }
        if (!s && d->queued) {
            s = d->queue[0];
            memmove(d->queue, d->queue + 1, --d->queued * sizeof *d->queue);
        }
        int done = !s && d->closing;
        if (d->resized) { d->resized = 0; need_manifest = 1; }
        pthread_mutex_unlock(&d->mutex);
        if (done) break;
        if (!s) continue;

        int status;
        if (need_manifest || net_now_ms() - manifest_at >= MANIFEST_EVERY_MS) {
            pthread_mutex_lock(&d->mutex);
            size_t n = manifest(d, s, text, sizeof text);
            pthread_mutex_unlock(&d->mutex);
            if (!n) { note(d, 0, 1, "could not write the manifest"); break; }
            status = request(d, "dash.mpd", text, n);
            if (status == 200 || status == 202) {
                need_manifest = 0;
                manifest_at = net_now_ms();
                continue;
            }
        } else {
            char name[40];
            snprintf(name, sizeof name, "media-%09u.webm", s->number);
            status = request(d, name, s->data, s->length);
            if (status == 200 || status == 202) {
                pthread_mutex_lock(&d->mutex);
                d->stats.segments++;
                d->stats.bytes += s->length;
                d->recent[d->accepted % RATE_SEGMENTS].bytes = s->length;
                d->recent[d->accepted++ % RATE_SEGMENTS].ms = s->end - s->time + 17; /* the last picture too */
                d->accepted_at = net_now_ms();
                d->stats.healthy = 1;
                d->stats.error[0] = 0;
                pthread_mutex_unlock(&d->mutex);
                release(s);
                s = NULL;
                failures = refusals = 0;
                continue;
            }
        }
        if (atomic_load(&d->abort)) break;
        char error[200];
        if (status < 0) {
            snprintf(error, sizeof error, "%s", d->net.error);
            disconnect(d);
        } else {
            snprintf(error, sizeof error, "server answered HTTP %d", status);
        }
        if (status == 401) {
            note(d, 0, 1, "the ingestion URL is wrong or has expired (HTTP 401)");
            break;
        }
        if (status == 409) need_manifest = 1; /* it lost or never got the manifest */
        else if (status >= 400 && status < 500 && ++refusals >= REFUSALS_MAX) {
            note(d, 0, 1, error);
            break;
        }
        note(d, 0, 0, error);
        /* Random waits from a doubling range, as YouTube asks. */
        uint16_t chance = 0;
        RAND_bytes((unsigned char *)&chance, sizeof chance);
        unsigned range = 100u << (failures < 6 ? failures : 6);
        failures++;
        nap_ms(d, 10 + chance % range);
    }
    release(s);
    disconnect(d);
    pthread_mutex_lock(&d->mutex);
    d->closing = 2; /* the thread has ended */
    pthread_mutex_unlock(&d->mutex);
    return NULL;
}

/* ---------- segmenter ---------- */
static int append(struct segment *s, const void *data, size_t n) {
    if (n > s->room - s->length) {
        size_t room = s->room ? s->room * 2 : 1024 * 1024;
        while (room - s->length < n) room *= 2;
        uint8_t *more = realloc(s->data, room);
        if (!more) return -1;
        s->data = more;
        s->room = room;
    }
    memcpy(s->data + s->length, data, n);
    s->length += n;
    return 0;
}

/* Puts the cluster head in front of the blocks and hands the segment to the uploader. */
static void finish(struct dash *d) {
    struct segment *s = d->building;
    d->building = NULL;
    if (!s) return;
    uint8_t head[WEBM_CLUSTER_HEAD_MAX];
    size_t n = webm_cluster_head(head, (uint64_t)s->time, s->length);
    if (append(s, head, n)) { release(s); return; }
    memmove(s->data + n, s->data, s->length - n);
    memcpy(s->data, head, n);
    pthread_mutex_lock(&d->mutex);
    if (d->queued == QUEUE) {
        d->stats.dropped_frames += d->queue[0]->frames;
        release(d->queue[0]);
        memmove(d->queue, d->queue + 1, --d->queued * sizeof *d->queue);
    }
    d->queue[d->queued++] = s;
    pthread_cond_signal(&d->cond);
    pthread_mutex_unlock(&d->mutex);
}

int dash_write(struct dash *d, const struct media_packet *p) {
    if (!d->started) {
        if (p->audio || !p->key) return 0; /* a stream starts with a video key frame */
        d->started = 1;
        d->origin_us = p->pts_us;
    }
    int64_t at = (p->pts_us - d->origin_us) / 1000;
    if (at < 0) return 0;
    struct segment *s = d->building;
    if (s) {
        int64_t age = at - s->time;
        int key = !p->audio && p->key;
        if ((key && (age >= SEGMENT_CUT_MS || s->length >= SEGMENT_FULL)) || age >= SEGMENT_LIMIT_MS || s->length + p->length > SEGMENT_LIMIT) {
            finish(d);
            s = NULL;
        }
    }
    if (!s) {
        s = calloc(1, sizeof *s);
        if (!s) return -1;
        s->time = at;
        s->wall = (int64_t)time(NULL); /* the source may have paused: now is what counts */
        s->end = at;
        s->number = d->next_number++;
        d->building = s;
    }
    if (p->length > SEGMENT_LIMIT) return 0;
    uint8_t head[WEBM_BLOCK_HEAD_MAX];
    int64_t relative = at - s->time;
    if (relative < -32768 || relative > 32767) return 0;
    size_t n = webm_block_head(head, p->audio ? WEBM_AUDIO : WEBM_VIDEO, (int)relative, p->key, p->length);
    if (append(s, head, n) || append(s, p->data, p->length)) return -1;
    s->frames += !p->audio;
    if (at > s->end) s->end = at;
    return 0;
}

struct dash *dash_open(const char *url, const char *ca, size_t ca_len, int width, int height) {
    struct dash *d = calloc(1, sizeof *d);
    if (!d || dash_url_parse(url, &d->url)) { free(d); return NULL; }
    d->ca = ca;
    d->ca_len = ca_len;
    d->width = width;
    d->height = height;
    d->next_number = 1;
    pthread_mutex_init(&d->mutex, NULL);
    pthread_cond_init(&d->cond, NULL);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    int failed = pthread_create(&d->thread, &attr, upload, d);
    pthread_attr_destroy(&attr);
    if (failed) { free(d); return NULL; }
    return d;
}

void dash_stats(struct dash *d, struct dash_stats *out) {
    pthread_mutex_lock(&d->mutex);
    *out = d->stats;
    out->queued = d->queued;
    if (d->accepted && net_now_ms() - d->accepted_at < RATE_STALE_MS) {
        uint64_t bytes = 0, ms = 0;
        for (unsigned i = 0; i < RATE_SEGMENTS && i < d->accepted; i++) {
            bytes += d->recent[i].bytes;
            ms += (uint64_t)d->recent[i].ms;
        }
        out->kbps = ms ? (unsigned)(bytes * 8 / ms) : 0;
    }
    pthread_mutex_unlock(&d->mutex);
}

void dash_flush(struct dash *d) { finish(d); }

void dash_resize(struct dash *d, int width, int height) {
    pthread_mutex_lock(&d->mutex);
    d->width = width;
    d->height = height;
    d->resized = 1;
    pthread_mutex_unlock(&d->mutex);
}

void dash_close(struct dash *d) {
    if (!d) return;
    finish(d);
    pthread_mutex_lock(&d->mutex);
    d->closing = 1;
    pthread_cond_signal(&d->cond);
    pthread_mutex_unlock(&d->mutex);
    for (int64_t end = net_now_ms() + DRAIN_MS; net_now_ms() < end;) {
        pthread_mutex_lock(&d->mutex);
        int ended = d->closing == 2;
        pthread_mutex_unlock(&d->mutex);
        if (ended) break;
        struct timespec t = {0, 20000000};
        nanosleep(&t, NULL);
    }
    atomic_store(&d->abort, 1);
    pthread_mutex_lock(&d->mutex);
    pthread_cond_signal(&d->cond);
    pthread_mutex_unlock(&d->mutex);
    pthread_join(d->thread, NULL);
    for (unsigned i = 0; i < d->queued; i++) release(d->queue[i]);
    pthread_mutex_destroy(&d->mutex);
    pthread_cond_destroy(&d->cond);
    free(d);
}
