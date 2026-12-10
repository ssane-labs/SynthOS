#include <synth/error.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/vfs.h>

#include "net.h"

#define CACHE 16

struct cached {
    char name[64];
    uint32_t ip;
    uint64_t expires;
};

static struct cached cache[CACHE];
static int cache_next;

static size_t encode(const char *name, uint8_t *out, size_t cap)
{
    size_t n = 0;
    while (*name) {
        const char *dot = strchr(name, '.');
        size_t len = dot ? (size_t)(dot - name) : strlen(name);
        if (!len || len > 63 || n + len + 2 > cap)
            return 0;
        out[n++] = (uint8_t)len;
        memcpy(out + n, name, len);
        n += len;
        name += len;
        if (*name == '.')
            name++;
    }
    out[n++] = 0;
    return n;
}

static size_t skip_name(const uint8_t *p, size_t at, size_t length)
{
    while (at < length) {
        uint8_t len = p[at];
        if (len == 0)
            return at + 1;
        if ((len & 0xc0) == 0xc0)
            return at + 2;
        at += 1 + len;
    }
    return length;
}

static bool parse(const uint8_t *p, size_t length, uint16_t id, uint16_t qtype, uint32_t *ip, uint32_t *ttl)
{
    if (length < 12 || rd16(p) != id || !(p[2] & 0x80) || (p[3] & 0x0f))
        return false;
    uint16_t questions = rd16(p + 4), answers = rd16(p + 6);
    size_t at = 12;
    for (uint16_t i = 0; i < questions; i++)
        at = skip_name(p, at, length) + 4;
    for (uint16_t i = 0; i < answers && at < length; i++) {
        at = skip_name(p, at, length);
        if (at + 10 > length)
            return false;
        uint16_t type = rd16(p + at), cls = rd16(p + at + 2), size = rd16(p + at + 8);
        uint32_t t = rd32(p + at + 4);
        at += 10;
        if (type == 1 && cls == 1 && size == 4 && at + 4 <= length) {
            *ip = rd32(p + at);
            *ttl = t;
            return true;
        }
        if (qtype == 28 && type == 28 && cls == 1 && size == 16 && at + 16 <= length && (*ip = net_v6_handle(p + at))) {
            *ttl = t;
            return true;
        }
        at += size;
    }
    return false;
}

static void remember(const char *name, uint32_t ip, uint32_t ttl)
{
    struct cached *c = &cache[cache_next++ % CACHE];
    str_copy(c->name, name, sizeof(c->name));
    c->ip = ip;
    c->expires = net_now() + (uint64_t)MIN(MAX(ttl, 30u), 3600u) * 1000;
}

/* /home/etc/hosts (C:\Windows\System32\drivers\etc\hosts): "address name..." lines, read again when it changes */
#define HOSTS_FILE "/home/etc/hosts"

static char *hosts;
static uint32_t hosts_mtime, hosts_size;

static bool hosts_lookup(const char *name, uint32_t *ip)
{
    struct vstat st;
    if (vfs_stat(HOSTS_FILE, &st) != 0) {
        kfree(hosts);
        hosts = NULL;
        return false;
    }
    if (!hosts || st.mtime != hosts_mtime || st.size != hosts_size) {
        kfree(hosts);
        hosts = NULL;
        size_t len;
        if (vfs_read_all(HOSTS_FILE, &hosts, &len) != 0)
            return false;
        hosts_mtime = st.mtime;
        hosts_size = st.size;
    }
    for (const char *p = hosts; *p;) {
        const char *end = strchr(p, '\n');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        char line[256], *words[8];
        str_copy(line, p, MIN(n + 1, sizeof(line)));
        p += n + (end ? 1 : 0);
        char *hash = strchr(line, '#');
        if (hash)
            *hash = 0;
        int count = 0;
        for (char *w = line; *w && count < 8;) {
            while (*w && is_space(*w))
                *w++ = 0;
            if (!*w)
                break;
            words[count++] = w;
            while (*w && !is_space(*w))
                w++;
        }
        uint32_t addr;
        if (count < 2 || !net_parse_ip(words[0], &addr))
            continue;
        for (int i = 1; i < count; i++)
            if (!str_casecmp(words[i], name)) {
                *ip = addr;
                return true;
            }
    }
    return false;
}

static bool has_v4(void)
{
    for (int i = 0; i < net_interface_count(); i++)
        if (net_interface(i)->configured)
            return true;
    return false;
}

static bool has_v6(void)
{
    if (wg_blocks_v6(0))
        return false;
    for (int i = 0; i < net_interface_count(); i++)
        if (net_v6_info(i)->global_ok)
            return true;
    return false;
}

static uint32_t dns_override;

void net_set_dns_override(uint32_t server)
{
    dns_override = server;
    for (int i = 0; i < CACHE; i++)
        cache[i].name[0] = 0;
}

static uint32_t dns_chosen;

static void get_dns(char *buf, size_t cap)
{
    if (dns_chosen)
        net_format_ip(dns_chosen, buf, cap);
    else
        str_copy(buf, "auto", cap);
}

static int set_dns(struct shell *sh, const char *value)
{
    UNUSED(sh);
    uint32_t ip = 0;
    if (strcmp(value, "auto") && !net_parse_ip(value, &ip))
        return E_INVAL;
    dns_chosen = ip;
    for (int i = 0; i < CACHE; i++)
        cache[i].name[0] = 0;
    return 0;
}

static const struct setting s_dns = {"dnsserver", "auto|<address>", "the DNS server (auto: from the network)", get_dns,
                                     set_dns};
SETTING(s_dns);

/* The VPN's server first, then a chosen one, then the one DHCP gave, then the one the IPv6 router announced. */
uint32_t net_dns_server(void)
{
    if (dns_override)
        return dns_override;
    if (dns_chosen)
        return dns_chosen;
    struct net_iface *up = net_primary();
    if (up && up->dns)
        return up->dns;
    for (int i = 0; i < net_interface_count(); i++)
        if (net_interface(i)->configured && net_interface(i)->dns)
            return net_interface(i)->dns;
    for (int i = 0; i < net_interface_count(); i++)
        if (net_v6_info(i)->dns_ok && net_v6_info(i)->global_ok)
            return net_v6_info(i)->dns_h;
    return 0;
}

int net_resolve_start(const char *name, struct dns_query *q, uint32_t *ip)
{
    q->sock = -1;
    if (net_parse_ip(name, ip))
        return 0;
    if (hosts_lookup(name, ip))
        return 0;
    if (!str_casecmp(name, "localhost")) {
        *ip = LOOPBACK;
        return 0;
    }
    uint64_t now = net_now();
    for (int i = 0; i < CACHE; i++)
        if (cache[i].name[0] && !str_casecmp(cache[i].name, name) && now < cache[i].expires) {
            *ip = cache[i].ip;
            return 0;
        }
    net_await_address();
    uint32_t server = net_dns_server();
    if (!server)
        return E_UNREACH;
    memset(q->query, 0, 12);
    q->id = (uint16_t)hal_entropy();
    wr16(q->query, q->id);
    q->query[2] = 0x01;
    wr16(q->query + 4, 1);
    size_t n = encode(name, q->query + 12, sizeof(q->query) - 16);
    if (!n)
        return E_INVAL;
    q->qtype = has_v4() ? 1 : 28;
    wr16(q->query + 12 + n, q->qtype);
    wr16(q->query + 14 + n, 1);
    q->length = (uint16_t)(16 + n);
    q->server = server;
    q->attempt = 0;
    str_copy(q->name, name, sizeof(q->name));
    q->sock = net_socket(NET_UDP);
    if (q->sock < 0)
        return q->sock;
    net_sendto(q->sock, q->query, q->length, server, 53);
    q->sent = net_now();
    return 1;
}

int net_resolve_poll(struct dns_query *q, uint32_t *ip, int timeout_ms)
{
    if (q->sock < 0)
        return E_INVAL;
    int err = E_AGAIN;
    uint8_t reply[512];
    uint32_t from;
    uint16_t port;
    long got;
    while (err == E_AGAIN && (got = net_recvfrom(q->sock, reply, sizeof(reply), &from, &port)) > 0) {
        uint32_t ttl = 0;
        if (parse(reply, (size_t)got, q->id, q->qtype, ip, &ttl)) {
            remember(q->name, *ip, ttl);
            err = 0;
        } else if (got >= 4 && rd16(reply) == q->id) {
            err = E_NOENT;
            /* no IPv4 address for the name: ask for an IPv6 one when this computer has IPv6 */
            if (q->qtype == 1 && has_v6()) {
                q->qtype = 28;
                q->id = (uint16_t)hal_entropy();
                wr16(q->query, q->id);
                wr16(q->query + q->length - 4, 28);
                net_sendto(q->sock, q->query, q->length, q->server, 53);
                q->sent = net_now();
                q->attempt = 0;
                err = E_AGAIN;
            }
        }
    }
    if (err == E_AGAIN && net_now() - q->sent >= (uint64_t)(timeout_ms / 4 + 1)) {
        if (++q->attempt >= 4) {
            err = E_TIMEDOUT;
        } else {
            net_sendto(q->sock, q->query, q->length, q->server, 53);
            /* the router's resolver did not answer: public ones are asked as well (not through a VPN) */
            if (!dns_override && q->qtype == 1) {
                net_sendto(q->sock, q->query, q->length, net_ip(1, 1, 1, 1), 53);
                net_sendto(q->sock, q->query, q->length, net_ip(8, 8, 8, 8), 53);
            }
            q->sent = net_now();
        }
    }
    if (err != E_AGAIN)
        net_resolve_cancel(q);
    return err;
}

void net_resolve_cancel(struct dns_query *q)
{
    if (q->sock >= 0)
        net_close(q->sock);
    q->sock = -1;
}

int net_resolve(const char *name, uint32_t *ip, int timeout_ms)
{
    struct dns_query q;
    int err = net_resolve_start(name, &q, ip);
    while (err == 1 || err == E_AGAIN) {
        net_wait(2);
        err = net_resolve_poll(&q, ip, timeout_ms);
    }
    return err;
}
