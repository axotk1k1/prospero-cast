#include "https.h"
#include "app.h"
#include "net.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define RAW_MAX (96 * 1024)

/* Undoes chunked transfer coding in place. Returns the length, -1 while incomplete. */
static long dechunk(const char *in, size_t n, char *out) {
    size_t at = 0, used = 0;
    for (;;) {
        const char *line = memchr(in + at, '\n', n - at);
        if (!line) return -1;
        char *stop;
        unsigned long size = strtoul(in + at, &stop, 16);
        if (stop == in + at || size > RAW_MAX) return -1;
        at = (size_t)(line - in) + 1;
        if (!size) return (long)used;
        if (n - at < size + 2) return -1;
        if (out) memmove(out + used, in + at, size);
        used += size;
        at += size + 2;
    }
}

int https_request(const char *method, const char *url, const char *headers, const char *body, char *answer,
                  size_t max, const atomic_int *cancel, char *error, size_t error_max) {
    int tls = !strncmp(url, "https://", 8);
    if (!tls && strncmp(url, "http://127.0.0.1:", 17)) {
        snprintf(error, error_max, "refusing to send secrets without TLS");
        return -1;
    }
    const char *host = url + (tls ? 8 : 7), *path = strchr(host, '/');
    char name[256];
    if (!path || (size_t)(path - host) >= sizeof name) { snprintf(error, error_max, "bad address"); return -1; }
    memcpy(name, host, (size_t)(path - host));
    name[path - host] = 0;
    int port = tls ? 443 : 80;
    char *colon = strchr(name, ':');
    if (colon) { *colon = 0; port = atoi(colon + 1); }

    size_t length = body ? strlen(body) : 0;
    char head[4096];
    int h = snprintf(head, sizeof head,
                     "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: " APP_NAME "/" APP_VERSION "\r\n"
                     "Accept: application/json\r\nConnection: close\r\nContent-Length: %zu\r\n%s\r\n",
                     method, path, name, length, headers ? headers : "");
    if (h < 0 || (size_t)h >= sizeof head) { snprintf(error, error_max, "request too long"); return -1; }

    char *raw = malloc(RAW_MAX + 1), *ca_owned = NULL;
    size_t ca_len, got = 0;
    const char *ca = trust(&ca_len, &ca_owned);
    struct net n = {.fd = -1};
    int status = -1;
    if (!raw) { snprintf(error, error_max, "out of memory"); goto out; }
    if (net_open(&n, name, port, tls, ca, ca_len, cancel) || net_write(&n, head, (size_t)h) ||
        (length && net_write(&n, body, length))) {
        snprintf(error, error_max, "%s: %s", name, n.error);
        goto out;
    }
    char *start = NULL;
    int chunked = 0;
    long expected = -1;
    while (got < RAW_MAX) {
        long r = net_read_some(&n, raw + got, RAW_MAX - got);
        if (r < 0) break; /* the end, when no length was given */
        got += (size_t)r;
        raw[got] = 0;
        if (!start) {
            char *end = strstr(raw, "\r\n\r\n");
            if (!end) continue;
            start = end + 4;
            for (char *line = strstr(raw, "\r\n"); line && line < end; line = strstr(line + 2, "\r\n")) {
                if (!strncasecmp(line + 2, "Content-Length:", 15)) expected = strtol(line + 17, NULL, 10);
                if (!strncasecmp(line + 2, "Transfer-Encoding:", 18) && strcasestr(line + 20, "chunked")) chunked = 1;
            }
        }
        size_t have = got - (size_t)(start - raw);
        if (chunked ? dechunk(start, have, NULL) >= 0 : expected >= 0 && have >= (size_t)expected) break;
    }
    int code;
    if (!start || sscanf(raw, "HTTP/1.%*d %d", &code) != 1) {
        snprintf(error, error_max, "%s: %s", name, *n.error ? n.error : "no answer");
        goto out;
    }
    size_t have = got - (size_t)(start - raw);
    long size = chunked ? dechunk(start, have, start) : (long)(expected >= 0 && have > (size_t)expected ? (size_t)expected : have);
    if (size < 0 || (expected >= 0 && !chunked && size < expected) || (size_t)size >= max) {
        snprintf(error, error_max, "%s: answer incomplete or too large", name);
        goto out;
    }
    memcpy(answer, start, (size_t)size);
    answer[size] = 0;
    status = code;
out:
    net_close(&n);
    free(raw);
    free(ca_owned);
    return status;
}
