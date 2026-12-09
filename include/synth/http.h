#ifndef SYNTH_HTTP_H
#define SYNTH_HTTP_H

#include <synth/types.h>

#define HTTP_URL_MAX 2048 /* signed CDN links (Hugging Face) run past 1200 characters */

/* HTTP_GZIP asks for a gzip-compressed transfer and unpacks it (in pieces when a sink takes the body). */
enum { HTTP_INSECURE = 1, HTTP_NO_REDIRECT = 2, HTTP_HEAD = 4, HTTP_NO_COOKIES = 8, HTTP_GZIP = 16 };

struct http_url {
    bool https;
    char host[256];
    uint16_t port;
    char path[HTTP_URL_MAX];
};

struct http_request {
    K64(const char *method);
    K64(const char *url);
    K64(const char *headers);
    K64(const void *body);
    K64(size_t body_len);
    unsigned flags;
    K64(size_t max_size);
    K64(bool (*cancelled)(void));
    K64(void (*progress)(void *ctx, const char *stage, size_t done, size_t total));
    K64(void *ctx);
    /* When set, the body of a successful response goes here in pieces instead of resp->body. */
    K64(int (*sink)(void *ctx, const void *data, size_t n));
};

struct http_response {
    int status;
    K64(char *headers);
    K64(char *body);
    K64(size_t length);
    char url[HTTP_URL_MAX];
    char tls[96];
};

/* The system proxy, a module service ("http-proxy"): true when the request for u goes through a proxy; it gives the
   proxy's host and port, and the Proxy-Authorization value or "" */
struct http_proxy {
    K64(bool (*route)(const struct http_url *u, char *host, size_t cap, uint16_t *port, char *auth, size_t auth_cap));
};

bool http_parse_url(const char *url, struct http_url *u);
bool http_resolve_url(const char *base, const char *ref, char *out, size_t cap);
int http_fetch(const struct http_request *req, struct http_response *resp);
bool http_header(const char *headers, const char *name, char *out, size_t cap);
void http_free(struct http_response *resp);
void http_cookies_clear(void);
int http_cookie_count(void);
void http_cookies_private(bool on); /* 64-bit: a separate jar while on, emptied when turned off */

#endif
