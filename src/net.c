/* TCP and TLS client transport shared by the RTMP and DASH outputs. */
#include "net.h"
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>

int64_t net_now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int net_fail(struct net *r, const char *what) {
    if (!r->broken) snprintf(r->error, sizeof r->error, "%s", what);
    r->broken = 1;
    return -1;
}

int net_wait(struct net *r, short events, int64_t deadline) {
    for (;;) {
        if (r->cancel && atomic_load(r->cancel)) return net_fail(r, "cancelled");
        int64_t left = deadline - net_now_ms();
        if (left <= 0) return net_fail(r, "network timeout");
        struct pollfd p = {r->fd, events, 0};
        int n = poll(&p, 1, left > 100 ? 100 : (int)left);
        if (n > 0) return 0;
        if (n < 0 && errno != EINTR) return net_fail(r, "poll failed");
    }
}

/* Moves exactly len bytes in one direction. */
static int transfer(struct net *r, void *buf, size_t len, int writing) {
    uint8_t *p = buf;
    int64_t deadline = net_now_ms() + NET_TIMEOUT_MS;
    while (len) {
        if (r->broken) return -1;
        short wanted = writing ? POLLOUT : POLLIN;
        ssize_t n;
        if (r->ssl) {
            ERR_clear_error();
            int want = len > 16384 ? 16384 : (int)len;
            n = writing ? SSL_write(r->ssl, p, want) : SSL_read(r->ssl, p, want);
            if (n <= 0) {
                int e = SSL_get_error(r->ssl, (int)n);
                if (e == SSL_ERROR_WANT_READ) wanted = POLLIN;
                else if (e == SSL_ERROR_WANT_WRITE) wanted = POLLOUT;
                else return net_fail(r, "TLS connection closed by the server");
                if (net_wait(r, wanted, deadline)) return -1;
                continue;
            }
        } else {
            n = writing ? send(r->fd, p, len, 0) : recv(r->fd, p, len, 0);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                if (net_wait(r, wanted, deadline)) return -1;
                continue;
            }
            if (n <= 0) return net_fail(r, "connection closed by the server");
        }
        p += n;
        len -= (size_t)n;
        if (writing) r->sent += (uint64_t)n;
        else r->received += (uint64_t)n;
        deadline = net_now_ms() + NET_TIMEOUT_MS; /* time out on stalls, not on slow links */
        if (r->cancel && atomic_load(r->cancel) && len) return net_fail(r, "cancelled");
    }
    return 0;
}
int net_write(struct net *r, const void *b, size_t n) { return transfer(r, (void *)(uintptr_t)b, n, 1); }
int net_read(struct net *r, void *b, size_t n) { return transfer(r, b, n, 0); }

static int tcp_connect(struct net *r, const char *host, int number) {
    struct addrinfo hints = {0}, *list = NULL;
    char port[8];
    hints.ai_socktype = SOCK_STREAM;
    snprintf(port, sizeof port, "%d", number);
    if (getaddrinfo(host, port, &hints, &list) || !list) return net_fail(r, "server name could not be resolved");
    for (struct addrinfo *a = list; a; a = a->ai_next) {
        r->fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (r->fd < 0) continue;
        fcntl(r->fd, F_SETFL, fcntl(r->fd, F_GETFL, 0) | O_NONBLOCK);
        r->broken = 0;
        int ok = !connect(r->fd, a->ai_addr, a->ai_addrlen);
        if (!ok && errno == EINPROGRESS && !net_wait(r, POLLOUT, net_now_ms() + NET_TIMEOUT_MS)) {
            int e = 0;
            socklen_t n = sizeof e;
            ok = !getsockopt(r->fd, SOL_SOCKET, SO_ERROR, &e, &n) && !e;
        }
        if (ok) break;
        close(r->fd);
        r->fd = -1;
        if (r->cancel && atomic_load(r->cancel)) break;
    }
    freeaddrinfo(list);
    if (r->fd < 0) {
        r->broken = 0;
        return net_fail(r, "TCP connection failed");
    }
    r->broken = 0;
    r->error[0] = 0;
    int yes = 1, buffer = 512 * 1024; /* bounds latency when the uplink is slow */
    setsockopt(r->fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
    setsockopt(r->fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof buffer);
    return 0;
}

static int tls_connect(struct net *r, const char *host, const char *ca, size_t ca_len) {
    r->ctx = SSL_CTX_new(TLS_client_method());
    if (!r->ctx) return net_fail(r, "TLS setup failed");
    SSL_CTX_set_min_proto_version(r->ctx, TLS1_2_VERSION);
    SSL_CTX_set_verify(r->ctx, SSL_VERIFY_PEER, NULL);
    SSL_CTX_set_mode(r->ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    if (ca) {
        BIO *bio = BIO_new_mem_buf(ca, (int)ca_len);
        X509 *cert;
        int loaded = 0;
        while (bio && (cert = PEM_read_bio_X509(bio, NULL, NULL, NULL))) {
            loaded += X509_STORE_add_cert(SSL_CTX_get_cert_store(r->ctx), cert) == 1;
            X509_free(cert);
        }
        BIO_free(bio);
        ERR_clear_error();
        if (!loaded) return net_fail(r, "no trusted certificates");
    } else if (SSL_CTX_set_default_verify_paths(r->ctx) != 1) {
        return net_fail(r, "no system trust store");
    }
    r->ssl = SSL_new(r->ctx);
    if (!r->ssl || SSL_set_fd(r->ssl, r->fd) != 1) return net_fail(r, "TLS setup failed");
    unsigned char address[16];
    if (inet_pton(AF_INET, host, address) == 1 || inet_pton(AF_INET6, host, address) == 1) {
        if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(r->ssl), host) != 1) return net_fail(r, "TLS setup failed");
    } else if (SSL_set_tlsext_host_name(r->ssl, host) != 1 || X509_VERIFY_PARAM_set1_host(SSL_get0_param(r->ssl), host, 0) != 1) {
        return net_fail(r, "TLS setup failed");
    }
    int64_t deadline = net_now_ms() + NET_TIMEOUT_MS;
    for (;;) {
        ERR_clear_error();
        int n = SSL_connect(r->ssl);
        if (n == 1) return 0;
        int e = SSL_get_error(r->ssl, n);
        if (e == SSL_ERROR_WANT_READ) { if (net_wait(r, POLLIN, deadline)) return -1; }
        else if (e == SSL_ERROR_WANT_WRITE) { if (net_wait(r, POLLOUT, deadline)) return -1; }
        else {
            long v = SSL_get_verify_result(r->ssl);
            if (v != X509_V_OK) {
                char text[160];
                snprintf(text, sizeof text, "TLS certificate rejected: %s", X509_verify_cert_error_string(v));
                return net_fail(r, text);
            }
            return net_fail(r, "TLS handshake failed");
        }
    }
}

int net_open(struct net *r, const char *host, int port, int tls, const char *ca, size_t ca_len,
             const atomic_int *cancel) {
    memset(r, 0, sizeof *r);
    r->fd = -1;
    r->cancel = cancel;
    return tcp_connect(r, host, port) || (tls && tls_connect(r, host, ca, ca_len)) ? -1 : 0;
}

long net_read_some(struct net *r, void *buffer, size_t max) {
    int64_t deadline = net_now_ms() + NET_TIMEOUT_MS;
    for (;;) {
        if (r->broken) return -1;
        short wanted = POLLIN;
        ssize_t n;
        if (r->ssl) {
            ERR_clear_error();
            n = SSL_read(r->ssl, buffer, max > 16384 ? 16384 : (int)max);
            if (n <= 0) {
                int e = SSL_get_error(r->ssl, (int)n);
                if (e == SSL_ERROR_WANT_WRITE) wanted = POLLOUT;
                else if (e != SSL_ERROR_WANT_READ) return net_fail(r, "TLS connection closed by the server");
                if (net_wait(r, wanted, deadline)) return -1;
                continue;
            }
        } else {
            n = recv(r->fd, buffer, max, 0);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                if (net_wait(r, wanted, deadline)) return -1;
                continue;
            }
            if (n <= 0) return net_fail(r, "connection closed by the server");
        }
        r->received += (uint64_t)n;
        return (long)n;
    }
}

void net_close(struct net *r) {
    if (r->ssl) SSL_free(r->ssl);
    if (r->ctx) SSL_CTX_free(r->ctx);
    if (r->fd >= 0) close(r->fd);
    r->ssl = NULL;
    r->ctx = NULL;
    r->fd = -1;
}
