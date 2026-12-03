#include "rtmp.h"
#include "net.h"
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#define OUT_CHUNK 4096
#define IN_MESSAGE_MAX 65536
#define IN_STREAMS 8

struct in_stream {
    uint32_t id, length, got;
    int type, used, extended;
    uint8_t *data;
};

struct rtmp {
    struct net net;
    int published;
    uint32_t in_chunk, stream_id, window;
    uint64_t acked;
    struct in_stream in[IN_STREAMS];
    /* last command reply */
    int result_txn, result_error;
    double result_number;
    char key[512];
};

/* ---------- URL ---------- */
int rtmp_url_parse(const char *url, struct rtmp_url *u) {
    memset(u, 0, sizeof *u);
    for (const char *p = url; *p; p++)
        if ((unsigned char)*p <= 0x20 || (unsigned char)*p >= 0x7f || *p == '"') return -1;
    if (!strncasecmp(url, "rtmp://", 7)) { url += 7; u->port = 1935; }
    else if (!strncasecmp(url, "rtmps://", 8)) { url += 8; u->port = 443; u->tls = 1; }
    else return -1;
    const char *slash = strchr(url, '/');
    if (!slash || slash == url || !slash[1]) return -1;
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
    size_t n = (size_t)(end - host);
    if (!n || n >= sizeof u->host || memchr(host, '@', n)) return -1;
    memcpy(u->host, host, n);
    if (port) {
        char *stop;
        long v = strtol(port, &stop, 10);
        if (stop != slash || v < 1 || v > 65535) return -1;
        u->port = (int)v;
    }
    n = strlen(slash + 1);
    while (n && slash[n] == '/') n--;
    if (!n || n >= sizeof u->app) return -1;
    memcpy(u->app, slash + 1, n);
    return 0;
}

/* ---------- transport ---------- */
static int fail(struct rtmp *r, const char *what) { return net_fail(&r->net, what); }
static int wait_fd(struct rtmp *r, short events, int64_t deadline) { return net_wait(&r->net, events, deadline); }
static int put(struct rtmp *r, const void *b, size_t n) { return net_write(&r->net, b, n); }
static int get(struct rtmp *r, void *b, size_t n) { return net_read(&r->net, b, n); }

/* ---------- AMF0 ---------- */
static void be(uint8_t *p, uint32_t v, int bytes) {
    for (int i = 0; i < bytes; i++) p[i] = (uint8_t)(v >> (8 * (bytes - 1 - i)));
}
static uint32_t rd(const uint8_t *p, int bytes) {
    uint32_t v = 0;
    for (int i = 0; i < bytes; i++) v = v << 8 | p[i];
    return v;
}
size_t amf_property(uint8_t *out, const char *name) {
    size_t n = strlen(name);
    be(out, (uint32_t)n, 2);
    memcpy(out + 2, name, n);
    return n + 2;
}
size_t amf_string(uint8_t *out, const char *s) {
    out[0] = 2;
    return 1 + amf_property(out + 1, s);
}
size_t amf_number(uint8_t *out, double v) {
    uint64_t bits;
    memcpy(&bits, &v, 8);
    out[0] = 0;
    be(out + 1, (uint32_t)(bits >> 32), 4);
    be(out + 5, (uint32_t)bits, 4);
    return 9;
}

/* Reads one value. Strings are returned in text, numbers in number; for objects the
 * members "code", "description" are collected. Returns bytes used or 0 on bad data. */
struct amf_info { char code[96], description[160]; };
static size_t amf_read(const uint8_t *p, size_t n, double *number, char *text, size_t max,
                       struct amf_info *info, int depth) {
    if (!n || depth > 8) return 0;
    switch (p[0]) {
    case 0: {
        if (n < 9) return 0;
        uint64_t bits = (uint64_t)rd(p + 1, 4) << 32 | rd(p + 5, 4);
        if (number) memcpy(number, &bits, 8);
        return 9;
    }
    case 1: return n < 2 ? 0 : 2;
    case 2: {
        if (n < 3) return 0;
        size_t len = rd(p + 1, 2);
        if (n < 3 + len) return 0;
        if (text) snprintf(text, max, "%.*s", (int)len, (const char *)p + 3);
        return 3 + len;
    }
    case 5: case 6: return 1;
    case 3: case 8: {
        size_t at = p[0] == 8 ? 5 : 1;
        for (;;) {
            if (at + 3 > n) return 0;
            size_t len = rd(p + at, 2);
            if (!len && p[at + 2] == 9) return at + 3;
            if (at + 2 + len > n) return 0;
            const uint8_t *name = p + at + 2;
            at += 2 + len;
            char *into = NULL;
            size_t room = 0;
            if (info && len == 4 && !memcmp(name, "code", 4)) { into = info->code; room = sizeof info->code; }
            if (info && len == 11 && !memcmp(name, "description", 11)) { into = info->description; room = sizeof info->description; }
            size_t used = amf_read(p + at, n - at, NULL, into, room, info, depth + 1);
            if (!used) return 0;
            at += used;
        }
    }
    default: return 0;
    }
}

/* ---------- chunk stream ---------- */
static int message(struct rtmp *r, int channel, int type, uint32_t stream, uint32_t ts,
                   const uint8_t *data, size_t len) {
    uint8_t buffer[OUT_CHUNK + 24];
    if (len > 0xFFFFFF) return fail(r, "message too large");
    size_t at = 0;
    do {
        size_t head = 0;
        buffer[head++] = (uint8_t)((at ? 0xC0 : 0) | channel);
        if (!at) {
            be(buffer + head, ts >= 0xFFFFFF ? 0xFFFFFF : ts, 3);
            be(buffer + head + 3, (uint32_t)len, 3);
            buffer[head + 6] = (uint8_t)type;
            for (int i = 0; i < 4; i++) buffer[head + 7 + i] = (uint8_t)(stream >> (8 * i));
            head += 11;
        }
        if (ts >= 0xFFFFFF) { be(buffer + head, ts, 4); head += 4; }
        size_t part = len - at > OUT_CHUNK ? OUT_CHUNK : len - at;
        memcpy(buffer + head, data + at, part);
        if (put(r, buffer, head + part)) return -1;
        at += part;
    } while (at < len);
    return 0;
}

static int control(struct rtmp *r, int type, uint32_t value) {
    uint8_t b[4];
    be(b, value, 4);
    return message(r, 2, type, 0, 0, b, 4);
}

static int handle(struct rtmp *r, int type, const uint8_t *d, size_t n) {
    if (type == 1 && n >= 4) {
        uint32_t v = rd(d, 4) & 0x7FFFFFFF;
        if (v < 1) return fail(r, "bad chunk size from server");
        r->in_chunk = v;
    } else if (type == 4 && n >= 6 && rd(d, 2) == 6) { /* ping */
        uint8_t pong[6] = {0, 7};
        memcpy(pong + 2, d + 2, 4);
        return message(r, 2, 4, 0, 0, pong, 6);
    } else if (type == 5 && n >= 4) {
        r->window = rd(d, 4);
    } else if (type == 6 && n >= 4) {
        return control(r, 5, rd(d, 4));
    } else if (type == 20 || type == 17) {
        if (type == 17 && n) { d++; n--; }
        char name[64] = "";
        double txn = 0, number = 0;
        struct amf_info info = {"", ""};
        size_t at = amf_read(d, n, NULL, name, sizeof name, NULL, 0), used;
        if (!at) return 0;
        used = amf_read(d + at, n - at, &txn, NULL, 0, NULL, 0);
        if (!used) return 0;
        at += used;
        while (at < n && (used = amf_read(d + at, n - at, &number, NULL, 0, &info, 0))) at += used;
        if (!strcmp(name, "_result") || !strcmp(name, "_error")) {
            r->result_txn = (int)txn;
            r->result_error = name[1] == 'e';
            r->result_number = number;
            /* Only connect and createStream are required to succeed. */
            if (r->result_error && ((int)txn == 1 || (int)txn == 4)) {
                char text[200];
                snprintf(text, sizeof text, "server refused: %.80s %.90s", info.code, info.description);
                return fail(r, text);
            }
        } else if (!strcmp(name, "onStatus")) {
            if (!strcmp(info.code, "NetStream.Publish.Start")) r->published = 1;
            else if (strstr(info.code, "Publish.") || strstr(info.code, "Failed") || strstr(info.code, "BadName") ||
                     strstr(info.code, "Rejected")) {
                char text[200];
                snprintf(text, sizeof text, "publish refused: %.80s %.90s", info.code, info.description);
                /* A server could echo the key in its description. */
                char *leak = *r->key ? strstr(text, r->key) : NULL;
                if (leak) *leak = 0;
                return fail(r, text);
            }
        } else if (!strcmp(name, "close")) {
            return fail(r, "server closed the stream");
        }
    }
    return 0;
}

/* Reads one chunk and handles the message it completes, if any. */
static int read_chunk(struct rtmp *r) {
    static const int header_size[4] = {11, 7, 3, 0};
    uint8_t b[16];
    if (get(r, b, 1)) return -1;
    int format = b[0] >> 6;
    uint32_t id = b[0] & 63;
    if (id == 0) { if (get(r, b, 1)) return -1; id = 64u + b[0]; }
    else if (id == 1) { if (get(r, b, 2)) return -1; id = 64u + b[0] + 256u * b[1]; }
    struct in_stream *s = NULL;
    for (int i = 0; i < IN_STREAMS && !s; i++)
        if (r->in[i].used && r->in[i].id == id) s = &r->in[i];
    for (int i = 0; i < IN_STREAMS && !s; i++)
        if (!r->in[i].used) { s = &r->in[i]; s->used = 1; s->id = id; }
    if (!s) return fail(r, "too many chunk streams from server");
    if (header_size[format] && get(r, b, (size_t)header_size[format])) return -1;
    if (format <= 2) s->extended = rd(b, 3) == 0xFFFFFF;
    if (format <= 1) {
        if (s->got) return fail(r, "malformed chunk stream");
        s->length = rd(b + 3, 3);
        s->type = b[6];
    }
    if (s->extended && get(r, b, 4)) return -1;
    if (s->length > IN_MESSAGE_MAX) return fail(r, "oversized message from server");
    if (!s->data && !(s->data = malloc(IN_MESSAGE_MAX))) return fail(r, "out of memory");
    uint32_t part = s->length - s->got;
    if (part > r->in_chunk) part = r->in_chunk;
    if (part && get(r, s->data + s->got, part)) return -1;
    s->got += part;
    if (s->got == s->length) {
        s->got = 0;
        if (handle(r, s->type, s->data, s->length)) return -1;
    }
    if (r->window && r->net.received - r->acked >= r->window / 2) {
        r->acked = r->net.received;
        if (control(r, 3, (uint32_t)r->net.received)) return -1;
    }
    return 0;
}

int rtmp_poll(struct rtmp *r) {
    for (int i = 0; i < 64 && !r->net.broken; i++) {
        struct pollfd p = {r->net.fd, POLLIN, 0};
        if (!(r->net.ssl && SSL_pending(r->net.ssl) > 0) && poll(&p, 1, 0) <= 0) break;
        if (r->net.ssl) {
            /* Readable bytes may be a TLS record without application data. */
            uint8_t peek;
            ERR_clear_error();
            int n = SSL_peek(r->net.ssl, &peek, 1);
            if (n <= 0) {
                int e = SSL_get_error(r->net.ssl, n);
                if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) break;
                return fail(r, "TLS connection closed by the server");
            }
        }
        if (read_chunk(r)) break;
    }
    return r->net.broken ? -1 : 0;
}

/* ---------- session ---------- */
static int handshake(struct rtmp *r) {
    uint8_t *b = calloc(1, 1537 + 1536);
    if (!b) return fail(r, "out of memory");
    uint8_t *c = b, *s = b + 1537;
    int bad;
    c[0] = 3;
    if (RAND_bytes(c + 9, 1528) != 1) bad = fail(r, "no random data");
    else {
        bad = put(r, c, 1537) || get(r, s, 1) || (s[0] != 3 && fail(r, "not an RTMP server")) ||
              get(r, s, 1536) || put(r, s, 1536) /* C2 echoes S1 */ || get(r, s, 1536) /* S2 */;
    }
    free(b);
    return bad ? -1 : 0;
}

static int command(struct rtmp *r, const char *name, double txn, uint32_t stream, const char *arg, int publish) {
    uint8_t b[1024];
    size_t n = amf_string(b, name);
    n += amf_number(b + n, txn);
    b[n++] = 5;
    if (arg) n += amf_string(b + n, arg);
    if (publish) n += amf_string(b + n, "live");
    return message(r, 3, 20, stream, 0, b, n);
}

static int send_connect(struct rtmp *r, const struct rtmp_url *u, const char *fourcc) {
    uint8_t b[2048];
    char tc[700];
    int v6 = strchr(u->host, ':') != NULL;
    snprintf(tc, sizeof tc, "%s://%s%s%s:%d/%s", u->tls ? "rtmps" : "rtmp", v6 ? "[" : "", u->host,
             v6 ? "]" : "", u->port, u->app);
    size_t n = amf_string(b, "connect");
    n += amf_number(b + n, 1);
    b[n++] = 3;
    const char *pairs[][2] = {{"app", u->app}, {"type", "nonprivate"},
                              {"flashVer", "FMLE/3.0 (compatible; ProsperoCast)"}, {"tcUrl", tc}};
    for (int i = 0; i < 4; i++) {
        n += amf_property(b + n, pairs[i][0]);
        n += amf_string(b + n, pairs[i][1]);
    }
    if (fourcc) { /* Enhanced RTMP: a strict array of the codecs we will send */
        n += amf_property(b + n, "fourCcList");
        b[n++] = 10;
        be(b + n, 1, 4);
        n += 4;
        n += amf_string(b + n, fourcc);
    }
    n += amf_property(b + n, "");
    b[n++] = 9;
    return message(r, 3, 20, 0, 0, b, n);
}

static int await(struct rtmp *r, int txn) {
    int64_t deadline = net_now_ms() + NET_TIMEOUT_MS;
    while (txn ? r->result_txn != txn : !r->published) {
        if (net_now_ms() > deadline) return fail(r, "server did not answer");
        if (!(r->net.ssl && SSL_pending(r->net.ssl) > 0) && wait_fd(r, POLLIN, deadline)) return -1;
        if (read_chunk(r)) return -1;
    }
    return 0;
}

static void release(struct rtmp *r) {
    net_close(&r->net);
    for (int i = 0; i < IN_STREAMS; i++) free(r->in[i].data);
    free(r);
}

struct rtmp *rtmp_open(const char *url, const char *key, const char *ca, size_t ca_len,
                       const char *fourcc, const atomic_int *cancel, char *error, size_t error_max) {
    struct rtmp_url u;
    struct rtmp *r = calloc(1, sizeof *r);
    if (!r || rtmp_url_parse(url, &u) || !*key || strlen(key) >= sizeof r->key) {
        snprintf(error, error_max, "%s", r ? "bad URL or empty stream key" : "out of memory");
        free(r);
        return NULL;
    }
    r->in_chunk = 128;
    strcpy(r->key, key);
    if (net_open(&r->net, u.host, u.port, u.tls, ca, ca_len, cancel) || handshake(r) ||
        control(r, 1, OUT_CHUNK) || send_connect(r, &u, fourcc) || await(r, 1) ||
        command(r, "releaseStream", 2, 0, key, 0) || command(r, "FCPublish", 3, 0, key, 0) ||
        command(r, "createStream", 4, 0, NULL, 0) || await(r, 4))
        goto bad;
    if (!(r->result_number >= 1 && r->result_number < 65536)) { fail(r, "server returned no stream"); goto bad; }
    r->stream_id = (uint32_t)r->result_number;
    if (command(r, "publish", 5, r->stream_id, key, 1) || await(r, 0)) goto bad;
    return r;
bad:
    snprintf(error, error_max, "%s", r->net.error);
    release(r);
    return NULL;
}

int rtmp_send(struct rtmp *r, int type, uint32_t ts, const void *data, size_t len) {
    int channel = type == RTMP_AUDIO ? 4 : type == RTMP_VIDEO ? 6 : 5;
    return message(r, channel, type, r->stream_id, ts, data, len);
}
const char *rtmp_error(const struct rtmp *r) { return r->net.error; }
uint64_t rtmp_bytes_sent(const struct rtmp *r) { return r->net.sent; }

void rtmp_close(struct rtmp *r) {
    if (!r) return;
    if (!r->net.broken) {
        r->net.cancel = NULL; /* the goodbye is short and still wanted while stopping */
        if (!command(r, "FCUnpublish", 6, 0, r->key, 0)) {
            uint8_t b[64];
            size_t n = amf_string(b, "deleteStream");
            n += amf_number(b + n, 7);
            b[n++] = 5;
            n += amf_number(b + n, r->stream_id);
            message(r, 3, 20, 0, 0, b, n);
        }
        if (r->net.ssl && !r->net.broken) SSL_shutdown(r->net.ssl);
        /* Closing with unread data would reset the connection and could cost the server
         * the end of the stream: finish sending, then read until it hangs up. */
        shutdown(r->net.fd, SHUT_WR);
        int64_t deadline = net_now_ms() + 1000;
        for (;;) {
            char rest[1024];
            int64_t left = deadline - net_now_ms();
            struct pollfd p = {r->net.fd, POLLIN, 0};
            if (left <= 0 || poll(&p, 1, (int)left) <= 0 || recv(r->net.fd, rest, sizeof rest, 0) <= 0) break;
        }
    }
    release(r);
}
