#include "stream.h"
#include "app.h"
#include "dash.h"
#include "media.h"
#include "rtmp.h"
#include "source.h"
#include "youtube.h"
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

enum state { IDLE, CONNECTING, LIVE, FAILED, WAITING };
static const char *const STATE_NAMES[] = {"idle", "connecting", "live", "error", "waiting"};
#define PAUSE_US 2000000 /* no picture this long: the recording is stopped or paused */

static pthread_mutex_t control_mutex = PTHREAD_MUTEX_INITIALIZER; /* start/stop */
static pthread_mutex_t stats_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_t worker;
static int joinable;
static atomic_int cancel, held; /* held: the user paused the sending */
static atomic_int working;      /* the worker has not ended by itself */
static struct {
    enum state state;
    double fps, kbps;
    unsigned long long dropped, reconnects, uploaded;
    int64_t live_since;
    char error[200], preset[16];
    const char *source;
    struct media_status media;
    unsigned queued; /* DASH segments waiting to be sent */
} stats;

static int64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}
static void pause_us(int64_t us) {
    if (us <= 0) return;
    struct timespec t = {us / 1000000, (long)(us % 1000000) * 1000};
    nanosleep(&t, NULL);
}

static void set_state(enum state state, const char *error) {
    pthread_mutex_lock(&stats_mutex);
    stats.state = state;
    if (error) snprintf(stats.error, sizeof stats.error, "%s", error);
    if (state != LIVE) { stats.fps = stats.kbps = 0; }
    pthread_mutex_unlock(&stats_mutex);
}

/* Stay out of the way of the running game. */
static void lower_priority(void) {
#ifdef __PROSPERO__
    /* SCE priorities run from 256 (highest) to 767 (lowest). */
    extern void *scePthreadSelf(void);
    extern int scePthreadSetprio(void *, int);
    int result = scePthreadSetprio(scePthreadSelf(), 767);
    if (result) log_line("could not lower thread priority: 0x%x", (unsigned)result);
#else
    struct sched_param p;
    int policy;
    if (!pthread_getschedparam(pthread_self(), &policy, &p)) {
        p.sched_priority = sched_get_priority_min(policy);
        pthread_setschedparam(pthread_self(), policy, &p);
    }
#endif
}

/* The 5 bytes before the access unit in a video message. H.264 uses the classic FLV tag,
 * HEVC the Enhanced RTMP one: frame type and packet type, then the codec's FourCC. */
#define PACKET_SEQUENCE_START 0
#define PACKET_CODED_FRAMES_X 3 /* no composition time: pictures are not reordered */
static void video_tag(uint8_t *out, int key, int packet) {
    if (source_codec() == SOURCE_HEVC) {
        out[0] = (uint8_t)(0x80 | (key ? 1 : 2) << 4 | packet);
        memcpy(out + 1, "hvc1", 4);
    } else {
        out[0] = key ? 0x17 : 0x27;
        out[1] = packet == PACKET_SEQUENCE_START ? 0 : 1;
        out[2] = out[3] = out[4] = 0;
    }
}

static int send_headers(struct rtmp *r, struct source *s, const struct preset *p) {
    uint8_t b[512];
    size_t n = amf_string(b, "@setDataFrame");
    n += amf_string(b + n, "onMetaData");
    b[n++] = 8; /* ECMA array */
    b[n++] = 0; b[n++] = 0; b[n++] = 0; b[n++] = 9;
    const struct { const char *name; double value; } meta[] = {
        {"width", p->width}, {"height", p->height}, {"framerate", p->fps},
        {"videocodecid", source_codec() == SOURCE_HEVC ? 0x68766331 /* "hvc1" */ : 7}, {"videodatarate", p->kbps}, {"audiocodecid", 10},
        {"audiosamplerate", 48000}, {"audiochannels", 2}, {"audiosamplesize", 16}};
    for (size_t i = 0; i < sizeof meta / sizeof *meta; i++) {
        n += amf_property(b + n, meta[i].name);
        n += amf_number(b + n, meta[i].value);
    }
    n += amf_property(b + n, "");
    b[n++] = 9;
    if (rtmp_send(r, RTMP_DATA, 0, b, n)) return -1;
    uint8_t video[1024];
    video_tag(video, 1, PACKET_SEQUENCE_START);
    n = source_video_config(s, video + 5, sizeof video - 5);
    if (!n || rtmp_send(r, RTMP_VIDEO, 0, video, n + 5)) return -1;
    uint8_t audio[16] = {0xAF, 0};
    n = source_audio_config(audio + 2, sizeof audio - 2);
    return rtmp_send(r, RTMP_AUDIO, 0, audio, n + 2);
}

/* Sends until stopped (returns 0) or the connection fails (-1). */
static int broadcast(struct rtmp *r, struct source *s, const struct preset *p, uint8_t *frame) {
    if (send_headers(r, s, p)) return -1;
    int64_t start = now_us(), window = start;
    uint64_t video = 0, audio = 0, window_bytes = rtmp_bytes_sent(r);
    unsigned window_frames = 0;
    int force_key = 1;
    while (!atomic_load(&cancel)) {
        int64_t due = start + (int64_t)(video * 1000000 / (unsigned)p->fps);
        int64_t now = now_us();
        if (now < due) {
            pause_us(due - now > 50000 ? 50000 : due - now);
        } else {
            if (now - due > 500000) { /* the link cannot keep up: skip to the present */
                uint64_t present = (uint64_t)(now - start) * (unsigned)p->fps / 1000000;
                pthread_mutex_lock(&stats_mutex);
                stats.dropped += present - video;
                pthread_mutex_unlock(&stats_mutex);
                video = present;
                audio = (uint64_t)(now - start) * 48 / 1024 / 1000;
                due = start + (int64_t)(video * 1000000 / (unsigned)p->fps);
                force_key = 1;
            }
            uint32_t ts = (uint32_t)(video * 1000 / (unsigned)p->fps);
            while (audio * 1024 / 48 <= ts) {
                uint8_t a[2048] = {0xAF, 1};
                size_t n = source_audio(a + 2, sizeof a - 2);
                if (n && rtmp_send(r, RTMP_AUDIO, (uint32_t)(audio * 1024 / 48), a, n + 2)) return -1;
                audio++;
            }
            int key = 0;
            size_t n = source_video(s, force_key, frame + 5, SOURCE_FRAME_MAX, &key);
            if (!n) { set_state(FAILED, "video source failed"); return -1; }
            video_tag(frame, key, source_codec() == SOURCE_HEVC ? PACKET_CODED_FRAMES_X : 1);
            if (rtmp_send(r, RTMP_VIDEO, ts, frame, n + 5)) return -1;
            force_key = 0;
            video++;
            window_frames++;
        }
        if (rtmp_poll(r)) return -1;
        now = now_us();
        if (now - window >= 1000000) {
            double seconds = (double)(now - window) / 1e6;
            pthread_mutex_lock(&stats_mutex);
            stats.fps = window_frames / seconds;
            stats.kbps = (double)(rtmp_bytes_sent(r) - window_bytes) * 8 / 1000 / seconds;
            pthread_mutex_unlock(&stats_mutex);
            window = now;
            window_frames = 0;
            window_bytes = rtmp_bytes_sent(r);
        }
    }
    return 0;
}

static void publish(struct media *m) {
    struct media_status s;
    media_status(m, &s);
    pthread_mutex_lock(&stats_mutex);
    stats.media = s;
    pthread_mutex_unlock(&stats_mutex);
}

/* Waits until the source delivers pictures: on the console that is when the user starts a
 * recording. 1: they come, 0: stopped by the user, -1: the source failed. */
static int await_pictures(struct media *m, char *error, size_t max) {
    int64_t began = now_us(), looked = 0;
    int told = 0;
    media_restart(m);
    while (!atomic_load(&cancel)) {
        struct media_packet p;
        int got = media_next(m, &p);
        if (got < 0) { snprintf(error, max, "video source failed: %s", media_error(m)); return -1; }
        int64_t now = now_us();
        if (now - looked >= 500000) { publish(m); looked = now; }
        if (got && !p.audio) { publish(m); return 1; }
        if (!told && now - began > 1500000) {
            told = 1;
            set_state(WAITING, "");
            notify("Включите запись: Create → Начать новую запись",
                   "Start a recording: Create → Start new recording");
        }
    }
    return 0;
}

/* One DASH session: until stopped (0), or until the server or the source gives up (-1).
 * The uploader retries network trouble by itself; a paused source is waited for. */
static int dash_session(struct dash **d, const char *url, const char *ca, size_t ca_len, struct media *m,
                        char *error, size_t max) {
    int64_t window = now_us(), pictured = window;
    unsigned window_frames = 0;
    int healthy = 0, outage = 0, paused = 0, ever_live = 0, width = 0, height = 0;
    media_restart(m); /* start from what is being captured now, not from before */
    set_state(CONNECTING, "");
    /* A pause by the user is cut out of the timeline, which then goes on at a key frame. */
    int holding = 0;
    int64_t shift = 0, last = -1;
    while (!atomic_load(&cancel)) {
        struct media_packet p;
        int got = media_next(m, &p);
        if (got < 0) { snprintf(error, max, "video source failed: %s", media_error(m)); return -1; }
        int64_t now = now_us();
        if (got) {
            if (!p.audio) {
                struct media_status picture;
                media_status(m, &picture);
                if (!*d) {
                    width = picture.width;
                    height = picture.height;
                    *d = dash_open(url, ca, ca_len, width, height);
                    if (!*d) { snprintf(error, max, "could not start the DASH uploader"); return -1; }
                } else if (picture.width != width || picture.height != height) {
                    dash_flush(*d);
                    width = picture.width;
                    height = picture.height;
                    dash_resize(*d, width, height);
                }
                pictured = now;
                window_frames++;
                if (paused) {
                    paused = 0;
                    log_line("capture resumed");
                    set_state(healthy ? LIVE : CONNECTING, "");
                }
            }
            if (atomic_load(&held)) {
                if (!holding && *d) dash_flush(*d);
                holding = 1;
            } else if (!holding || (!p.audio && p.key)) {
                if (holding && last >= 0) shift = p.pts_us - (last + 16683); /* one picture on */
                holding = 0;
                p.pts_us -= shift;
                if (p.pts_us > last) last = p.pts_us;
                if (*d && dash_write(*d, &p)) { snprintf(error, max, "out of memory"); return -1; }
            }
        }
        if (!paused && now - pictured > PAUSE_US) {
            paused = 1;
            if (*d) dash_flush(*d);
            log_line("no pictures: waiting for the recording");
            set_state(WAITING, "");
            notify("Запись остановлена: начните новую, чтобы продолжить эфир",
                   "Recording stopped: start a new one to continue the stream");
        }
        struct dash_stats s = {0};
        if (*d) dash_stats(*d, &s);
        if (s.fatal) { snprintf(error, max, "%s", s.error); return -1; }
        if (s.healthy && !healthy) {
            if (!paused) set_state(LIVE, "");
            pthread_mutex_lock(&stats_mutex);
            if (!ever_live) stats.live_since = now;
            else stats.reconnects++;
            pthread_mutex_unlock(&stats_mutex);
            if (!ever_live) notify("Отправка DASH на YouTube идёт", "DASH upload to YouTube is running");
            else if (outage) notify("Связь с сервером DASH восстановлена", "DASH connection restored");
            ever_live = 1;
            outage = 0;
            healthy = 1;
        } else if (!s.healthy && *s.error) {
            if (healthy || !outage) {
                log_line("DASH: %s; retrying", s.error);
                notify("Проблема с отправкой DASH, повторяю", "DASH upload trouble, retrying");
                outage = 1;
            }
            set_state(CONNECTING, s.error);
            healthy = 0;
        }
        if (now - window >= 1000000) {
            double seconds = (double)(now - window) / 1e6;
            publish(m);
            pthread_mutex_lock(&stats_mutex);
            int live = stats.state == LIVE;
            stats.fps = live && !atomic_load(&held) ? window_frames / seconds : 0;
            /* Segments arrive every two seconds: the uploader averages over a few. */
            stats.kbps = live || stats.state == WAITING ? s.kbps : 0;
            stats.dropped = s.dropped_frames;
            stats.queued = s.queued;
            stats.uploaded = s.bytes;
            pthread_mutex_unlock(&stats_mutex);
            window = now;
            window_frames = 0;
        }
    }
    return 0;
}

static void *run_dash(void *argument) {
    struct config *c = argument;
    size_t ca_len;
    char *ca_owned;
    const char *ca = trust(&ca_len, &ca_owned);
    char error[200] = "";
    int result = -1;
    struct dash *d = NULL;
    lower_priority();
    log_line("starting DASH upload");
    /* Pictures come first: no broadcast is created when there is nothing to send. */
    struct media *m = media_open(error, sizeof error);
    struct youtube_live live = {"", ""};
    const char *url = c->dash;
    int ready = m ? await_pictures(m, error, sizeof error) : -1;
    if (ready == 1 && !*url) {
        set_state(CONNECTING, "");
        log_line("creating a YouTube broadcast");
        struct media_status picture;
        media_status(m, &picture);
        char title[400];
        config_title(c, title, sizeof title);
        log_line("broadcast title: %s", title);
        url = youtube_go_live(title, c->description, c->privacy, c->kids, picture.height, &cancel, &live, error,
                              sizeof error)
                  ? NULL : live.ingest;
        if (url) log_line("broadcast %s created", live.broadcast);
    }
    if (ready == 1 && url) result = dash_session(&d, url, ca, ca_len, m, error, sizeof error);
    dash_close(d);
    media_close(m);
    if (*live.broadcast) youtube_complete(live.broadcast);
    if (atomic_load(&cancel)) result = 0; /* stopped by the user while preparing */
    if (!result) {
        set_state(IDLE, "");
        notify("Трансляция остановлена", "Stream stopped");
    } else {
        set_state(FAILED, error);
        log_line("error: %s", error);
        notify("Трансляция DASH прервана", "DASH stream ended with an error");
    }
    pthread_mutex_lock(&stats_mutex);
    stats.live_since = 0;
    stats.queued = 0;
    memset(&stats.media, 0, sizeof stats.media);
    pthread_mutex_unlock(&stats_mutex);
    free(ca_owned);
    free(c);
    atomic_store(&working, 0);
    return NULL;
}

static void *run(void *argument) {
    struct config *c = argument;
    const struct preset *p = preset_find(c->preset);
    struct rtmp_url url;
    rtmp_url_parse(c->url, &url);
    size_t host_len = strlen(url.host);
    int youtube = host_len > 12 && !strcasecmp(url.host + host_len - 12, ".youtube.com");
    uint8_t *frame = malloc(SOURCE_FRAME_MAX + 5);
    size_t ca_len;
    char *ca_owned;
    const char *ca = trust(&ca_len, &ca_owned);
    int outage = 0, ever_live = 0;
    unsigned delay = 1;
    lower_priority();
    while (frame && !atomic_load(&cancel)) {
        set_state(CONNECTING, NULL);
        log_line("connecting to %s://%s:%d (%s)", url.tls ? "rtmps" : "rtmp", url.host, url.port, p->id);
        char error[200] = "";
        struct source *s = source_open(p->width, p->height, p->fps, p->kbps, p->level);
        struct rtmp *r = s ? rtmp_open(c->url, c->key, ca, ca_len, source_codec() == SOURCE_HEVC ? "hvc1" : NULL,
                                  &cancel, error, sizeof error) : NULL;
        if (r) {
            set_state(LIVE, "");
            pthread_mutex_lock(&stats_mutex);
            if (!ever_live) stats.live_since = now_us();
            else stats.reconnects++;
            pthread_mutex_unlock(&stats_mutex);
            if (!ever_live)
                notify(youtube ? "Трансляция на YouTube запущена (тестовый сигнал)"
                               : "Трансляция запущена (тестовый сигнал)",
                       youtube ? "YouTube stream started (test signal)" : "Stream started (test signal)");
            else if (outage)
                notify("Связь с RTMP-сервером восстановлена", "RTMP connection restored");
            ever_live = 1;
            outage = 0;
            int64_t began = now_us();
            if (broadcast(r, s, p, frame)) snprintf(error, sizeof error, "%s", rtmp_error(r));
            if (now_us() - began > 30000000) delay = 1; /* it was a working session */
            rtmp_close(r);
        } else if (!s) {
            snprintf(error, sizeof error, "out of memory");
        }
        source_close(s);
        if (atomic_load(&cancel)) break;
        set_state(FAILED, *error ? error : "connection lost");
        log_line("error: %s; retry in %u s", *error ? error : "connection lost", delay);
        if (!outage) {
            if (ever_live) notify("Потеряна связь с RTMP-сервером, переподключаюсь", "RTMP connection lost, reconnecting");
            else notify("Не удалось подключиться к RTMP-серверу, повторяю", "Cannot connect to the RTMP server, retrying");
            outage = 1;
        }
        for (unsigned i = 0; i < delay * 10 && !atomic_load(&cancel); i++) pause_us(100000);
        delay = delay < 16 ? delay * 2 : 30;
    }
    int stopped = atomic_load(&cancel);
    set_state(stopped ? IDLE : FAILED, stopped ? "" : "out of memory");
    pthread_mutex_lock(&stats_mutex);
    stats.live_since = 0;
    pthread_mutex_unlock(&stats_mutex);
    if (stopped) notify("Трансляция остановлена", "Stream stopped");
    free(frame);
    free(ca_owned);
    free(c);
    atomic_store(&working, 0);
    return NULL;
}

int stream_start(char *error, size_t max) {
    pthread_mutex_lock(&control_mutex);
    struct config *c = NULL;
    pthread_attr_t attr;
    int result = -1;
    if (joinable && atomic_load(&working)) { snprintf(error, max, "already running"); goto out; }
    if (joinable) { /* it ended with an error: clear it away and start afresh */
        pthread_join(worker, NULL);
        joinable = 0;
    }
    c = malloc(sizeof *c);
    if (!c) { snprintf(error, max, "out of memory"); goto out; }
    *c = config_get();
    int dash = !strcmp(c->output, "dash");
    if (dash && !*c->dash && !youtube_linked()) {
        snprintf(error, max, "link a YouTube account or enter a DASH ingestion URL first");
        goto out;
    }
    if (!dash && !*c->key) { snprintf(error, max, "enter and save the stream key first"); goto out; }
    atomic_store(&cancel, 0);
    atomic_store(&held, 0);
    pthread_mutex_lock(&stats_mutex);
    memset(&stats, 0, sizeof stats);
    stats.state = CONNECTING;
    snprintf(stats.preset, sizeof stats.preset, "%s", dash ? "vp9" : c->preset);
    stats.source = dash ? media_name() : source_name();
    pthread_mutex_unlock(&stats_mutex);
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    atomic_store(&working, 1);
    if (pthread_create(&worker, &attr, dash ? run_dash : run, c)) {
        snprintf(error, max, "could not start the stream thread");
        atomic_store(&working, 0);
        set_state(IDLE, NULL);
    } else {
        joinable = 1;
        c = NULL;
        result = 0;
    }
    pthread_attr_destroy(&attr);
out:
    free(c);
    pthread_mutex_unlock(&control_mutex);
    return result;
}

void stream_stop(void) {
    pthread_mutex_lock(&control_mutex);
    if (joinable) {
        atomic_store(&cancel, 1);
        pthread_join(worker, NULL);
        joinable = 0;
    }
    pthread_mutex_unlock(&control_mutex);
}

int stream_pause(int on, char *error, size_t max) {
    pthread_mutex_lock(&stats_mutex);
    int dash = stats.state != IDLE && stats.state != FAILED && !strcmp(stats.preset, "vp9");
    if (dash) atomic_store(&held, on);
    pthread_mutex_unlock(&stats_mutex);
    if (!dash) { snprintf(error, max, "only a running DASH stream can be paused"); return -1; }
    log_line("sending %s", on ? "paused" : "resumed");
    return 0;
}

int stream_running(void) { return atomic_load(&working); }

/* Does not take control_mutex: status stays available while a stop is in progress. */
int stream_active(void) {
    pthread_mutex_lock(&stats_mutex);
    int active = stats.state != IDLE;
    pthread_mutex_unlock(&stats_mutex);
    return active;
}

size_t stream_status_json(char *out, size_t max) {
    char error[1300];
    pthread_mutex_lock(&stats_mutex);
    json_escape(error, sizeof error, stats.error);
    long long uptime = stats.live_since ? (now_us() - stats.live_since) / 1000000 : 0;
    int n = snprintf(out, max,
                     "\"state\":\"%s\",\"source\":\"%s\",\"preset\":\"%s\",\"fps\":%.1f,\"kbps\":%.0f,"
                     "\"dropped\":%llu,\"reconnects\":%llu,\"uptime\":%lld,\"video\":%s,\"audio\":%s,\"width\":%d,"
                     "\"height\":%d,\"gaps\":%llu,\"backlog\":%u,\"audio_backlog\":%u,\"queued\":%u,\"queue\":%d,\"uploaded\":%llu,"
                     "\"error\":\"%s\"",
                     stats.state != IDLE && stats.state != FAILED && atomic_load(&held) ? "paused" : STATE_NAMES[stats.state],
                     stats.source ? stats.source : source_name(), stats.preset, stats.fps, stats.kbps, stats.dropped,
                     stats.reconnects, uptime, stats.media.video ? "true" : "false", stats.media.audio ? "true" : "false",
                     stats.media.width, stats.media.height, stats.media.gaps, stats.media.backlog, stats.media.audio_backlog,
                     stats.queued,
                     DASH_QUEUE, stats.uploaded, error);
    pthread_mutex_unlock(&stats_mutex);
    return n < 0 || (size_t)n >= max ? 0 : (size_t)n;
}
