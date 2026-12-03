/* Publishing-only RTMP/RTMPS client. One thread per connection. */
#ifndef RTMP_H
#define RTMP_H
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

struct rtmp_url {
    int tls, port;
    char host[256], app[256];
};
int rtmp_url_parse(const char *url, struct rtmp_url *out);

struct rtmp;
/* ca_pem may be NULL: the system trust store is used then. fourcc names an Enhanced RTMP
 * video codec ("hvc1") to announce, or is NULL for H.264. cancel aborts any wait. */
struct rtmp *rtmp_open(const char *url, const char *key, const char *ca_pem, size_t ca_len,
                       const char *fourcc, const atomic_int *cancel, char *error, size_t error_max);
#define RTMP_AUDIO 8
#define RTMP_VIDEO 9
#define RTMP_DATA 18
int rtmp_send(struct rtmp *r, int type, uint32_t timestamp, const void *data, size_t len);
int rtmp_poll(struct rtmp *r);   /* handles whatever the server sent; -1 = connection lost */
const char *rtmp_error(const struct rtmp *r);
uint64_t rtmp_bytes_sent(const struct rtmp *r);
void rtmp_close(struct rtmp *r); /* unpublishes politely when the link is healthy */

/* AMF0 writers, also used for stream metadata. */
size_t amf_string(uint8_t *out, const char *s);
size_t amf_number(uint8_t *out, double v);
size_t amf_property(uint8_t *out, const char *name);
#endif
