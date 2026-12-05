/* The line-based talk of mail servers (IMAP, SMTP) over TCP or TLS. */

#include "base64.h"

#define CONN_TIMEOUT 15000

struct conn {
    int sock;
    struct tls *tls;
    char buf[2048];
    int len, at;
    char error[96];
};

enum security { SEC_TLS, SEC_STARTTLS, SEC_NONE };

static int conn_fail(struct conn *c, int err, const char *what)
{
    if (!c->error[0])
        ksnprintf(c->error, sizeof(c->error), "%s: %s", what, err_str(err));
    return err;
}

static void conn_close(struct conn *c)
{
    tls_close(c->tls);
    c->tls = NULL;
    if (c->sock >= 0)
        net_close(c->sock);
    c->sock = -1;
}

static int conn_open(struct conn *c, const char *host, uint16_t port, bool tls, bool verify)
{
    memset(c, 0, sizeof(*c));
    c->sock = -1;
    uint32_t ip;
    int err = net_resolve(host, &ip, 5000);
    if (err)
        return conn_fail(c, err, host);
    if ((c->sock = net_socket(NET_TCP)) < 0)
        return conn_fail(c, c->sock, "socket");
    if ((err = net_connect(c->sock, ip, port, 10000))) {
        conn_close(c);
        return conn_fail(c, err, host);
    }
    if (tls && !(c->tls = tls_connect(c->sock, host, verify, &err))) {
        conn_close(c);
        ksnprintf(c->error, sizeof(c->error), "%s: %s", host, tls_strerror(err));
        return err ? err : E_IO;
    }
    return 0;
}

/* STARTTLS: the same socket becomes TLS once the server has agreed */
static int conn_secure(struct conn *c, const char *host, bool verify)
{
    int err = 0;
    c->len = c->at = 0;
    if (!(c->tls = tls_connect(c->sock, host, verify, &err))) {
        ksnprintf(c->error, sizeof(c->error), "%s: %s", host, tls_strerror(err));
        return err ? err : E_IO;
    }
    return 0;
}

static int conn_send(struct conn *c, const void *data, size_t n)
{
    if (c->tls) {
        long k = tls_write(c->tls, data, n);
        return k < 0 ? conn_fail(c, (int)k, "send") : 0;
    }
    const char *p = data;
    uint64_t start = hal_ticks_ms();
    while (n) {
        long k = net_send(c->sock, p, n);
        if (k == E_AGAIN) {
            if (hal_ticks_ms() - start > CONN_TIMEOUT)
                return conn_fail(c, E_TIMEDOUT, "send");
            net_wait(1);
            continue;
        }
        if (k < 0)
            return conn_fail(c, (int)k, "send");
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

static int conn_print(struct conn *c, const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    return conn_send(c, line, strlen(line));
}

/* more bytes into buf; 0 at the end */
static int conn_fill(struct conn *c)
{
    if (c->at) {
        memmove(c->buf, c->buf + c->at, (size_t)(c->len - c->at));
        c->len -= c->at;
        c->at = 0;
    }
    if (c->len >= (int)sizeof(c->buf))
        return conn_fail(c, E_RANGE, "line too long");
    uint64_t start = hal_ticks_ms();
    for (;;) {
        long k = c->tls ? tls_read(c->tls, c->buf + c->len, sizeof(c->buf) - (size_t)c->len)
                        : net_recv(c->sock, c->buf + c->len, sizeof(c->buf) - (size_t)c->len);
        if (k == E_AGAIN) {
            if (hal_ticks_ms() - start > CONN_TIMEOUT)
                return conn_fail(c, E_TIMEDOUT, "the server does not answer");
            net_wait(1);
            continue;
        }
        if (k < 0)
            return conn_fail(c, (int)k, "receive");
        if (k == 0)
            return conn_fail(c, E_PIPE, "the server closed the connection");
        c->len += (int)k;
        return 0;
    }
}

/* one line without its CRLF (cut to cap) */
static int conn_line(struct conn *c, char *out, size_t cap)
{
    for (;;) {
        for (int i = c->at; i < c->len; i++) {
            if (c->buf[i] != '\n')
                continue;
            int end = i > c->at && c->buf[i - 1] == '\r' ? i - 1 : i;
            size_t n = MIN((size_t)(end - c->at), cap - 1);
            memcpy(out, c->buf + c->at, n);
            out[n] = 0;
            c->at = i + 1;
            return 0;
        }
        int err = conn_fill(c);
        if (err)
            return err;
    }
}

/* exactly n bytes (an IMAP literal) */
static int conn_bytes(struct conn *c, char *out, size_t n)
{
    size_t got = 0;
    while (got < n) {
        if (c->at == c->len) {
            c->at = c->len = 0;
            int err = conn_fill(c);
            if (err)
                return err;
        }
        size_t k = MIN(n - got, (size_t)(c->len - c->at));
        memcpy(out + got, c->buf + c->at, k);
        c->at += (int)k;
        got += k;
    }
    return 0;
}
