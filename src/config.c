#include "app.h"
#include "dash.h"
#include "rtmp.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

/* id, width, height, fps, kbps, H.264 level */
#define SHOULDERS (0x00000400u | 0x00000800u) /* L1 + R1 */
const struct hotkey HOTKEYS[5] = {
    {"touchpad", SHOULDERS | 0x00100000u, "L1+R1+Touchpad"},
    {"right", SHOULDERS | 0x00000020u, "L1+R1+▶"},
    {"left", SHOULDERS | 0x00000080u, "L1+R1+◀"},
    {"up", SHOULDERS | 0x00000010u, "L1+R1+▲"},
    {"down", SHOULDERS | 0x00000040u, "L1+R1+▼"},
};

const struct hotkey *hotkey_find(const char *id) {
    for (size_t i = 0; i < sizeof HOTKEYS / sizeof *HOTKEYS; i++)
        if (!strcmp(HOTKEYS[i].id, id)) return &HOTKEYS[i];
    return NULL;
}

const struct preset PRESETS[4] = {
    {"720p30", 1280, 720, 30, 3500, 31},
    {"720p60", 1280, 720, 60, 5000, 32},
    {"1080p30", 1920, 1080, 30, 6000, 40},
    {"1080p60", 1920, 1080, 60, 9000, 42},
};

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static char path[600];
static struct config current = {.url = "rtmp://a.rtmp.youtube.com/live2", .output = "dash", .overlay_hotkey = "touchpad", .preset = "720p30",
                                .title = "PS5", .privacy = "private", .title_auto = 1,
                                .audio = 1, .volume = 100, .lang = "ru"};

const struct preset *preset_find(const char *id) {
    for (size_t i = 0; i < sizeof PRESETS / sizeof *PRESETS; i++)
        if (!strcmp(PRESETS[i].id, id)) return &PRESETS[i];
    return NULL;
}

/* Where a stream key would be sent. A saved key must not follow a changed destination. */
static int same_destination(const char *a, const char *b) {
    struct rtmp_url x, y;
    if (rtmp_url_parse(a, &x) || rtmp_url_parse(b, &y)) return 0;
    /* The plain and TLS YouTube ingests share keys; switching to TLS must keep it. */
    const char *yt = ".rtmp.youtube.com", *yts = ".rtmps.youtube.com";
    size_t nx = strlen(x.host), ny = strlen(y.host);
    int xy = (nx > strlen(yt) && !strcasecmp(x.host + nx - strlen(yt), yt)) ||
             (nx > strlen(yts) && !strcasecmp(x.host + nx - strlen(yts), yts));
    int yy = (ny > strlen(yt) && !strcasecmp(y.host + ny - strlen(yt), yt)) ||
             (ny > strlen(yts) && !strcasecmp(y.host + ny - strlen(yts), yts));
    if (xy && yy) return 1;
    /* Other servers: same address, port and TLS setting. */
    return !strcasecmp(x.host, y.host) && x.port == y.port && x.tls == y.tls;
}

static int printable(const char *s) {
    for (; *s; s++)
        if ((unsigned char)*s <= 0x20 || (unsigned char)*s >= 0x7f) return 0;
    return 1;
}

/* Applies the members of json to *c. */
static const char *merge(struct config *c, const char *json) {
    struct config next = *c;
    char value[URL_MAX], key[KEY_MAX] = "";
    int r, url_changed = 0;

    if ((r = json_get(json, "url", value, sizeof value)) < 0) return "bad request or URL too long";
    if (r) {
        struct rtmp_url parsed;
        if (rtmp_url_parse(value, &parsed)) return "URL must look like rtmp://host/app or rtmps://host/app";
        url_changed = strcmp(value, c->url) && !same_destination(c->url, value);
        snprintf(next.url, sizeof next.url, "%s", value);
    }
    if ((r = json_get(json, "key", key, sizeof key)) < 0) return "bad request or key too long";
    if (r && *key) {
        if (!printable(key)) return "stream key may not contain spaces or non-ASCII characters";
        memcpy(next.key, key, sizeof next.key);
    } else if (url_changed) {
        next.key[0] = 0; /* new server: the old key is forgotten */
    }
    if ((r = json_get(json, "key_clear", value, sizeof value)) < 0) return "bad flag";
    if (r && !strcmp(value, "true")) next.key[0] = 0;
    if ((r = json_get(json, "dash", value, sizeof value)) < 0) return "bad request or DASH URL too long";
    if (r && *value) {
        struct dash_url parsed;
        if (dash_url_parse(value, &parsed)) return "DASH URL must be https://… and end with file=";
        snprintf(next.dash, sizeof next.dash, "%s", value);
    }
    if ((r = json_get(json, "output", value, sizeof value)) < 0) return "bad output";
    if (r) {
        if (strcmp(value, "rtmp") && strcmp(value, "dash")) return "unknown output";
        snprintf(next.output, sizeof next.output, "%.7s", value);
    }
    if ((r = json_get(json, "dash_clear", value, sizeof value)) < 0) return "bad flag";
    if (r && !strcmp(value, "true")) next.dash[0] = 0;
    if ((r = json_get(json, "title", value, sizeof value)) < 0) return "title too long";
    if (r) {
        size_t letters = 0;
        for (const char *p = value; *p; p++) {
            if ((unsigned char)*p < 0x20 || *p == '<' || *p == '>') return "title has characters YouTube refuses";
            letters += (*p & 0xC0) != 0x80;
        }
        if (!letters || letters > 100 || strlen(value) >= sizeof next.title) return "title must be 1 to 100 characters";
        memcpy(next.title, value, strlen(value) + 1);
    }
    char description[DESCRIPTION_MAX];
    if ((r = json_get(json, "description", description, sizeof description)) < 0) return "description too long";
    if (r) {
        size_t letters = 0;
        for (const char *p = description; *p; p++) {
            if (((unsigned char)*p < 0x20 && *p != '\n' && *p != '\r' && *p != '\t') || *p == '<' || *p == '>')
                return "description has characters YouTube refuses";
            letters += (*p & 0xC0) != 0x80;
        }
        if (letters > 900) return "description must be at most 900 characters";
        memcpy(next.description, description, strlen(description) + 1);
    }
    if ((r = json_get(json, "privacy", value, sizeof value)) < 0) return "bad privacy";
    if (r) {
        if (strcmp(value, "private") && strcmp(value, "unlisted") && strcmp(value, "public")) return "unknown privacy";
        snprintf(next.privacy, sizeof next.privacy, "%.9s", value);
    }
    if ((r = json_get(json, "kids", value, sizeof value)) < 0) return "bad flag";
    if (r) next.kids = !strcmp(value, "true");
    if ((r = json_get(json, "title_auto", value, sizeof value)) < 0) return "bad flag";
    if (r) next.title_auto = !strcmp(value, "true");
    if ((r = json_get(json, "overlay_hotkey", value, sizeof value)) < 0) return "bad shortcut";
    if (r) {
        if (!hotkey_find(value)) return "unknown shortcut";
        snprintf(next.overlay_hotkey, sizeof next.overlay_hotkey, "%.9s", value);
    }
    if ((r = json_get(json, "preset", value, sizeof value)) < 0) return "bad preset";
    if (r) {
        if (!preset_find(value)) return "unknown preset";
        snprintf(next.preset, sizeof next.preset, "%.15s", value);
    }
    if ((r = json_get(json, "audio", value, sizeof value)) < 0) return "bad audio flag";
    if (r) next.audio = !strcmp(value, "true") || !strcmp(value, "1");
    if ((r = json_get(json, "volume", value, sizeof value)) < 0) return "bad volume";
    if (r) {
        int v = atoi(value);
        next.volume = v < 0 ? 0 : v > 100 ? 100 : v;
    }
    if ((r = json_get(json, "lang", value, sizeof value)) < 0) return "bad language";
    if (r) snprintf(next.lang, sizeof next.lang, "%s", strcmp(value, "en") ? "ru" : "en");
    *c = next;
    return NULL;
}

void make_parents(const char *file) {
    char dir[640];
    if ((size_t)snprintf(dir, sizeof dir, "%s", file) >= sizeof dir) return;
    for (char *p = dir + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        (void)mkdir(dir, 0755); /* a real obstacle shows when the file is opened */
        *p = '/';
    }
}

int save_private(const char *file, const char *text, size_t length) {
    char part[640];
    snprintf(part, sizeof part, "%s.part", file);
    make_parents(file);
    unlink(part);
    int fd = open(part, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return -1;
    int failure = 0;
    for (size_t at = 0; at < length && !failure;) { /* unbuffered: nothing to flush but the disk's */
        ssize_t n = write(fd, text + at, length - at);
        if (n > 0) at += (size_t)n;
        else if (n < 0 && errno != EINTR) failure = errno;
        else if (!n) failure = ENOSPC;
    }
    if (!failure && fsync(fd)) failure = errno;
    if (close(fd) && !failure) failure = errno;
    if (!failure && rename(part, file)) failure = errno;
    if (failure) {
        unlink(part);
        errno = failure;
        return -1;
    }
    /* The new name too, where the system allows it. */
    char *slash = strrchr(part, '/');
    if (slash && slash != part) {
        *slash = 0;
        int dir = open(part, O_RDONLY);
        if (dir >= 0) {
            (void)fsync(dir);
            close(dir);
        }
    }
    return 0;
}

static int save(const struct config *c) {
    char url[URL_MAX * 2], key[KEY_MAX * 2], dash[URL_MAX * 2], title[sizeof c->title * 2],
         description[DESCRIPTION_MAX * 6], text[24576];
    json_escape(url, sizeof url, c->url);
    json_escape(key, sizeof key, c->key);
    json_escape(dash, sizeof dash, c->dash);
    json_escape(title, sizeof title, c->title);
    json_escape(description, sizeof description, c->description);
    int n = snprintf(text, sizeof text,
                     "{\"url\":\"%s\",\"key\":\"%s\",\"dash\":\"%s\",\"output\":\"%s\",\"title\":\"%s\","
                     "\"description\":\"%s\",\"privacy\":\"%s\",\"kids\":%s,\"title_auto\":%s,\"overlay_hotkey\":\"%s\",\"preset\":\"%s\",\"audio\":%s,\"volume\":%d,\"lang\":\"%s\"}\n",
                     url, key, dash, c->output, title, description, c->privacy, c->kids ? "true" : "false",
                     c->title_auto ? "true" : "false",
                     c->overlay_hotkey, c->preset,
                     c->audio ? "true" : "false", c->volume, c->lang);
    if (n < 0 || (size_t)n >= sizeof text) return -1;
    return save_private(path, text, (size_t)n);
}

static char data_dir[500];

int feature_off(const char *name) {
    char file[600];
    if (!*data_dir) return 0;
    snprintf(file, sizeof file, "%s/off-%s", data_dir, name);
    FILE *f = fopen(file, "rb"); /* access() is not trusted in the console's sandbox */
    if (f) fclose(f);
    return f != NULL;
}

void config_init(const char *dir) {
    snprintf(data_dir, sizeof data_dir, "%s", dir);
    log_line("switches: pad %s, overlay %s, game %s", feature_off("pad") ? "OFF" : "on",
             feature_off("overlay") ? "OFF" : "on", feature_off("game") ? "OFF" : "on");
    snprintf(path, sizeof path, "%s/config.json", dir);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char text[24576];
    size_t n = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    text[n] = 0;
    const char *error = merge(&current, text);
    if (error) log_line("config.json ignored: %s", error);
    else log_line("settings loaded from %s", path);
}

struct config config_get(void) {
    pthread_mutex_lock(&mutex);
    struct config c = current;
    pthread_mutex_unlock(&mutex);
    return c;
}

const char *config_apply(const char *json) {
    pthread_mutex_lock(&mutex);
    struct config next = current;
    const char *error = merge(&next, json);
    static char failure[700]; /* written under the mutex, read right after */
    if (!error && save(&next)) {
        snprintf(failure, sizeof failure, "could not write %s: %s", path, strerror(errno));
        log_line("%s", failure);
        error = failure;
    }
    if (!error) current = next;
    pthread_mutex_unlock(&mutex);
    return error;
}

void config_title(const struct config *c, char *out, size_t max) {
    char game[160];
    if (c->title_auto && game_current(game, sizeof game)) {
        /* 100 characters at most, and none that YouTube refuses */
        char name[160];
        size_t n = 0;
        for (const char *p = game; *p && n < sizeof name - 1; p++)
            if ((unsigned char)*p >= 0x20 && *p != '<' && *p != '>') name[n++] = *p;
        name[n] = 0;
        utf8_trim(name);
        static const char SUFFIX[] = " Streaming Gameplay";
        size_t letters = 0, keep = 0;
        for (size_t i = 0; name[i]; i++) {
            if ((name[i] & 0xC0) != 0x80) {
                if (letters + sizeof SUFFIX - 1 >= 100) break;
                letters++;
            }
            keep = i + 1;
        }
        while (name[keep] && (name[keep] & 0xC0) == 0x80) keep++;
        snprintf(out, max, "%.*s%s", (int)keep, name, SUFFIX);
        return;
    }
    snprintf(out, max, "%s", c->title);
}
