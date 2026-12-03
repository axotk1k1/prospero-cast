/* YouTube DASH ingestion of WebM: cuts the packets into clusters at video key frames and
 * sends each with HTTP PUT, with a manifest, from its own thread. The ingestion URL is a
 * secret: it never reaches a log or an error text. */
#ifndef DASH_H
#define DASH_H
#include "media.h"
#include <stdatomic.h>

struct dash_url {
    int tls, port;
    char host[256], path[512]; /* the path with its query: segment names are appended */
};
/* https://host/...file= (plain http only to this machine). 0 on success. */
int dash_url_parse(const char *url, struct dash_url *out);

#define DASH_QUEUE 5

struct dash;
struct dash *dash_open(const char *url, const char *ca, size_t ca_len, int width, int height);
/* Takes one packet; never waits for the network. -1 when out of memory. */
int dash_write(struct dash *d, const struct media_packet *p);

struct dash_stats {
    unsigned long long segments, bytes, dropped_frames, failures;
    unsigned kbps;    /* of the newest accepted segments, 0 when none came lately */
    unsigned queued;  /* segments waiting to be sent, of DASH_QUEUE */
    int healthy; /* the newest request succeeded */
    int fatal;   /* the server refused for good; error says why */
    char error[200];
};
void dash_stats(struct dash *d, struct dash_stats *out);
/* Sends the segment being built without waiting for its end: the source has paused. */
void dash_flush(struct dash *d);
/* The picture size changed: the manifest is sent again. */
void dash_resize(struct dash *d, int width, int height);
/* Sends what is left, for a few seconds at most, and frees everything. */
void dash_close(struct dash *d);
#endif
