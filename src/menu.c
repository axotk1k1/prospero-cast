#include "menu.h"
#include "app.h"
#include "hud.h"
#ifdef __PROSPERO__
#include "video_overlay.h"
#else
static void video_show(const struct hud *h) { (void)h; } /* no game to draw into */
static int video_can_draw(void) { return 0; }
#endif
#include "stream.h"
#include "youtube.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Notifications queue up on the console: a view is shown only once the selection rests. */
#define REST_MS 500
#define GAP_MS 1500
#define IDLE_MS 20000 /* the game's controller is held while the menu is open */

enum { GO, PAUSE, VISIBILITY, LINK, TELEMETRY, QUIT, TILES };

static struct {
    int open, tile, confirm, due, port;
    int drawn; /* the last view went to the screen, not into a notification */
    int64_t pressed, shown, painted;
    char note[96]; /* in the drawn menu, under the tiles */
} m;
static atomic_int stopping_stream;

struct figures { char state[16]; double kbps; long long dropped, uptime; int video, audio, active; };

static struct figures figures(void) {
    struct figures f = {.state = "idle"};
    char *json = malloc(4096), value[32];
    if (json) {
        json[0] = '{';
        size_t n = stream_status_json(json + 1, 4000);
        strcpy(json + 1 + n, "}");
        if (json_get(json, "state", value, sizeof value) == 1) snprintf(f.state, sizeof f.state, "%.15s", value);
        if (json_get(json, "kbps", value, sizeof value) == 1) f.kbps = atof(value);
        if (json_get(json, "dropped", value, sizeof value) == 1) f.dropped = atoll(value);
        if (json_get(json, "uptime", value, sizeof value) == 1) f.uptime = atoll(value);
        f.video = json_get(json, "video", value, sizeof value) == 1 && !strcmp(value, "true");
        f.audio = json_get(json, "audio", value, sizeof value) == 1 && !strcmp(value, "true");
        free(json);
    }
    f.active = stream_active() && strcmp(f.state, "idle") && strcmp(f.state, "error");
    return f;
}

static const char *state_word(const struct figures *f) {
    if (!strcmp(f->state, "live")) return "● LIVE";
    if (!strcmp(f->state, "paused")) return "PAUSED";
    if (!strcmp(f->state, "error")) return "ERROR";
    return f->active ? "WAIT" : "READY";
}

static void say(const char *ru, const char *en);
static const char *tile_name(int tile, const struct figures *f, const struct config *c);

/* Keeps the drawn menu (video_overlay.c) up to date. */
static void paint(int64_t now) {
    struct figures f = figures();
    struct config c = config_get();
    struct hud h;
    memset(&h, 0, sizeof h);
    snprintf(h.state, sizeof h.state, "%s", strstr(state_word(&f), "LIVE") ? "LIVE" : state_word(&f));
    snprintf(h.format, sizeof h.format, "%s", !strcmp(c.output, "dash") ? "VP9 1080p60" : "RTMP test");
    h.uptime = f.uptime;
    h.drops = f.dropped;
    h.mbps = f.kbps / 1000;
    for (int i = 0; i < TILES; i++) snprintf(h.tiles[i], sizeof h.tiles[i], "%s", tile_name(i, &f, &c));
    h.selected = m.tile;
    h.confirm = m.confirm;
    h.video = f.video;
    h.audio = f.audio;
    snprintf(h.note, sizeof h.note, "%s", m.note);
    snprintf(h.hotkey, sizeof h.hotkey, "%s", hotkey_find(c.overlay_hotkey)->label);
    video_show(&h);
    m.painted = now;
}

/* An answer to an action: a notification, and a line in the drawn menu if that is up. */
static void say(const char *ru, const char *en) {
    snprintf(m.note, sizeof m.note, "%s", en); /* the drawn letters are Latin */
    if (m.open && video_can_draw()) {
        log_line("menu: %s", en);
        return;
    }
    char a[900], b[900];
    snprintf(a, sizeof a, APP_TITLE " | %s", ru);
    snprintf(b, sizeof b, APP_TITLE " | %s", en);
    notify(a, b);
}
static void say_same(const char *text) { say(text, text); }

static const char *tile_name(int tile, const struct figures *f, const struct config *c) {
    switch (tile) {
    case GO: return f->active ? "Stop Stream" : "Go Live";
    case PAUSE: return !strcmp(f->state, "paused") ? "Resume Stream" : "Pause Stream";
    case VISIBILITY:
        return !strcmp(c->privacy, "public") ? "Public" : !strcmp(c->privacy, "unlisted") ? "Unlisted" : "Private";
    case LINK: return "Link / QR";
    case TELEMETRY: return "Telemetry";
    default: return "Quit ELF";
    }
}

static void view(int64_t now) {
    paint(now);
    m.shown = now;
    m.due = 0;
    m.drawn = video_can_draw();
    if (m.drawn) return; /* it is on the screen */
    struct figures f = figures();
    struct config c = config_get();
    const char *dash = !strcmp(c.output, "dash") ? "VP9 1080p60" : "RTMP test";
    long long t = f.uptime;
    char ru[700], en[700];
    if (m.confirm) {
        snprintf(ru, sizeof ru, "%s? × ещё раз: да | ○ нет", tile_name(m.tile, &f, &c));
        snprintf(en, sizeof en, "%s? × again: yes | ○ no", tile_name(m.tile, &f, &c));
    } else {
        char top[200], tile[64];
        snprintf(top, sizeof top, "%s %s %lld:%02lld:%02lld | ◀ [%d/%d %s] ▶", state_word(&f), dash, t / 3600,
                 t / 60 % 60, t % 60, m.tile + 1, TILES, tile_name(m.tile, &f, &c));
        snprintf(tile, sizeof tile, "%.1f Mbps, drops %lld", f.kbps / 1000, f.dropped);
        const struct hotkey *k = hotkey_find(c.overlay_hotkey);
        snprintf(ru, sizeof ru, "%s | %s | × выбрать ○ закрыть (%s)", top, tile, k->label);
        snprintf(en, sizeof en, "%s | %s | × select ○ close (%s)", top, tile, k->label);
    }
    say(ru, en);
}

void menu_set_panel(int port) { m.port = port; }
int menu_is_open(void) { return m.open; }

void menu_open(int64_t now) {
    m.open = 1;
    m.tile = m.confirm = 0;
    m.note[0] = 0;
    m.pressed = now;
    log_line("menu opened");
    view(now);
    /* Writing into the picture is no proof that it shows: say once that the menu is up. */
    if (m.drawn) notify(APP_TITLE " | меню в кадре (○ закрыть)", APP_TITLE " | menu on screen (○ close)");
}

void menu_close(const char *by) {
    if (!m.open) return;
    int drawn = video_can_draw();
    m.open = m.confirm = m.due = 0;
    video_show(NULL);
    log_line("menu closed by %s", by);
    if (!drawn) say("меню закрыто", "menu closed");
}

static void *stop_thread(void *unused) {
    (void)unused;
    stream_stop(); /* ending a broadcast takes a while; the controller must not wait for it */
    atomic_store(&stopping_stream, 0);
    return NULL;
}

static void stop_in_background(void) {
    pthread_t thread;
    if (atomic_exchange(&stopping_stream, 1)) return;
    if (pthread_create(&thread, NULL, stop_thread, NULL)) {
        atomic_store(&stopping_stream, 0);
        say_same("Stop failed: use the web panel");
    } else pthread_detach(thread);
}

static void show_link(void) {
    char *json = malloc(8192), broadcast[64] = "", host[64];
    if (json && youtube_status_json(json, 8192)) (void)json_path(json, "broadcast", broadcast, sizeof broadcast);
    free(json);
    char ru[400], en[400], panel[100] = "";
    if (lan_address(host, sizeof host)) snprintf(panel, sizeof panel, "http://%s:%d/overlay", host, m.port);
    if (*broadcast) {
        snprintf(ru, sizeof ru, "https://youtu.be/%s | QR: %s", broadcast, *panel ? panel : "в веб-панели");
        snprintf(en, sizeof en, "https://youtu.be/%s | QR: %s", broadcast, *panel ? panel : "in the web panel");
    } else {
        snprintf(ru, sizeof ru, "эфира нет | панель: %s", *panel ? panel : "адрес неизвестен");
        snprintf(en, sizeof en, "no broadcast | panel: %s", *panel ? panel : "address unknown");
    }
    say(ru, en);
}

static void show_figures(void) {
    struct figures f = figures();
    char text[300];
    snprintf(text, sizeof text, "YouTube DASH | %s | %.1f Mbps | drops %lld | VP9 Ring %s | Opus 48k %s", state_word(&f),
             f.kbps / 1000, f.dropped, f.video ? "●" : "○", f.audio ? "●" : "○");
    say_same(text);
}

static void next_visibility(const struct config *c) {
    const char *next = !strcmp(c->privacy, "private") ? "unlisted" : !strcmp(c->privacy, "unlisted") ? "public" : "private";
    char body[48];
    snprintf(body, sizeof body, "{\"privacy\":\"%s\"}", next);
    const char *error = config_apply(body);
    if (error) say_same(error);
}

static void activate(int64_t now) {
    struct figures f = figures();
    struct config c = config_get();
    int critical = m.tile == GO || m.tile == QUIT || (m.tile == PAUSE && f.active && strcmp(f.state, "paused"));
    if (critical && !m.confirm) {
        m.confirm = 1;
        view(now);
        return;
    }
    m.confirm = 0;
    char error[200] = "";
    switch (m.tile) {
    case GO:
        menu_close("an action");
        if (f.active) stop_in_background();
        else if (stream_start(error, sizeof error)) say_same(error);
        else say("запуск эфира", "going live");
        break;
    case PAUSE:
        if (!f.active || stream_pause(strcmp(f.state, "paused") != 0, error, sizeof error))
            say("паузу можно поставить только в эфире DASH", "only a running DASH stream can be paused");
        else view(now);
        break;
    case VISIBILITY:
        if (f.active) say("видимость меняется только между эфирами", "visibility changes between broadcasts only");
        else {
            next_visibility(&c);
            view(now);
        }
        break;
    case LINK: show_link(); break;
    case TELEMETRY: show_figures(); break;
    default:
        menu_close("an action");
        app_quit();
    }
}

void menu_key(enum menu_key key, int64_t now) {
    if (!m.open) return;
    m.pressed = now;
    m.note[0] = 0;
    if (key == KEY_CIRCLE) {
        if (!m.confirm) menu_close("circle");
        else {
            m.confirm = 0;
            view(now);
        }
    } else if (key == KEY_CROSS) {
        activate(now);
    } else {
        m.confirm = 0; /* moving away answers "no" */
        m.tile = (m.tile + (key == KEY_LEFT ? TILES - 1 : 1)) % TILES;
        m.due = 1;
    }
    if (m.open) paint(now);
}

void menu_tick(int64_t now) {
    if (!m.open) return;
    if (now - m.pressed > IDLE_MS) menu_close("twenty seconds without a button");
    else if (m.drawn && !video_can_draw()) view(now); /* drawing was given up */
    else if (m.due && (video_can_draw() || (now - m.pressed >= REST_MS && now - m.shown >= GAP_MS))) view(now);
    else if (now - m.painted >= 500) paint(now);
}
