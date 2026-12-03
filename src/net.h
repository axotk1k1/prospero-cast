/* TCP and TLS client transport. Every wait can be cancelled; stalls time out. */
#ifndef NET_H
#define NET_H
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <openssl/ssl.h>

#define NET_TIMEOUT_MS 10000

struct net {
    int fd;
    SSL_CTX *ctx;
    SSL *ssl;
    const atomic_int *cancel;
    int broken;
    uint64_t sent, received;
    char error[200];
};

/* ca may be NULL: the system trust store is used then. 0 on success; call net_close
 * either way. */
int net_open(struct net *n, const char *host, int port, int tls, const char *ca, size_t ca_len,
             const atomic_int *cancel);
int net_write(struct net *n, const void *data, size_t length);
int net_read(struct net *n, void *data, size_t length);      /* exactly length bytes */
long net_read_some(struct net *n, void *data, size_t max);   /* at least one, -1 on failure */
int net_wait(struct net *n, short events, int64_t deadline);
int net_fail(struct net *n, const char *what);               /* remembers the first error; -1 */
int64_t net_now_ms(void);
void net_close(struct net *n);
#endif
