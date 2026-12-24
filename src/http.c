/* The web panel: static page and a small JSON API. Trusted-LAN design with two browser
 * defences: the Host header must be an address (no DNS rebinding) and every change needs
 * a custom request header (no cross-site forms). The stream key is write-only. */
#include "app.h"
#include "dash.h"
#include "pad_hotkey.h"
#include "stream.h"
#include "youtube.h"
#include "overlay.h"
#include "qr.h"
#include "ui.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef __PROSPERO__
#include "shell_overlay.h"
#include <sys/sysctl.h>
#include <sys/user.h>
#endif

#define REQUEST_MAX 16384
#define CLIENTS_MAX 16 /* browsers open several idle connections ahead of use */

static atomic_int quitting, clients, hud_toggle_seq;
void app_quit(void) { atomic_store(&quitting, 1); }
static pthread_mutex_t probe_mutex = PTHREAD_MUTEX_INITIALIZER;
static char data_dir[512];
static int serving; /* the port */

static void send_all(int fd, const void *data, size_t n) {
    const char *p = data;
    while (n) {
        ssize_t w = send(fd, p, n, 0);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return;
        p += w;
        n -= (size_t)w;
    }
}
static void respond(int fd, int status, const char *type, const void *body, size_t n) {
    char head[512];
    int h = snprintf(head, sizeof head,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n"
                     "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\n"
                     "Referrer-Policy: no-referrer\r\n\r\n",
                     status, status < 300 ? "OK" : "Error", type, n);
    send_all(fd, head, (size_t)h);
    send_all(fd, body, n);
}
static void reply(int fd, int status, const char *error) {
    char escaped[1200], body[1300];
    json_escape(escaped, sizeof escaped, error ? error : "");
    int n = snprintf(body, sizeof body, "{\"ok\":%s,\"error\":\"%s\"}", error ? "false" : "true", escaped);
    respond(fd, status, "application/json", body, (size_t)n);
}

/* Copies a header value; returns 0 when the header is absent. */
static int header(const char *request, const char *name, char *out, size_t max) {
    size_t n = strlen(name);
    for (const char *p = strstr(request, "\r\n"); p && strncmp(p, "\r\n\r\n", 4); p = strstr(p + 2, "\r\n")) {
        const char *line = p + 2;
        if (!strncasecmp(line, name, n) && line[n] == ':') {
            line += n + 1;
            while (*line == ' ') line++;
            size_t len = strcspn(line, "\r\n");
            snprintf(out, max, "%.*s", (int)len, line);
            return 1;
        }
    }
    return 0;
}

static int host_allowed(const char *host) {
    char name[128];
    unsigned char address[16];
    if ((size_t)snprintf(name, sizeof name, "%.127s", host) >= sizeof name - 1) return 0;
    if (*name == '[') {
        char *end = strchr(name, ']');
        if (!end) return 0;
        *end = 0;
        return inet_pton(AF_INET6, name + 1, address) == 1;
    }
    char *colon = strchr(name, ':');
    if (colon) *colon = 0;
    return !strcasecmp(name, "localhost") || inet_pton(AF_INET, name, address) == 1;
}

static void api_status(int fd) {
    char stream[2048], *body = malloc(48 * 1024), *log = malloc(40 * 1024);
    if (body && log && stream_status_json(stream, sizeof stream)) {
        log_json(log, 40 * 1024);
        struct config c = config_get();
        const struct hotkey *k = hotkey_find(c.overlay_hotkey);
        char game[160], game_json[400], title[400], title_json[800], firmware[16];
        (void)game_current(game, sizeof game);
        json_escape(game_json, sizeof game_json, game);
        config_title(&c, title, sizeof title);
        json_escape(title_json, sizeof title_json, title);
        firmware_text(firmware, sizeof firmware);
        int n = snprintf(body, 48 * 1024,
                         "{\"app\":\"" APP_NAME "\",\"version\":\"" APP_VERSION "\",\"hotkey\":\"%s\","
                         "\"hotkey_label\":\"%s\",\"firmware\":\"%s\",\"game\":\"%s\",\"auto_title\":\"%s\",%s,\"log\":%s}",
                         k->id, k->label, firmware, game_json, title_json, stream, log);
        respond(fd, 200, "application/json", body, (size_t)n);
    } else reply(fd, 500, "out of memory");
    free(body);
    free(log);
}

static void api_config(int fd) {
    struct config c = config_get();
    char url[URL_MAX * 2], title[sizeof c.title * 2], description[DESCRIPTION_MAX * 6],
         body[URL_MAX * 2 + sizeof title + sizeof description + 1024];
    json_escape(url, sizeof url, c.url);
    json_escape(title, sizeof title, c.title);
    json_escape(description, sizeof description, c.description);
    struct dash_url d = {0}; /* of the secret DASH URL only the server name is shown */
    char host[sizeof d.host * 2] = "";
    if (*c.dash && !dash_url_parse(c.dash, &d)) json_escape(host, sizeof host, d.host);
    int n = snprintf(body, sizeof body,
                     "{\"url\":\"%s\",\"output\":\"%s\",\"dash_host\":\"%s\",\"title\":\"%s\",\"description\":\"%s\","
                     "\"privacy\":\"%s\","
                     "\"kids\":%s,\"title_auto\":%s,\"overlay_hotkey\":\"%s\",\"key_set\":%s,\"preset\":\"%s\",\"audio\":%s,\"volume\":%d,\"lang\":\"%s\"}",
                     url, c.output, host, title, description, c.privacy, c.kids ? "true" : "false",
                     c.title_auto ? "true" : "false", c.overlay_hotkey, *c.key ? "true" : "false",
                     c.preset, c.audio ? "true" : "false", c.volume, c.lang);
    respond(fd, 200, "application/json", body, (size_t)n);
}

static void api_youtube(int fd) {
    char body[4096];
    size_t n = youtube_status_json(body, sizeof body);
    if (n) respond(fd, 200, "application/json", body, n);
    else reply(fd, 500, "status too long");
}

/* Connecting a UDP socket sends nothing: it only makes the system choose the outgoing
 * address. */
int lan_address(char *out, size_t max) {
    int s = socket(AF_INET, SOCK_DGRAM, 0), found = 0;
    struct sockaddr_in peer = {0}, own;
    peer.sin_family = AF_INET;
    peer.sin_port = htons(9);
    peer.sin_addr.s_addr = htonl(0xC0000201); /* 192.0.2.1, reserved for documentation */
    socklen_t length = sizeof own;
    if (s >= 0 && !connect(s, (struct sockaddr *)&peer, sizeof peer) &&
        !getsockname(s, (struct sockaddr *)&own, &length) && (ntohl(own.sin_addr.s_addr) >> 24) != 127)
        found = inet_ntop(AF_INET, &own.sin_addr, out, (socklen_t)max) != NULL;
    if (s >= 0) close(s);
    if (!found && max) *out = 0;
    return found;
}

/* Compact JSON snapshot for the SceShellUI in-game HUD overlay (no log array). */
static void api_hud_state(int fd) {
    char status[2048], yt[4096], broadcast[64] = "", watch[128] = "", host[INET_ADDRSTRLEN] = "", panel[128] = "",
         resolution[16], format[32], error[256] = "", escaped[1600], body[4096];
    status[0] = '{';
    size_t length = stream_status_json(status + 1, sizeof status - 2);
    if (!length) { reply(fd, 500, "status too long"); return; }
    strcpy(status + 1 + length, "}");
    /* The figures of /api/status under the HUD's names. */
    static const char *const KEYS[] = {"state", "uptime", "kbps", "dropped", "video", "audio", "height", "fps",
                                       "queued", "queue", "backlog", "audio_backlog"};
    enum { STATE, UPTIME, KBPS, DROPPED, VIDEO, AUDIO, HEIGHT, FPS, QUEUED, QUEUE, BACKLOG, AUDIO_BACKLOG, KEY_COUNT };
    char value[KEY_COUNT][24];
    for (int i = 0; i < KEY_COUNT; i++)
        if (json_get(status, KEYS[i], value[i], sizeof value[i]) != 1) strcpy(value[i], "0");
    (void)json_get(status, "error", error, sizeof error);
    json_escape(escaped, sizeof escaped, error);
    /* ERROR means given up; a failed connection that is being retried is still WAIT. */
    const char *state = !strcmp(value[STATE], "live") ? "LIVE"
                      : !strcmp(value[STATE], "paused") ? "PAUSED"
                      : !strcmp(value[STATE], "idle") ? "READY"
                      : !strcmp(value[STATE], "error") && !stream_running() ? "ERROR" : "WAIT";
    struct config c = config_get();
    const struct hotkey *k = hotkey_find(c.overlay_hotkey);
    if (!k) k = &HOTKEYS[0];
    if (youtube_status_json(yt, sizeof yt)) (void)json_path(yt, "broadcast", broadcast, sizeof broadcast);
    if (*broadcast) snprintf(watch, sizeof watch, "https://youtu.be/%s", broadcast);
    if (lan_address(host, sizeof host)) snprintf(panel, sizeof panel, "http://%s:%d/overlay", host, serving);
    if (!strcmp(c.output, "dash")) {
        int height = atoi(value[HEIGHT]);
        snprintf(resolution, sizeof resolution, "%dp60", height > 0 ? height : 1080);
        snprintf(format, sizeof format, "VP9 %s", resolution);
    } else {
        snprintf(resolution, sizeof resolution, "%s", c.preset);
        snprintf(format, sizeof format, "RTMP %s", c.preset);
    }
    int n = snprintf(body, sizeof body,
                     "{\"state\":\"%s\",\"elapsed_sec\":%s,\"resolution_fps\":\"%s\",\"bitrate_mbps\":%.1f,"
                     "\"drops\":%s,\"visibility\":\"%s\",\"watch_url\":\"%s\",\"vp9_active\":%s,"
                     "\"opus_active\":%s,\"hotkey_mask\":%u,\"error\":\"%s\","
                     "\"output\":\"%s\",\"format\":\"%s\",\"hotkey\":\"%s\",\"hotkey_label\":\"%s\","
                     "\"panel\":\"%s\",\"fps\":%s,\"queued\":%s,\"queue\":%s,\"backlog\":%s,"
                     "\"audio_backlog\":%s,\"toggle_seq\":%d}",
                     state, value[UPTIME], resolution, atof(value[KBPS]) / 1000, value[DROPPED], c.privacy, watch,
                     value[VIDEO], value[AUDIO], k->mask, escaped, c.output, format, k->id, k->label, panel,
                     value[FPS], value[QUEUED], value[QUEUE], value[BACKLOG], value[AUDIO_BACKLOG],
                     atomic_load(&hud_toggle_seq));
    if (n > 0 && (size_t)n < sizeof body) respond(fd, 200, "application/json", body, (size_t)n);
    else reply(fd, 500, "hud state too long");
}

/* Where other devices reach the panel. */
static void api_address(int fd) {
    char host[INET_ADDRSTRLEN], body[128];
    int n = lan_address(host, sizeof host)
                ? snprintf(body, sizeof body, "{\"panel\":\"http://%s:%d\"}", host, serving)
                : snprintf(body, sizeof body, "{\"panel\":\"\"}");
    respond(fd, 200, "application/json", body, (size_t)n);
}

/* Google sends the browser here after consent; the state value proves we asked. */
static void api_callback(int fd, const char *query) {
    char error[300] = "";
    int failed = youtube_finish(query, error, sizeof error);
    char text[600];
    int n = failed ? snprintf(text, sizeof text, "Не получилось / Failed: %s\n", error)
                   : snprintf(text, sizeof text, "YouTube привязан. Вернитесь в панель.\nYouTube linked. Return to the panel.\n");
    respond(fd, failed ? 400 : 200, "text/plain; charset=utf-8", text, (size_t)n < sizeof text ? (size_t)n : sizeof text - 1);
}

/* A change that is now on disk: says where, so that the panel can tell the user. */
static void reply_saved(int fd, const struct youtube_import *taken) {
    char file[1200], warning[900], body[2400];
    json_escape(file, sizeof file, youtube_file());
    json_escape(warning, sizeof warning, taken ? taken->warning : "");
    int n = snprintf(body, sizeof body, "{\"ok\":true,\"error\":\"\",\"saved\":\"%s\",\"kind\":\"%s\",\"linked\":%s,"
                                        "\"warning\":\"%s\"}",
                     file, taken ? taken->kind : "", (taken ? taken->linked : youtube_linked()) ? "true" : "false", warning);
    respond(fd, 200, "application/json", body, (size_t)n);
}

/* POST /api/youtube/<action> */
static void youtube_action(int fd, const char *action, const char *body) {
    char error[900] = "", id[200], secret[200], pasted[2048];
    int failed = 0;
    if (!strcmp(action, "client")) {
        if (json_get(body, "client_id", id, sizeof id) != 1 || json_get(body, "client_secret", secret, sizeof secret) != 1) {
            reply(fd, 400, "client_id and client_secret are needed");
            return;
        }
        if (stream_active()) { reply(fd, 409, "stop the stream first"); return; }
        if (!youtube_set_client(id, secret, error, sizeof error)) { reply_saved(fd, NULL); return; }
        failed = 1;
    } else if (!strcmp(action, "import")) {
        struct youtube_import taken;
        if (stream_active()) { reply(fd, 409, "stop the stream first"); return; }
        if (!youtube_import(body, &taken, error, sizeof error)) { reply_saved(fd, &taken); return; }
        failed = 1;
    } else if (!strcmp(action, "link")) {
        failed = youtube_link_device(error, sizeof error);
    } else if (!strcmp(action, "redirect")) {
        failed = youtube_link_redirect(error, sizeof error);
    } else if (!strcmp(action, "code")) {
        if (json_get(body, "address", pasted, sizeof pasted) != 1) {
            reply(fd, 400, "paste the whole address the browser was sent to");
            return;
        }
        const char *query = strchr(pasted, '?');
        failed = youtube_finish(query ? query + 1 : pasted, error, sizeof error);
    } else if (!strcmp(action, "cancel")) {
        youtube_cancel();
    } else if (!strcmp(action, "stream-check")) {
        failed = youtube_stream_check(error, sizeof error);
    } else if (!strcmp(action, "stream-new")) {
        if (stream_active()) { reply(fd, 409, "stop the stream first"); return; }
        failed = youtube_stream_new(error, sizeof error);
    } else if (!strcmp(action, "unlink")) {
        if (stream_active()) { reply(fd, 409, "stop the stream first"); return; }
        failed = youtube_unlink(error, sizeof error);
    } else {
        reply(fd, 404, "not found");
        return;
    }
    reply(fd, failed ? 409 : 200, failed ? error : NULL);
}

static void route(int fd, const char *method, const char *path, const char *query, const char *request,
                  const char *body) {
    int get = !strcmp(method, "GET");
    if (get && !strcmp(path, "/")) {
        respond(fd, 200, "text/html; charset=utf-8", ui_html, sizeof ui_html);
    } else if (get && !strcmp(path, "/overlay")) {
        respond(fd, 200, "text/html; charset=utf-8", overlay_html, sizeof overlay_html);
    } else if (get && !strcmp(path, "/qr.js")) {
        respond(fd, 200, "text/javascript; charset=utf-8", qr_js, sizeof qr_js);
    } else if (get && !strcmp(path, "/api/address")) {
        api_address(fd);
    } else if (get && !strcmp(path, "/api/status")) {
        api_status(fd);
    } else if (get && !strcmp(path, "/api/hud/state")) {
        api_hud_state(fd);
    } else if (get && !strcmp(path, "/api/config")) {
        api_config(fd);
    } else if (get && !strcmp(path, "/api/youtube")) {
        api_youtube(fd);
    } else if (get && !strcmp(path, "/api/oauth/callback")) {
        api_callback(fd, query);
    } else if (get && !strcmp(path, "/favicon.ico")) {
        respond(fd, 204, "image/x-icon", "", 0);
    } else if (strcmp(method, "POST")) {
        reply(fd, 404, "not found");
    } else {
        char mark[8];
        if (!header(request, "X-PS5Stream", mark, sizeof mark)) {
            reply(fd, 403, "missing X-PS5Stream header");
        } else if (!strcmp(path, "/api/config")) {
            const char *error = config_apply(body);
            reply(fd, error ? 400 : 200, error);
        } else if (!strcmp(path, "/api/start") || !strcmp(path, "/api/stream/start")) {
            char error[200];
            if (atomic_load(&quitting)) reply(fd, 409, "shutting down");
            else if (stream_start(error, sizeof error)) reply(fd, 409, error);
            else reply(fd, 200, NULL);
        } else if (!strcmp(path, "/api/stop") || !strcmp(path, "/api/stream/stop")) {
            stream_stop();
            reply(fd, 200, NULL);
        } else if (!strcmp(path, "/api/pause")) {
            char error[200], on[8] = "";
            if (json_get(body, "paused", on, sizeof on) != 1 || (strcmp(on, "true") && strcmp(on, "false")))
                reply(fd, 400, "paused: true or false");
            else if (stream_pause(!strcmp(on, "true"), error, sizeof error)) reply(fd, 409, error);
            else reply(fd, 200, NULL);
        } else if (!strcmp(path, "/api/menu/toggle")) {
#ifdef __PROSPERO__
            atomic_fetch_add(&hud_toggle_seq, 1);
            reply(fd, 200, NULL);
#else
            if (pad_menu_toggle()) reply(fd, 409, "the controller thread is not running");
            else {
                atomic_fetch_add(&hud_toggle_seq, 1);
                reply(fd, 200, NULL);
            }
#endif
        } else if (!strcmp(path, "/api/quit")) {
            reply(fd, 200, NULL);
            atomic_store(&quitting, 1);
        } else if (!strncmp(path, "/api/youtube/", 13)) {
            youtube_action(fd, path + 13, body);
        } else if (!strcmp(path, "/api/probe")) {
            char *report = malloc(32768);
            if (!report) reply(fd, 500, "out of memory");
            else if (stream_active()) reply(fd, 409, "stop the stream first");
            else if (pthread_mutex_trylock(&probe_mutex)) reply(fd, 409, "probe already running");
            else {
                probe_run(data_dir, report, 32768);
                pthread_mutex_unlock(&probe_mutex);
                respond(fd, 200, "text/plain; charset=utf-8", report, strlen(report));
            }
            free(report);
        } else {
            reply(fd, 404, "not found");
        }
    }
}

static void *client(void *argument) {
    int fd = (int)(intptr_t)argument;
    char request[REQUEST_MAX + 1], method[8], path[2048], value[160];
    size_t got = 0, need = 0;
    char *body = NULL;
    time_t deadline = time(NULL) + 10;
    while (got < REQUEST_MAX && time(NULL) <= deadline) {
        ssize_t n = recv(fd, request + got, REQUEST_MAX - got, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += (size_t)n;
        request[got] = 0;
        if (!body) {
            char *end = strstr(request, "\r\n\r\n");
            if (!end) continue;
            body = end + 4;
            unsigned long length = 0;
            if (header(request, "Content-Length", value, sizeof value)) length = strtoul(value, NULL, 10);
            if (length > REQUEST_MAX - (size_t)(body - request)) { reply(fd, 413, "request too large"); goto done; }
            need = (size_t)(body - request) + length;
        }
        if (got >= need) break;
    }
    if (!body || got < need) goto done;
    request[need] = 0;
    if (sscanf(request, "%7s %2047s", method, path) != 2) goto done;
    char *query = strchr(path, '?');
    if (query) *query++ = 0;
    if (header(request, "Host", value, sizeof value) && !host_allowed(value))
        reply(fd, 403, "open the panel by IP address");
    else
        route(fd, method, path, query ? query : "", request, body);
done:
    shutdown(fd, SHUT_WR);
    close(fd);
    atomic_fetch_sub(&clients, 1);
    return NULL;
}

/* Asks an already running copy to exit so that a newly sent ELF replaces it. */
static void ask_to_quit(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct timeval timeout = {3, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    if (!connect(fd, (struct sockaddr *)&a, sizeof a)) {
        static const char quit[] = "POST /api/quit HTTP/1.1\r\nHost: localhost\r\nX-PS5Stream: 1\r\n"
                                   "Content-Length: 0\r\n\r\n";
        char answer[256];
        send_all(fd, quit, sizeof quit - 1);
        (void)!recv(fd, answer, sizeof answer, 0);
    }
    close(fd);
}

/* A copy that is hung cannot answer; end other processes carrying this program's name. */
static void kill_stale(void) {
#ifdef __PROSPERO__
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t size = 0;
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size) return;
    size += size / 4;
    char *buffer = malloc(size);
    if (buffer && !sysctl(mib, 4, buffer, &size, NULL, 0)) {
        for (size_t at = 0; at + sizeof(int) <= size;) {
            struct kinfo_proc *p = (struct kinfo_proc *)(buffer + at);
            if (p->ki_structsize <= 0 || at + (size_t)p->ki_structsize > size) break;
            at += (size_t)p->ki_structsize;
            /* The fields hold "prospero-cast.elf", possibly cut short. */
            if (p->ki_pid != getpid() &&
                (!strncmp(p->ki_comm, APP_NAME, sizeof APP_NAME - 1) ||
                 !strncmp(p->ki_tdname, APP_NAME, sizeof APP_NAME - 1))) {
                int result = kill(p->ki_pid, SIGKILL);
                log_line("ending unresponsive copy, pid %d: %s", (int)p->ki_pid, result ? "failed" : "signal sent");
            }
        }
    }
    free(buffer);
#endif
}

static int listen_on(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0), yes = 1;
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    /* Non-blocking: a connection reset between poll and accept must not stall the loop. */
    if (bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 32) ||
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK)) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

static void start_client(int fd) {
    /* BSD gives accepted sockets the listener's non-blocking flag. */
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) & ~O_NONBLOCK);
    struct timeval timeout = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    if (atomic_load(&clients) >= CLIENTS_MAX) {
        reply(fd, 503, "too many connections");
        close(fd);
        return;
    }
    atomic_fetch_add(&clients, 1);
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int bad = pthread_create(&thread, &attr, client, (void *)(intptr_t)fd);
    pthread_attr_destroy(&attr);
    if (bad) {
        log_line("could not start a web client thread: %d", bad);
        close(fd);
        atomic_fetch_sub(&clients, 1);
    }
}

int http_serve(const char *dir, int port) {
    snprintf(data_dir, sizeof data_dir, "%s", dir);
    serving = port;
    int server = -1;
    for (int i = 0; i < 40; i++) {
        server = listen_on(port);
        if (server >= 0 || errno != EADDRINUSE) break;
        if (!i) ask_to_quit(port);
        if (i == 20) kill_stale(); /* ten seconds is ample for an orderly exit */
        struct timespec pause = {0, 500000000L};
        nanosleep(&pause, NULL);
    }
    if (server < 0) {
        notify( APP_TITLE ": веб-панель не запущена, порт занят. Перезагрузите PS5",
               APP_TITLE ": the web panel port is busy. Restart the PS5");
        return 2;
    }
    char ru[160], en[160];
    snprintf(ru, sizeof ru, APP_TITLE " " APP_VERSION ": панель на порту %d", port);
    snprintf(en, sizeof en, APP_TITLE " " APP_VERSION ": web panel on port %d", port);
    notify(ru, en);
    if (feature_off("pad")) log_line("the controller thread is switched off (off-pad)");
    else pad_start(port, data_dir); /* only now: an older copy has let go of the port, and of the pad */
#ifdef __PROSPERO__
    if (feature_off("overlay")) log_line("the SceShellUI menu is switched off (off-overlay)");
    else shell_overlay_start(port);
#endif
    int failures = 0;
    while (!atomic_load(&quitting)) {
        if (server < 0 || failures >= 10) { /* e.g. the network stack was reset in rest mode */
            if (server >= 0) {
                log_line("reopening the web panel socket");
                close(server);
            }
            server = listen_on(port);
            failures = 0;
            if (server < 0) {
                struct timespec pause = {1, 0};
                nanosleep(&pause, NULL);
                continue;
            }
        }
        struct pollfd p = {server, POLLIN, 0};
        int ready = poll(&p, 1, 500);
        if (ready == 0) continue;
        int fd = ready > 0 && !(p.revents & (POLLERR | POLLNVAL | POLLHUP)) ? accept(server, NULL, NULL) : -1;
        if (fd >= 0) {
            failures = 0;
            start_client(fd);
        } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK && errno != ECONNABORTED) {
            failures++;
            struct timespec pause = {0, 100000000L};
            nanosleep(&pause, NULL);
        }
    }
    if (server >= 0) close(server); /* free the port for a replacement before the slow part */
    while (atomic_load(&clients)) {
        struct timespec pause = {0, 50000000L};
        nanosleep(&pause, NULL);
    }
    pad_stop();
#ifdef __PROSPERO__
    shell_overlay_stop();
#endif
    stream_stop();
    notify(APP_TITLE " выгружен", APP_TITLE " unloaded");
    return 0;
}
