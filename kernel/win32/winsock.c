#include <synth/appperm.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/log.h>
#include <synth/net.h>
#include <synth/string.h>
#include <synth/wfp.h>

#include "win32.h"

#define SOCKET_BASE 0x6000u
#define INVALID_SOCKET (~0u)
#define SOCKET_ERROR (-1)
#define AF_INET 2
#define SOCK_STREAM 1
#define SOCK_DGRAM 2
#define SOL_SOCKET 0xffff
#define FIONBIO 0x8004667eu
#define FIONREAD 0x4004667fu

enum {
    WSAEINTR = 10004,
    WSAEBADF = 10009,
    WSAEFAULT = 10014,
    WSAEINVAL = 10022,
    WSAEMFILE = 10024,
    WSAEWOULDBLOCK = 10035,
    WSAEINPROGRESS = 10036,
    WSAEALREADY = 10037,
    WSAENOTSOCK = 10038,
    WSAEMSGSIZE = 10040,
    WSAEPROTONOSUPPORT = 10043,
    WSAEOPNOTSUPP = 10045,
    WSAEAFNOSUPPORT = 10047,
    WSAEADDRINUSE = 10048,
    WSAENETUNREACH = 10051,
    WSAECONNABORTED = 10053,
    WSAECONNRESET = 10054,
    WSAENOBUFS = 10055,
    WSAEISCONN = 10056,
    WSAENOTCONN = 10057,
    WSAESHUTDOWN = 10058,
    WSAETIMEDOUT = 10060,
    WSAECONNREFUSED = 10061,
    WSAHOST_NOT_FOUND = 11001,
};

enum { FD_READ = 1, FD_WRITE = 2, FD_OOB = 4, FD_ACCEPT = 8, FD_CONNECT = 16, FD_CLOSE = 32 };

struct wsock {
    bool used, nonblocking;
    int id;
    int type;
    DWORD recv_timeout, send_timeout;
    HANDLE port;
    uint64_t key;
    HANDLE event;
    long mask, reported;
    bool v6;
};

#define STATUS_PENDING 0x103u
#define STATUS_CANCELLED 0xc0000120u
#define STATUS_CONNECTION_RESET 0xc000020du
#define WSA_IO_PENDING 997
#define WAIT_TIMEOUT 258u
#define MAX_PENDING 64

struct pending {
    bool used;
    UINT s;
    char *buf;
    ULONG len;
    uint32_t *ov;
    struct sockaddr_in *from;
    int *fromlen;
    /* AcceptEx: s listens, and the connection goes to the socket accept; its addresses follow len bytes of data in
       buf, local_room and remote_room bytes for each */
    UINT accept;
    DWORD local_room, remote_room;
    bool accepted;
};

struct sockaddr_in {
    uint16_t family;
    uint16_t port;
    uint32_t addr;
    uint8_t zero[8];
};

struct fd_set {
    UINT count;
    UINT sockets[64];
};

struct timeval {
    LONG sec, usec;
};

struct addrinfo {
    int flags, family, socktype, protocol;
    SIZE_T addrlen;
    char *canonname;
    struct sockaddr_in *addr;
    struct addrinfo *next;
};

struct addrinfo_w {
    int flags, family, socktype, protocol;
    SIZE_T addrlen;
    WCHAR *canonname;
    struct sockaddr_in *addr;
    struct addrinfo_w *next;
};

struct hostent {
    char *name;
    char **aliases;
    int16_t addrtype;
    int16_t length;
    char **addr_list;
};

static W32_STATE struct wsock socks[NET_MAX_SOCKETS];
static W32_STATE struct pending pending[MAX_PENDING];
static W32_STATE int started;
static W32_STATE char ntoa_buffer[16];
static W32_STATE struct hostent host;
static W32_STATE char host_name[64];
static W32_STATE uint32_t host_addr;
static W32_STATE char *host_addrs[2];
static W32_STATE char *host_aliases[1];

static int wsa_error(int err)
{
    switch (err) {
    case E_AGAIN: return WSAEWOULDBLOCK;
    case E_CONNREFUSED: return WSAECONNREFUSED;
    case E_CONNRESET: return WSAECONNRESET;
    case E_TIMEDOUT: return WSAETIMEDOUT;
    case E_NOTCONN: return WSAENOTCONN;
    case E_ADDRINUSE: return WSAEADDRINUSE;
    case E_UNREACH: return WSAENETUNREACH;
    case E_BADF: return WSAENOTSOCK;
    case E_MFILE: return WSAEMFILE;
    case E_NOMEM: return WSAENOBUFS;
    case E_PIPE: return WSAESHUTDOWN;
    case E_NOENT: return WSAHOST_NOT_FOUND;
    case E_RANGE: return WSAEMSGSIZE;
    case E_PERM: return 10013;
    case E_BUSY: return WSAEISCONN;
    default: return WSAEINVAL;
    }
}

static int fail(int err)
{
    w32_set_error((DWORD)wsa_error(err));
    return SOCKET_ERROR;
}

/* the firewall by program: Settings, Privacy & Security can block a program's network */
bool w32_net_allowed(void)
{
    return appperm_allowed(w32 && w32->main ? w32->main->name : NULL, "network");
}

#define BLOCKED() (!w32_net_allowed() ? (w32_set_error(10013), true) : false) /* WSAEACCES */

static struct wsock *sock_of(UINT s)
{
    if (s < SOCKET_BASE || s >= SOCKET_BASE + NET_MAX_SOCKETS || !socks[s - SOCKET_BASE].used) {
        w32_set_error(WSAENOTSOCK);
        return NULL;
    }
    return &socks[s - SOCKET_BASE];
}

/* the Windows Filtering Platform (wfp.c): whether the filters firewalls and VPN clients added block this
   connection at an ALE layer. Addresses and ports in host order; WSAEACCES when they do. */
static bool filtered(const struct wsock *w, int sock, const uint8_t *layer, uint32_t remote_ip, uint16_t remote_port)
{
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* the 32-bit kernel has no fwpuclnt.dll, so no filters */
    (void)w, (void)sock, (void)layer, (void)remote_ip, (void)remote_port;
    return false;
#else
    struct wfp_values v;
    memset(&v, 0, sizeof(v));
    memcpy(v.layer, layer, 16);
    uint32_t ip = 0;
    uint16_t port = 0;
    net_local(sock, &ip, &port);
    v.local_ip = ip ? ip : (remote_ip >> 24) == 127 ? remote_ip : 0;
    v.local_port = port;
    v.remote_ip = remote_ip;
    v.remote_port = remote_port;
    v.protocol = w->type == SOCK_STREAM ? 6 : 17;
    v.pid = w32_current_pid();
    w32_wfp_app_id(v.app, sizeof(v.app));
    uint64_t by;
    if (!wfp_blocks(&v, &by))
        return false;
    w32_set_error(10013);
    return true;
#endif
}

static UINT handle_of(int id)
{
    return SOCKET_BASE + (UINT)id;
}

static void wait_step(void)
{
    net_poll();
    w32_wait_process(0, true, NULL, NULL);
}

static uint64_t deadline_after(uint64_t start, uint64_t ms, bool forever)
{
    return forever ? 0 : start + ms;
}

static uint32_t to_host(uint32_t be)
{
    return net_htonl(be);
}

/* IPv6 sockets: ::1, :: and ::ffff:a.b.c.d stand for their IPv4 addresses, other IPv6 addresses for the handles
   the kernel gives them (synth/net.h), so one socket layer serves both */
#define AF_INET6 23
#define SOCKADDR_IN6 28

static void fill_addr6(uint8_t *out, int *len, uint32_t ip, uint16_t port)
{
    if (len && *len < SOCKADDR_IN6) {
        *len = SOCKADDR_IN6;
        return;
    }
    memset(out, 0, SOCKADDR_IN6);
    uint16_t family = AF_INET6, be_port = net_htons(port);
    uint32_t be = net_htonl(ip);
    memcpy(out, &family, 2);
    memcpy(out + 2, &be_port, 2);
    if (net_is_v6(ip)) {
        net_v6_addr(ip, out + 8);
    } else if (ip == 0x7f000001u) {
        out[23] = 1;
    } else if (ip) {
        out[18] = out[19] = 0xff;
        memcpy(out + 20, &be, 4);
    }
    if (len)
        *len = SOCKADDR_IN6;
}

static const struct sockaddr_in *v4_addr(const void *addr, int len, struct sockaddr_in *tmp)
{
    const uint8_t *a = addr;
    uint16_t family;
    if (!a || len < 2 || (memcpy(&family, a, 2), family != AF_INET6))
        return addr;
    static const uint8_t zero[10];
    const uint8_t *ip = a + 8;
    if (len < SOCKADDR_IN6)
        return NULL;
    memset(tmp, 0, sizeof(*tmp));
    tmp->family = AF_INET;
    memcpy(&tmp->port, a + 2, 2);
    if (memcmp(ip, zero, 10)) {
        uint32_t h = net_v6_handle(ip);
        if (!h)
            return NULL;
        tmp->addr = net_htonl(h);
        return tmp;
    }
    if (ip[10] == 0xff && ip[11] == 0xff)
        memcpy(&tmp->addr, ip + 12, 4);
    else if (!ip[10] && !ip[11] && !ip[12] && !ip[13] && !ip[14] && ip[15] <= 1)
        tmp->addr = ip[15] ? net_htonl(0x7f000001u) : 0;
    else
        return NULL;
    return tmp;
}

static void fill_addr(struct sockaddr_in *out, int *len, uint32_t ip, uint16_t port)
{
    if (!out)
        return;
    if (len && *len < (int)sizeof(*out)) {
        *len = sizeof(*out);
        return;
    }
    memset(out, 0, sizeof(*out));
    out->family = AF_INET;
    out->port = net_htons(port);
    out->addr = net_htonl(ip);
    if (len)
        *len = sizeof(*out);
}

static void sock_addr(const struct wsock *w, struct sockaddr_in *out, int *len, uint32_t ip, uint16_t port)
{
    if (out && w->v6)
        fill_addr6((uint8_t *)out, len, ip, port);
    else
        fill_addr(out, len, ip, port);
}

static int WINAPI WSAStartup(DWORD version_arg, uint8_t *data)
{
    WORD version = (WORD)version_arg;
    if (data) {
        memset(data, 0, 400);
        WORD v = (WORD)((version & 0xff) > 2 ? 0x0202 : version);
        memcpy(data, &v, 2);
        WORD high = 0x0202;
        memcpy(data + 2, &high, 2);
        str_copy((char *)data + 4, "SynthOS sockets", 257);
        str_copy((char *)data + 261, "Running", 129);
        uint16_t max_sockets = NET_MAX_SOCKETS, max_udp = 1472;
        memcpy(data + 390, &max_sockets, 2);
        memcpy(data + 392, &max_udp, 2);
    }
    started++;
    return 0;
}

static int WINAPI WSACleanup(void)
{
    if (started)
        started--;
    return 0;
}

static int WINAPI WSAGetLastError(void)
{
    return (int)w32_error();
}

static void WINAPI WSASetLastError(int e)
{
    w32_set_error((DWORD)e);
}

static UINT WINAPI socket(int family, int type, int protocol)
{
    UNUSED(protocol);
    if (family != AF_INET && family != AF_INET6) {
        w32_set_error(WSAEAFNOSUPPORT);
        return INVALID_SOCKET;
    }
    if (type != SOCK_STREAM && type != SOCK_DGRAM) {
        w32_set_error(WSAEPROTONOSUPPORT);
        return INVALID_SOCKET;
    }
#ifdef __x86_64__
    /* one program may not take the whole table: a hung or leaking one would cut every other off the network
     */
    int mine = 0;
    for (int i = 0; i < NET_MAX_SOCKETS; i++)
        mine += socks[i].used;
    if (mine >= NET_MAX_SOCKETS * 3 / 4) {
        klog("winsock: %s holds %d sockets, refusing more", w32->main ? w32->main->name : "program", mine);
        w32_set_error(WSAEMFILE);
        return INVALID_SOCKET;
    }
#endif
    int id = net_socket(type == SOCK_STREAM ? NET_TCP : NET_UDP);
    if (id < 0) {
        fail(id);
        return INVALID_SOCKET;
    }
    net_set_owner(id, w32_current_pid());
    socks[id] = (struct wsock){true, false, id, type, 0, 0, NULL, 0, NULL, 0, 0, family == AF_INET6};
    return handle_of(id);
}

static UINT WINAPI WSASocketA(int family, int type, int protocol, void *info, UINT group, DWORD flags)
{
    UNUSED(info);
    UNUSED(group);
    UNUSED(flags);
    return socket(family, type, protocol);
}

static int WINAPI closesocket(UINT s)
{
    struct wsock *w = sock_of(s);
    if (!w)
        return SOCKET_ERROR;
    net_close(w->id);
    w->used = false;
    return 0;
}

static int WINAPI bind(UINT s, const struct sockaddr_in *addr, int len)
{
    struct wsock *w = sock_of(s);
    struct sockaddr_in tmp;
    if (!w)
        return SOCKET_ERROR;
    if ((addr = v4_addr(addr, len, &tmp)) == &tmp)
        len = sizeof(tmp);
    if (!addr || len < (int)sizeof(*addr) || addr->family != AF_INET)
        return fail(E_INVAL);
    int err = net_bind(w->id, to_host(addr->addr), net_htons(addr->port));
    return err ? fail(err) : 0;
}

static int WINAPI listen(UINT s, int backlog)
{
    struct wsock *w = sock_of(s);
    if (!w || BLOCKED() || filtered(w, w->id, WFP_LAYER_ALE_AUTH_LISTEN_V4, 0, 0))
        return SOCKET_ERROR;
    int err = net_listen(w->id, backlog);
    return err ? fail(err) : 0;
}

static bool expired(uint64_t start, DWORD timeout)
{
    return timeout && hal_ticks_ms() - start >= timeout;
}

static UINT WINAPI accept(UINT s, struct sockaddr_in *addr, int *len)
{
    struct wsock *w = sock_of(s);
    if (!w)
        return INVALID_SOCKET;
    for (;;) {
        uint32_t ip;
        uint16_t port;
        int c = net_accept(w->id, &ip, &port);
        if (c >= 0 && filtered(w, c, WFP_LAYER_ALE_AUTH_RECV_ACCEPT_V4, ip, port)) {
            net_close(c); /* a connection the filters refuse is dropped before the program sees it */
            continue;
        }
        if (c >= 0) {
            net_set_owner(c, w32_current_pid());
            socks[c] = (struct wsock){true, w->nonblocking, c, SOCK_STREAM, w->recv_timeout, w->send_timeout, NULL, 0, NULL, 0, 0,
                                      w->v6};
            sock_addr(w, addr, len, ip, port);
            return handle_of(c);
        }
        if (c != E_AGAIN || w->nonblocking) {
            fail(c);
            return INVALID_SOCKET;
        }
        wait_step();
    }
}

static int WINAPI connect(UINT s, const struct sockaddr_in *addr, int len)
{
    struct wsock *w = sock_of(s);
    struct sockaddr_in tmp;
    if (!w || BLOCKED())
        return SOCKET_ERROR;
    if (addr && len >= 2 && !(addr = v4_addr(addr, len, &tmp))) {
        w32_set_error(10051);
        return SOCKET_ERROR;
    }
    if (addr == &tmp)
        len = sizeof(tmp);
    if (!addr || len < (int)sizeof(*addr) || addr->family != AF_INET)
        return fail(E_INVAL);
    if (filtered(w, w->id, WFP_LAYER_ALE_AUTH_CONNECT_V4, to_host(addr->addr), net_htons(addr->port)))
        return SOCKET_ERROR;
    int err = net_connect_start(w->id, to_host(addr->addr), net_htons(addr->port));
    if (w->type == SOCK_DGRAM)
        return err ? fail(err) : 0;
    if (err != E_AGAIN)
        return fail(err == E_BUSY ? E_BUSY : err);
    if (w->nonblocking) {
        w32_set_error(WSAEWOULDBLOCK);
        return SOCKET_ERROR;
    }
    uint64_t start = hal_ticks_ms();
    while (!net_connected(w->id) && !net_error(w->id)) {
        if (hal_ticks_ms() - start > 21000)
            return fail(E_TIMEDOUT);
        wait_step();
    }
    return net_error(w->id) ? fail(net_error(w->id)) : 0;
}

static int WINAPI send(UINT s, const char *buf, int len, int flags)
{
    UNUSED(flags);
    struct wsock *w = sock_of(s);
    if (!w)
        return SOCKET_ERROR;
    if (len < 0)
        return fail(E_INVAL);
    int sent = 0;
    uint64_t start = hal_ticks_ms();
    while (sent < len) {
        long n = net_send(w->id, buf + sent, (size_t)(len - sent));
        if (n > 0) {
            sent += (int)n;
            continue;
        }
        if (n != E_AGAIN)
            return sent ? sent : fail((int)n);
        if (w->nonblocking) {
            w->reported &= ~FD_WRITE;
            return sent ? sent : fail(E_AGAIN);
        }
        if (expired(start, w->send_timeout))
            return sent ? sent : fail(E_TIMEDOUT);
        wait_step();
    }
    net_poll();
    return sent;
}

static int WINAPI recv(UINT s, char *buf, int len, int flags)
{
    UNUSED(flags);
    struct wsock *w = sock_of(s);
    if (!w)
        return SOCKET_ERROR;
    uint64_t start = hal_ticks_ms();
    for (;;) {
        long n = net_recv(w->id, buf, (size_t)MAX(len, 0));
        if (n >= 0)
            return (int)n;
        if (n != E_AGAIN || w->nonblocking)
            return fail((int)n);
        if (expired(start, w->recv_timeout))
            return fail(E_TIMEDOUT);
        wait_step();
    }
}

static int WINAPI sendto(UINT s, const char *buf, int len, int flags, const struct sockaddr_in *to, int tolen)
{
    struct wsock *w = sock_of(s);
    if (!w)
        return SOCKET_ERROR;
    if (w->type == SOCK_STREAM || !to)
        return send(s, buf, len, flags);
    if (BLOCKED())
        return SOCKET_ERROR;
    struct sockaddr_in tmp;
    if ((to = v4_addr(to, tolen, &tmp)) == &tmp)
        tolen = sizeof(tmp);
    if (!to || tolen < (int)sizeof(*to))
        return fail(E_INVAL);
    if (filtered(w, w->id, WFP_LAYER_ALE_AUTH_CONNECT_V4, to_host(to->addr), net_htons(to->port)))
        return SOCKET_ERROR;
    long n = net_sendto(w->id, buf, (size_t)MAX(len, 0), to_host(to->addr), net_htons(to->port));
    return n < 0 ? fail((int)n) : (int)n;
}

static int WINAPI recvfrom(UINT s, char *buf, int len, int flags, struct sockaddr_in *from, int *fromlen)
{
    UNUSED(flags);
    struct wsock *w = sock_of(s);
    if (!w)
        return SOCKET_ERROR;
    uint64_t start = hal_ticks_ms();
    for (;;) {
        uint32_t ip = 0;
        uint16_t port = 0;
        long n = net_recvfrom(w->id, buf, (size_t)MAX(len, 0), &ip, &port);
        if (n >= 0) {
            sock_addr(w, from, fromlen, ip, port);
            return (int)n;
        }
        if (n != E_AGAIN || w->nonblocking)
            return fail((int)n);
        if (expired(start, w->recv_timeout))
            return fail(E_TIMEDOUT);
        wait_step();
    }
}

static int WINAPI shutdown(UINT s, int how)
{
    struct wsock *w = sock_of(s);
    if (!w)
        return SOCKET_ERROR;
    if (how != 0)
        net_shutdown(w->id);
    return 0;
}

static int WINAPI ioctlsocket(UINT s, LONG cmd, ULONG *arg)
{
    struct wsock *w = sock_of(s);
    if (!w)
        return SOCKET_ERROR;
    if ((uint32_t)cmd == FIONBIO) {
        w->nonblocking = arg && *arg;
        return 0;
    }
    if ((uint32_t)cmd == FIONREAD) {
        struct net_socket_info list[NET_MAX_SOCKETS];
        int n = net_sockets(list, NET_MAX_SOCKETS);
        *arg = 0;
        for (int i = 0; i < n; i++)
            if (list[i].id == w->id)
                *arg = (ULONG)list[i].queued_rx;
        return 0;
    }
    return fail(E_INVAL);
}

static int WINAPI setsockopt(UINT s, int level, int name, const char *value, int len)
{
    struct wsock *w = sock_of(s);
    if (!w)
        return SOCKET_ERROR;
    DWORD v = 0;
    if (value && len >= 4)
        memcpy(&v, value, 4);
    else if (value && len >= 1)
        v = (uint8_t)value[0];
    if (level == SOL_SOCKET) {
        if (name == 0x1006)
            w->recv_timeout = v;
        else if (name == 0x1005)
            w->send_timeout = v;
        else if (name == 0x20)
            net_set_broadcast(w->id, v != 0);
    }
    return 0;
}

static int WINAPI getsockopt(UINT s, int level, int name, char *value, int *len)
{
    struct wsock *w = sock_of(s);
    if (!w)
        return SOCKET_ERROR;
    DWORD v = 0;
    if (level == SOL_SOCKET && name == 0x1007)
        v = net_error(w->id) ? (DWORD)wsa_error(net_error(w->id)) : 0;
    else if (level == SOL_SOCKET && name == 0x1008)
        v = (DWORD)w->type;
    else if (level == SOL_SOCKET && name == 0x1006)
        v = w->recv_timeout;
    else if (level == SOL_SOCKET && name == 0x1005)
        v = w->send_timeout;
    else if (level == SOL_SOCKET && (name == 0x1001 || name == 0x1002))
        v = 65536;
    if (value && len && *len >= 4) {
        memcpy(value, &v, 4);
        *len = 4;
    }
    return 0;
}

static int WINAPI getsockname(UINT s, struct sockaddr_in *addr, int *len)
{
    struct wsock *w = sock_of(s);
    if (!w)
        return SOCKET_ERROR;
    uint32_t ip;
    uint16_t port;
    int err = net_local(w->id, &ip, &port);
    if (err)
        return fail(err);
    sock_addr(w, addr, len, ip, port);
    return 0;
}

static int WINAPI getpeername(UINT s, struct sockaddr_in *addr, int *len)
{
    struct wsock *w = sock_of(s);
    if (!w)
        return SOCKET_ERROR;
    uint32_t ip;
    uint16_t port;
    int err = net_peer(w->id, &ip, &port);
    if (err)
        return fail(err);
    sock_addr(w, addr, len, ip, port);
    return 0;
}

static bool in_set(const struct fd_set *set, UINT s)
{
    for (UINT i = 0; set && i < MIN(set->count, 64u); i++)
        if (set->sockets[i] == s)
            return true;
    return false;
}

static int WINAPI __WSAFDIsSet(UINT s, struct fd_set *set)
{
    return in_set(set, s);
}

static int filter(struct fd_set *set, bool (*ready)(int))
{
    if (!set)
        return 0;
    UINT kept = 0;
    for (UINT i = 0; i < MIN(set->count, 64u); i++) {
        struct wsock *w = sock_of(set->sockets[i]);
        if (w && ready(w->id))
            set->sockets[kept++] = set->sockets[i];
    }
    set->count = kept;
    return (int)kept;
}

static int count_ready(const struct fd_set *set, bool (*ready)(int))
{
    int n = 0;
    for (UINT i = 0; set && i < MIN(set->count, 64u); i++) {
        UINT s = set->sockets[i];
        if (s >= SOCKET_BASE && s < SOCKET_BASE + NET_MAX_SOCKETS && socks[s - SOCKET_BASE].used &&
            ready(socks[s - SOCKET_BASE].id))
            n++;
    }
    return n;
}

static bool has_error(int id)
{
    return net_error(id) != 0;
}

static bool write_ready(int id)
{
    return net_writable(id) && !net_error(id);
}

static int WINAPI select(int nfds, struct fd_set *r, struct fd_set *wr, struct fd_set *ex, const struct timeval *t)
{
    UNUSED(nfds);
    uint64_t start = hal_ticks_ms();
    uint64_t timeout = t ? (uint64_t)t->sec * 1000 + (uint64_t)t->usec / 1000 : 0;
    for (;;) {
        net_poll();
        int n = count_ready(r, net_readable) + count_ready(wr, write_ready) + count_ready(ex, has_error);
        if (n || (t && hal_ticks_ms() - start >= timeout)) {
            filter(r, net_readable);
            filter(wr, write_ready);
            filter(ex, has_error);
            return n;
        }
        w32_wait_process(deadline_after(start, timeout, !t), true, NULL, NULL);
    }
}


#define FD_EDGE (FD_CONNECT | FD_WRITE | FD_CLOSE)

/* FD_CONNECT, FD_WRITE and FD_CLOSE fire once, like on Windows; FD_WRITE re-arms when a send would block. */
static long sock_events(struct wsock *w)
{
    long ev = 0;
    if (net_readable(w->id))
        ev |= FD_READ | FD_ACCEPT;
    if (write_ready(w->id))
        ev |= FD_WRITE | FD_CONNECT;
    if (net_error(w->id))
        ev |= FD_CLOSE | FD_READ | FD_CONNECT;
    return ev & w->mask & ~(w->reported & FD_EDGE);
}

void w32_sock_poll(void)
{
    bool any = false;
    for (int i = 0; i < NET_MAX_SOCKETS && !any; i++)
        any = socks[i].used && socks[i].event;
    if (!any)
        return;
    net_poll();
    if (w32)
        w32->net_seen = net_activity();
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        struct w32_object *o = socks[i].used && socks[i].event ? w32_handle_get(socks[i].event) : NULL;
        if (o && o->type == WH_EVENT && !*w32_sync_value(o) && sock_events(&socks[i])) {
            *w32_sync_value(o) = 1;
            w32_signal();
        }
    }
}

static HANDLE WINAPI WSACreateEvent(void)
{
    HANDLE h = w32_handle_new(WH_EVENT);
    struct w32_object *o = w32_handle_get(h);
    if (o)
        o->manual = true;
    return h;
}

static BOOL WINAPI WSASetEvent(HANDLE h)
{
    struct w32_object *o = w32_handle_get(h);
    if (!o || o->type != WH_EVENT)
        return FALSE;
    *w32_sync_value(o) = 1;
    return TRUE;
}

static BOOL WINAPI WSAResetEvent(HANDLE h)
{
    struct w32_object *o = w32_handle_get(h);
    if (!o || o->type != WH_EVENT)
        return FALSE;
    *w32_sync_value(o) = 0;
    return TRUE;
}

static BOOL WINAPI WSACloseEvent(HANDLE h)
{
    for (int i = 0; i < NET_MAX_SOCKETS; i++)
        if (socks[i].used && socks[i].event == h)
            socks[i].event = NULL;
    return w32_handle_close(h);
}

static int WINAPI WSAEventSelect(UINT s, HANDLE event, long mask)
{
    struct wsock *w = sock_of(s);
    if (!w)
        return SOCKET_ERROR;
    w->event = event;
    w->mask = event ? mask : 0;
    w->reported = 0;
    if (event) {
        w->nonblocking = true;
        w32->net_watch = true;
    }
    return 0;
}

struct network_events {
    long events;
    int errors[10];
};

static int WINAPI WSAEnumNetworkEvents(UINT s, HANDLE event, struct network_events *out)
{
    struct wsock *w = sock_of(s);
    if (!w || !out)
        return SOCKET_ERROR;
    net_poll();
    memset(out, 0, sizeof(*out));
    out->events = sock_events(w);
    w->reported |= out->events & FD_EDGE;
    int err = net_error(w->id);
    if (err && (out->events & FD_CLOSE))
        out->errors[5] = WSAECONNRESET;
    if (err && (out->events & FD_CONNECT))
        out->errors[4] = wsa_error(err);
    if (event)
        WSAResetEvent(event);
    return 0;
}

static DWORD WINAPI WSAWaitForMultipleEvents(DWORD count, const HANDLE *events, BOOL all, DWORD timeout, BOOL alertable)
{
    UNUSED(alertable);
    uint64_t start = hal_ticks_ms();
    for (;;) {
        net_poll();
        for (int i = 0; i < NET_MAX_SOCKETS; i++)
            if (socks[i].used && socks[i].event && sock_events(&socks[i]))
                WSASetEvent(socks[i].event);
        DWORD set = 0, first = WAIT_TIMEOUT;
        for (DWORD i = 0; i < count; i++) {
            struct w32_object *o = w32_handle_get(events[i]);
            if (o && o->type == WH_EVENT && *w32_sync_value(o)) {
                set++;
                if (first == WAIT_TIMEOUT)
                    first = i;
            }
        }
        if (set && (!all || set == count))
            return first;
        if (timeout != 0xffffffffu && hal_ticks_ms() - start >= timeout)
            return WAIT_TIMEOUT;
        w32_wait_process(deadline_after(start, timeout, timeout == 0xffffffffu), true, NULL, NULL);
    }
}

struct pollfd {
    UINT fd;
    int16_t events, revents;
};

static int WINAPI WSAPoll(struct pollfd *fds, ULONG count, int timeout)
{
    uint64_t start = hal_ticks_ms();
    for (;;) {
        net_poll();
        int ready = 0;
        for (ULONG i = 0; i < count; i++) {
            fds[i].revents = 0;
            struct wsock *w = sock_of(fds[i].fd);
            if (!w) {
                fds[i].revents = 0x4000;
                ready++;
                continue;
            }
            if ((fds[i].events & 0x300) && net_readable(w->id))
                fds[i].revents |= (int16_t)(fds[i].events & 0x300);
            if ((fds[i].events & 0x10) && write_ready(w->id))
                fds[i].revents |= 0x10;
            if (net_error(w->id))
                fds[i].revents |= 1;
            if (fds[i].revents)
                ready++;
        }
        if (ready || (timeout >= 0 && hal_ticks_ms() - start >= (uint64_t)timeout))
            return ready;
        w32_wait_process(deadline_after(start, (uint64_t)timeout, timeout < 0), true, NULL, NULL);
    }
}

static uint32_t WINAPI ws_htonl(uint32_t v)
{
    return net_htonl(v);
}

static uint16_t WINAPI ws_htons(DWORD v_arg)
{
    uint16_t v = (uint16_t)v_arg;
    return net_htons(v);
}

static uint32_t WINAPI inet_addr(const char *s)
{
    uint32_t ip;
    return s && net_parse_ip(s, &ip) ? net_htonl(ip) : 0xffffffffu;
}

static char *WINAPI inet_ntoa(uint32_t be)
{
    net_format_ip(net_htonl(be), ntoa_buffer, sizeof(ntoa_buffer));
    return ntoa_buffer;
}

static int WINAPI inet_pton(int family, const char *s, void *out)
{
    uint32_t ip;
    if (family == AF_INET6)
        return net_parse_ip6(s, out) ? 1 : 0;
    if (family != AF_INET) {
        w32_set_error(WSAEAFNOSUPPORT);
        return -1;
    }
    if (!net_parse_ip(s, &ip))
        return 0;
    uint32_t be = net_htonl(ip);
    memcpy(out, &be, 4);
    return 1;
}

static const char *WINAPI inet_ntop(int family, const void *addr, char *out, SIZE_T cap)
{
    if (family == AF_INET6) {
        net_format_ip6(addr, out, cap);
        return out;
    }
    if (family != AF_INET) {
        w32_set_error(WSAEAFNOSUPPORT);
        return NULL;
    }
    uint32_t be;
    memcpy(&be, addr, 4);
    net_format_ip(net_htonl(be), out, cap);
    return out;
}

static int WINAPI gethostname(char *out, int len)
{
    if (len < 8)
        return fail(E_INVAL);
    str_copy(out, "synthos", (size_t)len);
    return 0;
}

static int WINAPI GetHostNameW(WCHAR *out, int len)
{
    char name[16];
    if (gethostname(name, sizeof(name)) != 0)
        return -1;
    if (len <= (int)strlen(name))
        return fail(E_INVAL);
    for (int i = 0;; i++)
        if (!(out[i] = (WCHAR)name[i]))
            break;
    return 0;
}

static struct hostent *WINAPI gethostbyname(const char *name)
{
    uint32_t ip;
    int err = net_resolve(name, &ip, 5000);
    if (err) {
        fail(err);
        return NULL;
    }
    str_copy(host_name, name, sizeof(host_name));
    host_addr = net_htonl(ip);
    host_addrs[0] = (char *)&host_addr;
    host_addrs[1] = NULL;
    host_aliases[0] = NULL;
    host = (struct hostent){host_name, host_aliases, AF_INET, 4, host_addrs};
    return &host;
}

static struct hostent *WINAPI gethostbyaddr(const char *addr, int len, int type)
{
    UNUSED(type);
    if (len < 4)
        return NULL;
    memcpy(&host_addr, addr, 4);
    net_format_ip(net_htonl(host_addr), host_name, sizeof(host_name));
    host_addrs[0] = (char *)&host_addr;
    host_addrs[1] = NULL;
    host_aliases[0] = NULL;
    host = (struct hostent){host_name, host_aliases, AF_INET, 4, host_addrs};
    return &host;
}

static uint16_t service_port(const char *service)
{
    static const struct {
        const char *name;
        uint16_t port;
    } known[] = {{"http", 80}, {"https", 443}, {"ftp", 21}, {"ssh", 22}, {"telnet", 23}, {"smtp", 25},
                 {"domain", 53}, {"pop3", 110}, {"imap", 143}, {"ntp", 123}};
    if (!service)
        return 0;
    if (*service >= '0' && *service <= '9') {
        uint32_t v = 0;
        while (*service >= '0' && *service <= '9')
            v = v * 10 + (uint32_t)(*service++ - '0');
        return (uint16_t)v;
    }
    for (size_t i = 0; i < ARRAY_SIZE(known); i++)
        if (!strcmp(known[i].name, service))
            return known[i].port;
    return 0;
}

static int WINAPI getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                              struct addrinfo **out)
{
    if (hints && hints->family != 0 && hints->family != AF_INET && hints->family != AF_INET6)
        return WSAEAFNOSUPPORT;
    uint32_t ip = 0;
    if (node) {
        int err = net_resolve(node, &ip, 5000);
        if (err)
            return wsa_error(err);
    } else if (!(hints && (hints->flags & 1))) {
        ip = 0x7f000001u;
    }
    /* an IPv6 answer (or an IPv6-only question) comes back as sockaddr_in6, the rest as sockaddr_in */
    bool six = net_is_v6(ip) || (hints && hints->family == AF_INET6);
    struct addrinfo *a = w32_zalloc(sizeof(*a) + SOCKADDR_IN6);
    if (!a)
        return 8;
    a->family = six ? AF_INET6 : AF_INET;
    a->socktype = hints && hints->socktype ? hints->socktype : SOCK_STREAM;
    a->protocol = a->socktype == SOCK_DGRAM ? 17 : 6;
    a->addrlen = six ? SOCKADDR_IN6 : sizeof(struct sockaddr_in);
    a->addr = (struct sockaddr_in *)(a + 1);
    if (six)
        fill_addr6((uint8_t *)a->addr, NULL, ip, service_port(service));
    else
        fill_addr(a->addr, NULL, ip, service_port(service));
    if (node && hints && (hints->flags & 2))
        a->canonname = w32_strdup(node);
    *out = a;
    return 0;
}

static void WINAPI freeaddrinfo(struct addrinfo *a)
{
    while (a) {
        struct addrinfo *next = a->next;
        w32_free(a->canonname);
        w32_free(a);
        a = next;
    }
}

static int WINAPI GetAddrInfoW(const WCHAR *node, const WCHAR *service, const struct addrinfo_w *hints,
                               struct addrinfo_w **out)
{
    char *n = node ? w32_narrow(node) : NULL, *s = service ? w32_narrow(service) : NULL;
    struct addrinfo h = {0};
    if (hints) {
        h.flags = hints->flags & ~2;
        h.family = hints->family;
        h.socktype = hints->socktype;
    }
    struct addrinfo *a = NULL;
    int r = getaddrinfo(n, s, hints ? &h : NULL, &a);
    w32_free(n);
    w32_free(s);
    *out = (struct addrinfo_w *)a;
    return r;
}

static void WINAPI FreeAddrInfoW(struct addrinfo_w *a)
{
    freeaddrinfo((struct addrinfo *)a);
}

struct servent {
    char *name;
    char **aliases;
    int16_t port;
    char *proto;
};

static W32_STATE struct servent serv;
static W32_STATE char serv_name[16];
static W32_STATE char *serv_aliases[1];

static struct servent *WINAPI getservbyname(const char *name, const char *proto)
{
    uint16_t port = service_port(name);
    if (!port)
        return NULL;
    str_copy(serv_name, name, sizeof(serv_name));
    serv = (struct servent){serv_name, serv_aliases, (int16_t)net_htons(port), (char *)(proto ? proto : "tcp")};
    return &serv;
}

struct wsabuf {
    ULONG len;
    char *buf;
};

static void complete(UINT s, uint32_t *ov, DWORD bytes, uint32_t status)
{
    w32_ov_set(ov, status, bytes);
    uint32_t ev = w32_ov_event(ov);
    struct w32_object *event = ev & ~1u ? w32_handle_get((HANDLE)(uintptr_t)(ev & ~1u)) : NULL;
    if (event && event->type == WH_EVENT)
        *w32_sync_value(event) = 1;
    w32_signal();
    struct wsock *w = s >= SOCKET_BASE && s < SOCKET_BASE + NET_MAX_SOCKETS ? &socks[s - SOCKET_BASE] : NULL;
    if (w && w->port && !(ev & 1))
        w32_port_post(w->port, bytes, w->key, ov);
}

static long recv_now(struct wsock *w, char *buf, ULONG len, struct sockaddr_in *from, int *fromlen)
{
    if (!from)
        return net_recv(w->id, buf, len);
    uint32_t ip;
    uint16_t port;
    long n = net_recvfrom(w->id, buf, len, &ip, &port);
    if (n >= 0)
        sock_addr(w, from, fromlen, ip, port);
    return n;
}

static int overlapped_recv(UINT s, struct wsock *w, char *buf, ULONG len, DWORD *got, uint32_t *ov,
                           struct sockaddr_in *from, int *fromlen)
{
    long n = recv_now(w, buf, len, from, fromlen);
    if (n >= 0) {
        if (got)
            *got = (DWORD)n;
        complete(s, ov, (DWORD)n, 0);
        return 0;
    }
    if (n != E_AGAIN)
        return fail((int)n);
    for (int i = 0; i < MAX_PENDING; i++)
        if (!pending[i].used) {
            pending[i] = (struct pending){.used = true, .s = s, .buf = buf, .len = len, .ov = ov, .from = from, .fromlen = fromlen};
            w32->net_watch = true;
            w32_ov_set(ov, STATUS_PENDING, 0);
            w32_set_error(WSA_IO_PENDING);
            return SOCKET_ERROR;
        }
    return fail(E_NOMEM);
}

static void afd_poll_all(void);

/* an address in the AcceptEx buffer: its length, then the sockaddr */
static void put_address(const struct wsock *w, uint8_t *at, DWORD room, uint32_t ip, uint16_t port)
{
    uint8_t out[32];
    int len = sizeof(out);
    memset(out, 0, sizeof(out));
    sock_addr(w, (struct sockaddr_in *)out, &len, ip, port);
    if (room >= 4 + (DWORD)len) {
        memcpy(at, &len, 4);
        memcpy(at + 4, out, (size_t)len);
    }
}

/* how many bytes came with the accepted connection, or E_AGAIN while there is none (or no data yet) */
static long accept_now(struct pending *p)
{
    struct wsock *l = sock_of(p->s), *a = sock_of(p->accept);
    if (!l || !a)
        return E_BADF;
    while (!p->accepted) {
        uint32_t ip, lip = 0;
        uint16_t port, lport = 0;
        int c = net_accept(l->id, &ip, &port);
        if (c < 0)
            return c;
        if (filtered(l, c, WFP_LAYER_ALE_AUTH_RECV_ACCEPT_V4, ip, port)) {
            net_close(c);
            continue;
        }
        int err = net_move(c, a->id);
        if (err) {
            net_close(c);
            return err;
        }
        p->accepted = true;
        net_set_owner(a->id, w32_current_pid());
        a->v6 = l->v6;
        net_local(a->id, &lip, &lport);
        put_address(l, (uint8_t *)p->buf + p->len, p->local_room, lip, lport);
        put_address(l, (uint8_t *)p->buf + p->len + p->local_room, p->remote_room, ip, port);
    }
    return p->len ? net_recv(a->id, p->buf, p->len) : 0;
}

void w32_winsock_poll(void)
{
    net_poll();
    if (w32)
        w32->net_seen = net_activity();
    for (int i = 0; i < MAX_PENDING; i++) {
        struct pending *p = &pending[i];
        if (!p->used)
            continue;
        struct wsock *w = sock_of(p->s);
        long n = p->accept ? accept_now(p) : w ? recv_now(w, p->buf, p->len, p->from, p->fromlen) : E_BADF;
        if (n == E_AGAIN)
            continue;
        p->used = false;
        complete(p->s, p->ov, n > 0 ? (DWORD)n : 0, n >= 0 ? 0 : STATUS_CONNECTION_RESET);
    }
    afd_poll_all();
}

#ifdef __x86_64__
#include "win64.h"

/* mio and tokio wait for sockets the way wepoll does: a handle to \Device\Afd joined to a completion port, one
   IOCTL_AFD_POLL per socket that completes on that port when one of the asked events happens. AFD_POLL_INFO on x64:
   timeout (8), number of handles (4), exclusive (4), then {socket (8), events (4), status (4)} per handle. */
#define MAX_AFD 64
#define AFD_HANDLES 4
enum {
    AFD_POLL_RECEIVE = 0x1,
    AFD_POLL_SEND = 0x4,
    AFD_POLL_DISCONNECT = 0x8,
    AFD_POLL_ABORT = 0x10,
    AFD_POLL_ACCEPT = 0x80,
    AFD_POLL_CONNECT_FAIL = 0x100,
};

struct afd_poll {
    bool used;
    HANDLE afd;
    uint64_t iosb, context, out;
    uint32_t out_len, count;
    uint64_t socket[AFD_HANDLES];
    uint32_t events[AFD_HANDLES];
};

static W32_STATE struct afd_poll afd_polls[MAX_AFD];

HANDLE w32_afd_open(void)
{
    return w32_handle_new(WH_AFD);
}

static uint32_t afd_events(uint64_t s)
{
    if (s < SOCKET_BASE || s >= SOCKET_BASE + NET_MAX_SOCKETS || !socks[s - SOCKET_BASE].used)
        return AFD_POLL_ABORT;
    int id = socks[s - SOCKET_BASE].id, err = net_error(id);
    uint32_t ev = 0;
    if (net_readable(id))
        ev |= AFD_POLL_RECEIVE | AFD_POLL_ACCEPT;
    if (write_ready(id))
        ev |= AFD_POLL_SEND;
    if (err == E_CONNREFUSED || err == E_TIMEDOUT || err == E_UNREACH)
        ev |= AFD_POLL_CONNECT_FAIL;
    else if (err)
        ev |= AFD_POLL_ABORT | AFD_POLL_DISCONNECT;
    return ev;
}

static void afd_finish(struct afd_poll *p, uint32_t status, uint32_t bytes)
{
    p->used = false;
    if (p->iosb) {
        uint64_t v[2] = {status, bytes};
        memcpy(w64_ptr(p->iosb), v, 16);
    }
    struct w32_object *o = w32_handle_get(p->afd);
    if (o && o->type == WH_AFD && o->io_port)
        w32_iocp_post(o->io_port, bytes, o->io_key, p->context);
}

static bool afd_check(struct afd_poll *p)
{
    uint8_t out[16 + 16 * AFD_HANDLES];
    uint32_t n = 0;
    memset(out, 0, sizeof(out));
    for (uint32_t i = 0; i < p->count; i++) {
        uint32_t ev = afd_events(p->socket[i]) & (p->events[i] | AFD_POLL_ABORT | AFD_POLL_CONNECT_FAIL);
        if (!ev)
            continue;
        memcpy(out + 16 + 16 * n, &p->socket[i], 8);
        memcpy(out + 24 + 16 * n, &ev, 4);
        n++;
    }
    if (!n)
        return false;
    memcpy(out + 8, &n, 4);
    uint32_t size = MIN(16 + 16 * n, p->out_len);
    if (p->out)
        memcpy(w64_ptr(p->out), out, size);
    afd_finish(p, 0, size);
    return true;
}

static void afd_poll_all(void)
{
    for (int i = 0; i < MAX_AFD; i++)
        if (afd_polls[i].used) {
            struct w32_object *o = w32_handle_get(afd_polls[i].afd);
            if (!o || o->type != WH_AFD)
                afd_polls[i].used = false;
            else
                afd_check(&afd_polls[i]);
        }
}

uint32_t w32_afd_poll(HANDLE afd, uint64_t iosb, uint64_t context, uint64_t in, uint32_t in_len, uint64_t out,
                      uint32_t out_len)
{
    if (!in || in_len < 32)
        return 0xc000000du; /* STATUS_INVALID_PARAMETER */
    struct afd_poll *p = NULL;
    for (int i = 0; i < MAX_AFD && !p; i++)
        if (!afd_polls[i].used)
            p = &afd_polls[i];
    if (!p)
        return 0xc000009au; /* STATUS_INSUFFICIENT_RESOURCES */
    const uint8_t *info = w64_ptr(in);
    uint32_t count;
    memcpy(&count, info + 8, 4);
    count = MIN(MIN(count, (in_len - 16) / 16), (uint32_t)AFD_HANDLES);
    *p = (struct afd_poll){true, afd, iosb, context, out, out_len, count, {0}, {0}};
    for (uint32_t i = 0; i < count; i++) {
        memcpy(&p->socket[i], info + 16 + 16 * i, 8);
        memcpy(&p->events[i], info + 24 + 16 * i, 4);
    }
    if (iosb) {
        uint64_t v[2] = {STATUS_PENDING, 0};
        memcpy(w64_ptr(iosb), v, 16);
    }
    net_poll();
    afd_check(p);
    return STATUS_PENDING;
}

bool w32_afd_cancel(HANDLE afd, uint64_t iosb)
{
    bool found = false;
    for (int i = 0; i < MAX_AFD; i++)
        if (afd_polls[i].used && afd_polls[i].afd == afd && (!iosb || afd_polls[i].iosb == iosb)) {
            afd_finish(&afd_polls[i], STATUS_CANCELLED, 0);
            found = true;
        }
    return found;
}
#else
static void afd_poll_all(void)
{
}
#endif

bool w32_winsock_cancel(UINT s, uint32_t *ov)
{
    bool found = false;
    for (int i = 0; i < MAX_PENDING; i++) {
        struct pending *p = &pending[i];
        if (p->used && p->s == s && (!ov || p->ov == ov)) {
            p->used = false;
            complete(p->s, p->ov, 0, STATUS_CANCELLED);
            found = true;
        }
    }
    return found;
}

bool w32_socket_associate(uintptr_t s, HANDLE port, uint64_t key)
{
    if (s < SOCKET_BASE || s >= SOCKET_BASE + NET_MAX_SOCKETS || !socks[s - SOCKET_BASE].used)
        return false;
    socks[s - SOCKET_BASE].port = port;
    socks[s - SOCKET_BASE].key = key;
    return true;
}

static int WINAPI WSASend(UINT s, struct wsabuf *bufs, DWORD count, DWORD *sent, DWORD flags, void *ov, void *cb)
{
    UNUSED(cb);
    DWORD total = 0;
    struct wsock *w = ov ? sock_of(s) : NULL;
    bool nonblocking = w && w->nonblocking;
    if (w)
        w->nonblocking = false;
    for (DWORD i = 0; i < count; i++) {
        int n = send(s, bufs[i].buf, (int)bufs[i].len, (int)flags);
        if (n < 0) {
            if (w)
                w->nonblocking = nonblocking;
            return SOCKET_ERROR;
        }
        total += (DWORD)n;
    }
    if (w)
        w->nonblocking = nonblocking;
    if (sent)
        *sent = total;
    if (ov)
        complete(s, ov, total, 0);
    return 0;
}

static int WINAPI WSARecv(UINT s, struct wsabuf *bufs, DWORD count, DWORD *got, DWORD *flags, void *ov, void *cb)
{
    UNUSED(cb);
    UNUSED(flags);
    if (!count)
        return 0;
    if (ov) {
        struct wsock *w = sock_of(s);
        return w ? overlapped_recv(s, w, bufs[0].buf, bufs[0].len, got, ov, NULL, NULL) : SOCKET_ERROR;
    }
    int n = recv(s, bufs[0].buf, (int)bufs[0].len, 0);
    if (n < 0)
        return SOCKET_ERROR;
    if (got)
        *got = (DWORD)n;
    return 0;
}

static int WINAPI WSAUnsupported3(UINT s, uint32_t a, uint32_t b)
{
    UNUSED(s);
    UNUSED(a);
    UNUSED(b);
    w32_set_error(WSAEOPNOTSUPP);
    return SOCKET_ERROR;
}

/* no window-message name lookups: the request handle 0 means it failed */
static HANDLE WINAPI WSAAsyncGetHostByName(HANDLE wnd, UINT msg, const char *name, char *buf, int size)
{
    UNUSED(wnd);
    UNUSED(msg);
    UNUSED(name);
    UNUSED(buf);
    UNUSED(size);
    w32_set_error(WSAEOPNOTSUPP);
    return 0;
}

static HANDLE WINAPI WSAAsyncGetHostByAddr(HANDLE wnd, UINT msg, const char *addr, int len, int type, char *buf, int size)
{
    UNUSED(type);
    UNUSED(len);
    return WSAAsyncGetHostByName(wnd, msg, addr, buf, size);
}

static int WINAPI WSACancelAsyncRequest(HANDLE request)
{
    UNUSED(request);
    w32_set_error(WSAEINVAL);
    return SOCKET_ERROR;
}

static int WINAPI WSAUnsupported4(UINT s, uint32_t a, uint32_t b, uint32_t c)
{
    UNUSED(c);
    return WSAUnsupported3(s, a, b);
}

static BOOL WINAPI ext_unsupported8(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f, uint32_t g,
                                    uint32_t h)
{
    UNUSED(a);
    UNUSED(b);
    UNUSED(c);
    UNUSED(d);
    UNUSED(e);
    UNUSED(f);
    UNUSED(g);
    UNUSED(h);
    w32_set_error(WSAEOPNOTSUPP);
    return FALSE;
}

static BOOL WINAPI ext_unsupported7(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f, uint32_t g)
{
    return ext_unsupported8(a, b, c, d, e, f, g, 0);
}

static BOOL WINAPI ConnectEx(UINT s, const struct sockaddr_in *name, int len, const char *buf, DWORD buflen,
                             DWORD *sent, uint32_t *ov)
{
    struct wsock *w = sock_of(s);
    if (!w)
        return FALSE;
    bool nb = w->nonblocking;
    w->nonblocking = false;
    int r = connect(s, name, len);
    w->nonblocking = nb;
    if (r)
        return FALSE;
    DWORD n = 0;
    if (buf && buflen) {
        int k = send(s, buf, (int)buflen, 0);
        if (k > 0)
            n = (DWORD)k;
    }
    if (sent)
        *sent = n;
    if (ov)
        complete(s, ov, n, 0);
    return TRUE;
}

static BOOL WINAPI ext_unsupported4(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    return ext_unsupported8(a, b, c, d, 0, 0, 0, 0);
}

static BOOL WINAPI AcceptEx(uint32_t listener, uint32_t sock, void *buf, DWORD data, DWORD local, DWORD remote,
                            DWORD *received, void *overlapped);
static void WINAPI GetAcceptExSockaddrs(uint8_t *buf, DWORD data, DWORD local, DWORD remote, void **local_addr,
                                        int *local_len, void **remote_addr, int *remote_len);

static int WINAPI WSAIoctl(UINT s, DWORD code, const void *in, DWORD in_len, void *out, DWORD out_len, DWORD *bytes,
                           void *ov, void *cb)
{
    UNUSED(ov);
    UNUSED(cb);
    if (code == 0xc8000006u && in && in_len >= 16 && out && out_len >= 4) {
        /* the first four bytes of WSAID_ACCEPTEX, WSAID_GETACCEPTEXSOCKADDRS and WSAID_CONNECTEX */
        static const uint8_t accept_ex[4] = {0xf1, 0x7d, 0x36, 0xb5}, sockaddrs[4] = {0xf2, 0x7d, 0x36, 0xb5},
                             connect_ex[4] = {0xb9, 0x07, 0xa2, 0x25};
        void *fn = !memcmp(in, accept_ex, 4)    ? (void *)AcceptEx
                   : !memcmp(in, sockaddrs, 4)  ? (void *)GetAcceptExSockaddrs
                   : !memcmp(in, connect_ex, 4) ? (void *)ConnectEx
                                                : (void *)ext_unsupported4;
        const uint8_t *g = in;
        if (g[0] == 0x16 && g[1] == 0x96)
            fn = (void *)ext_unsupported4;
        if (g[0] == 0xe3 && g[1] == 0x7f)
            fn = (void *)ext_unsupported7;
        memcpy(out, &fn, 4);
        if (bytes)
            *bytes = 4;
        return 0;
    }
    switch (code) {
    case 0x98000004u: /* SIO_KEEPALIVE_VALS: the stack keeps its own timers */
    case 0x9800000cu: /* SIO_UDP_CONNRESET */
    case 0x98000010u: /* SIO_LOOPBACK_FAST_PATH */
    case 0x9800000fu: /* SIO_UDP_NETRESET */
        if (bytes)
            *bytes = 0;
        return 0;
    case 0x48000022u: /* SIO_BASE_HANDLE and the LSP variants */
    case 0x48000023u:
    case 0x48000024u:
        if (!out || out_len < 4)
            break;
        memcpy(out, &s, 4);
        if (bytes)
            *bytes = 4;
        return 0;
    case 0x4004747fu: { /* SIO_GET_INTERFACE_LIST: INTERFACE_INFO for loopback and every configured interface */
        uint32_t ips[9] = {net_ip(127, 0, 0, 1)}, masks[9] = {net_ip(255, 0, 0, 0)};
        int n = 1;
        for (int i = 0; i < net_interface_count() && n < 9; i++)
            if (net_interface_addr(i, &ips[n], &masks[n]))
                n++;
        if (!out || out_len < (DWORD)n * 76) {
            w32_set_error(WSAEFAULT);
            return SOCKET_ERROR;
        }
        memset(out, 0, (size_t)n * 76);
        for (int i = 0; i < n; i++) {
            uint8_t *e = (uint8_t *)out + i * 76;
            uint32_t flags = i ? 1 | 2 | 0x10 : 1 | 4 | 0x10, addr[3] = {ips[i], ips[i] | ~masks[i], masks[i]};
            memcpy(e, &flags, 4);
            for (int k = 0; k < 3; k++) {
                uint8_t *sa = e + 4 + k * 24;
                uint32_t be = __builtin_bswap32(addr[k]);
                sa[0] = 2;
                memcpy(sa + 4, &be, 4);
            }
        }
        if (bytes)
            *bytes = (DWORD)n * 76;
        return 0;
    }
    case 0x8004667eu: /* FIONBIO, FIONREAD */
    case 0x4004667fu: {
        ULONG arg = 0;
        if (in && in_len >= 4)
            memcpy(&arg, in, 4);
        if (ioctlsocket(s, (LONG)code, &arg) == SOCKET_ERROR)
            return SOCKET_ERROR;
        if (out && out_len >= 4)
            memcpy(out, &arg, 4);
        if (bytes)
            *bytes = out ? 4 : 0;
        return 0;
    }
    }
    if (w32_logging_errors())
        klog("win32: WSAIoctl %08x is not supported", (unsigned)code);
    w32_set_error(WSAEOPNOTSUPP);
    return SOCKET_ERROR;
}

static int WINAPI WSASendTo(UINT s, struct wsabuf *bufs, DWORD count, DWORD *sent, DWORD flags,
                            const struct sockaddr_in *to, int tolen, void *ov, void *cb)
{
    UNUSED(cb);
    DWORD total = 0;
    for (DWORD i = 0; i < count; i++) {
        int n = sendto(s, bufs[i].buf, (int)bufs[i].len, (int)flags, to, tolen);
        if (n < 0)
            return SOCKET_ERROR;
        total += (DWORD)n;
    }
    if (sent)
        *sent = total;
    if (ov)
        complete(s, ov, total, 0);
    return 0;
}

static int WINAPI WSARecvFrom(UINT s, struct wsabuf *bufs, DWORD count, DWORD *got, DWORD *flags,
                              struct sockaddr_in *from, int *fromlen, void *ov, void *cb)
{
    UNUSED(cb);
    UNUSED(flags);
    if (!count)
        return 0;
    if (ov) {
        struct wsock *w = sock_of(s);
        return w ? overlapped_recv(s, w, bufs[0].buf, bufs[0].len, got, ov, from, fromlen) : SOCKET_ERROR;
    }
    int n = recvfrom(s, bufs[0].buf, (int)bufs[0].len, 0, from, fromlen);
    if (n < 0)
        return SOCKET_ERROR;
    if (got)
        *got = (DWORD)n;
    return 0;
}

static int WINAPI WSAConnect(UINT s, const struct sockaddr_in *addr, int len, void *a, void *b, void *c, void *d)
{
    UNUSED(a);
    UNUSED(b);
    UNUSED(c);
    UNUSED(d);
    return connect(s, addr, len);
}

static int address_text(const struct sockaddr_in *sa, int len, char *out)
{
    if (!sa || len < 8) {
        w32_set_error(WSAEFAULT);
        return -1;
    }
    char host[64];
    uint16_t port;
    if (sa->family == AF_INET6 && len >= 24) {
        host[0] = '[';
        net_format_ip6((const uint8_t *)sa + 8, host + 1, sizeof(host) - 3);
        port = net_htons(sa->port);
        size_t n = strlen(host);
        if (port) {
            host[n++] = ']';
            host[n] = 0;
        } else {
            memmove(host, host + 1, n);
        }
    } else if (sa->family == AF_INET) {
        inet_ntop(AF_INET, &sa->addr, host, sizeof(host));
        port = net_htons(sa->port);
    } else {
        w32_set_error(WSAEINVAL);
        return -1;
    }
    if (port)
        ksnprintf(out, 80, "%s:%u", host, port);
    else
        str_copy(out, host, 80);
    return (int)strlen(out) + 1;
}

static int WINAPI WSAAddressToStringA(const struct sockaddr_in *sa, DWORD len, void *info, char *out, DWORD *cap)
{
    UNUSED(info);
    char buf[80];
    int n = address_text(sa, (int)len, buf);
    if (n < 0)
        return SOCKET_ERROR;
    if (!cap || *cap < (DWORD)n || !out) {
        if (cap)
            *cap = (DWORD)n;
        w32_set_error(WSAEFAULT);
        return SOCKET_ERROR;
    }
    memcpy(out, buf, (size_t)n);
    *cap = (DWORD)n;
    return 0;
}

static int WINAPI WSAAddressToStringW(const struct sockaddr_in *sa, DWORD len, void *info, WCHAR *out, DWORD *cap)
{
    UNUSED(info);
    char buf[80];
    int n = address_text(sa, (int)len, buf);
    if (n < 0)
        return SOCKET_ERROR;
    if (!cap || *cap < (DWORD)n || !out) {
        if (cap)
            *cap = (DWORD)n;
        w32_set_error(WSAEFAULT);
        return SOCKET_ERROR;
    }
    for (int i = 0; i < n; i++)
        out[i] = (uint8_t)buf[i];
    *cap = (DWORD)n;
    return 0;
}

static int WINAPI WSAStringToAddressW(const WCHAR *text, int family, void *info, struct sockaddr_in *addr, int *len)
{
    UNUSED(info);
    char buf[64];
    size_t n = 0;
    while (text && text[n] && n < sizeof(buf) - 1) {
        buf[n] = (char)text[n];
        n++;
    }
    buf[n] = 0;
    uint16_t port = 0;
    char *colon = strchr(buf, ':');
    if (colon) {
        *colon = 0;
        port = (uint16_t)str_to_long(colon + 1, NULL, 10);
    }
    struct sockaddr_in a = {0};
    if (family != 2 || !len || *len < (int)sizeof(a) || inet_pton(2, buf, &a.addr) != 1) {
        w32_set_error(WSAEINVAL);
        return SOCKET_ERROR;
    }
    a.family = 2;
    a.port = net_htons(port);
    *addr = a;
    *len = sizeof(a);
    return 0;
}

static int WINAPI getnameinfo(const struct sockaddr_in *sa, int salen, char *host, DWORD hostlen, char *serv,
                              DWORD servlen, int flags)
{
    UNUSED(salen);
    UNUSED(flags);
    if (sa && sa->family == AF_INET6) {
        if (host && hostlen)
            inet_ntop(AF_INET6, (const uint8_t *)sa + 8, host, hostlen);
        if (serv && servlen)
            ksnprintf(serv, servlen, "%u", (unsigned)net_htons(sa->port));
        return 0;
    }
    if (!sa || sa->family != 2)
        return WSAEAFNOSUPPORT;
    if (host && hostlen && !inet_ntop(2, &sa->addr, host, hostlen))
        return WSAEINVAL;
    if (serv && servlen)
        ksnprintf(serv, servlen, "%u", (unsigned)net_htons(sa->port));
    return 0;
}

static int WINAPI GetNameInfoW(const struct sockaddr_in *sa, int salen, WCHAR *host, DWORD hostlen, WCHAR *serv,
                               DWORD servlen, int flags)
{
    char h[64], sv[16];
    int r = getnameinfo(sa, salen, host ? h : NULL, sizeof(h), serv ? sv : NULL, sizeof(sv), flags);
    if (r)
        return r;
    for (DWORD i = 0; host && i < hostlen; i++)
        if (!(host[i] = (WCHAR)(uint8_t)h[i]))
            break;
    for (DWORD i = 0; serv && i < servlen; i++)
        if (!(serv[i] = (WCHAR)(uint8_t)sv[i]))
            break;
    return 0;
}

struct protoent {
    char *name;
    char **aliases;
    int16_t proto;
};

static W32_STATE struct protoent proto_entry;
static W32_STATE char proto_name[8];

static struct protoent *protocol(const char *name, int number)
{
    static const struct {
        const char *name;
        int number;
    } table[] = {{"ip", 0}, {"icmp", 1}, {"tcp", 6}, {"udp", 17}};
    for (size_t i = 0; i < ARRAY_SIZE(table); i++)
        if ((name && !str_casecmp(name, table[i].name)) || (!name && number == table[i].number)) {
            str_copy(proto_name, table[i].name, sizeof(proto_name));
            proto_entry = (struct protoent){proto_name, serv_aliases, (int16_t)table[i].number};
            return &proto_entry;
        }
    w32_set_error(11001);
    return NULL;
}

static struct protoent *WINAPI getprotobyname(const char *name)
{
    return protocol(name, -1);
}

static struct protoent *WINAPI getprotobynumber(int number)
{
    return protocol(NULL, number);
}

static struct servent *WINAPI getservbyport(int port, const char *proto)
{
    UNUSED(port);
    UNUSED(proto);
    w32_set_error(11004);
    return NULL;
}

static int WINAPI WSADuplicateSocketW(UINT s, DWORD pid, void *info)
{
    UNUSED(pid);
    UNUSED(info);
    return WSAUnsupported3(s, 0, 0);
}

void w32_winsock_cleanup(void)
{
    for (int i = 0; i < NET_MAX_SOCKETS; i++)
        if (socks[i].used) {
            net_close(socks[i].id);
            socks[i].used = false;
        }
    started = 0;
}

static void winsock_attach(void)
{
    memset(socks, 0, sizeof(socks));
    started = 0;
}

struct addrinfo_ex_w {
    int flags, family, socktype, protocol;
    SIZE_T addrlen;
    WCHAR *canonname;
    struct sockaddr_in *addr;
    void *blob;
    SIZE_T bloblen;
    void *provider;
    struct addrinfo_ex_w *next;
};

static void WINAPI FreeAddrInfoExW(struct addrinfo_ex_w *a)
{
    while (a) {
        struct addrinfo_ex_w *next = a->next;
        w32_free(a->addr);
        w32_free(a->canonname);
        w32_free(a);
        a = next;
    }
}

static int WINAPI GetAddrInfoExW(const WCHAR *node, const WCHAR *service, DWORD ns, void *nsid,
                                 const struct addrinfo_ex_w *hints, struct addrinfo_ex_w **out, void *timeout,
                                 void *overlapped, void *completion, HANDLE *cancel)
{
    UNUSED(ns);
    UNUSED(nsid);
    UNUSED(timeout);
    UNUSED(completion);
    if (cancel)
        *cancel = NULL;
    *out = NULL;
    if (overlapped) {
        WSASetLastError(10045);
        return 10045;
    }
    struct addrinfo_w h = {0}, *list = NULL;
    if (hints) {
        h.flags = hints->flags;
        h.family = hints->family;
        h.socktype = hints->socktype;
        h.protocol = hints->protocol;
    }
    int r = GetAddrInfoW(node, service, hints ? &h : NULL, &list);
    if (r)
        return r;
    struct addrinfo_ex_w **tail = out;
    for (struct addrinfo_w *a = list; a; a = a->next) {
        struct addrinfo_ex_w *e = w32_zalloc(sizeof(*e));
        void *addr = e ? w32_alloc(a->addrlen) : NULL;
        if (!addr) {
            w32_free(e);
            FreeAddrInfoExW(*out);
            FreeAddrInfoW(list);
            *out = NULL;
            return 8;
        }
        memcpy(addr, a->addr, a->addrlen);
        *e = (struct addrinfo_ex_w){a->flags, a->family, a->socktype, a->protocol, a->addrlen, NULL, addr,
                                    NULL, 0, NULL, NULL};
        if (a->canonname) {
            size_t n = w32_wcslen(a->canonname) + 1;
            if ((e->canonname = w32_alloc(n * sizeof(WCHAR))))
                memcpy(e->canonname, a->canonname, n * sizeof(WCHAR));
        }
        *tail = e;
        tail = &e->next;
    }
    FreeAddrInfoW(list);
    return 0;
}

static int WINAPI WSALookupServiceBeginW(void *restrictions, DWORD flags, HANDLE *lookup)
{
    UNUSED(restrictions);
    UNUSED(flags);
    *lookup = (HANDLE)(uintptr_t)0x00050005u;
    return 0;
}

static int WINAPI WSALookupServiceNextW(HANDLE lookup, DWORD flags, DWORD *len, void *results)
{
    UNUSED(lookup);
    UNUSED(flags);
    UNUSED(len);
    UNUSED(results);
    WSASetLastError(10110);
    return -1;
}

static int WINAPI no_service_entries(DWORD *len, void *buf)
{
    UNUSED(buf);
    if (len)
        *len = 0;
    return 0;
}

static int WINAPI WSAEnumProtocolsW(int *protocols, void *buf, DWORD *len)
{
    UNUSED(protocols);
    return no_service_entries(len, buf);
}

static int WINAPI WSCEnumProtocols(int *protocols, void *buf, DWORD *len, int *error)
{
    UNUSED(error);
    return WSAEnumProtocolsW(protocols, buf, len);
}

static int WINAPI WSCGetProviderPath(const void *guid, WCHAR *path, int *len, int *error)
{
    UNUSED(guid);
    UNUSED(path);
    UNUSED(len);
    *error = 10022;
    return -1;
}

static int WINAPI socket_error_set3(uint32_t a, uint32_t b, uint32_t c)
{
    UNUSED(a);
    UNUSED(b);
    UNUSED(c);
    WSASetLastError(10045);
    return -1;
}

static BOOL WINAPI WSAGetOverlappedResult(uint32_t s, void *overlapped, DWORD *transferred, BOOL wait, DWORD *flags)
{
    UNUSED(s);
    UNUSED(overlapped);
    UNUSED(wait);
    if (transferred)
        *transferred = 0;
    if (flags)
        *flags = 0;
    WSASetLastError(996);
    return FALSE;
}

static BOOL WINAPI AcceptEx(uint32_t listener, uint32_t sock, void *buf, DWORD data, DWORD local, DWORD remote,
                            DWORD *received, void *overlapped)
{
    if (!sock_of(listener) || !sock_of(sock))
        return FALSE;
    if (!buf || !overlapped || listener == sock) {
        w32_set_error(WSAEINVAL);
        return FALSE;
    }
    struct pending now = {.used = true, .s = listener, .buf = buf, .len = data, .ov = overlapped, .accept = sock,
                          .local_room = local, .remote_room = remote};
    net_poll();
    long n = accept_now(&now);
    if (n >= 0) {
        if (received)
            *received = (DWORD)n;
        complete(listener, overlapped, (DWORD)n, 0);
        return TRUE;
    }
    if (n != E_AGAIN) {
        fail((int)n);
        return FALSE;
    }
    for (int i = 0; i < MAX_PENDING; i++)
        if (!pending[i].used) {
            pending[i] = now;
            w32->net_watch = true;
            w32_ov_set(overlapped, STATUS_PENDING, 0);
            w32_set_error(WSA_IO_PENDING);
            return FALSE;
        }
    fail(E_NOMEM);
    return FALSE;
}

/* sending a file in one call is not there yet; programs fall back to send() */

static BOOL WINAPI TransmitFile(uint32_t sock, HANDLE file, DWORD bytes, DWORD per_send, void *overlapped,
                                void *buffers, DWORD flags)
{
    UNUSED(sock);
    UNUSED(file);
    UNUSED(bytes);
    UNUSED(per_send);
    UNUSED(overlapped);
    UNUSED(buffers);
    UNUSED(flags);
    w32_set_error(WSAEOPNOTSUPP);
    return FALSE;
}

/* the AcceptEx buffer: received data, then each address as its length and the sockaddr */
static void WINAPI GetAcceptExSockaddrs(uint8_t *buf, DWORD data, DWORD local, DWORD remote, void **local_addr,
                                        int *local_len, void **remote_addr, int *remote_len)
{
    UNUSED(remote);
    uint8_t *p = buf + data;
    memcpy(local_len, p, 4);
    *local_addr = p + 4;
    p += local;
    memcpy(remote_len, p, 4);
    *remote_addr = p + 4;
}

static const struct w32_export winsock_exports[] = {
    W32_FN(GetAddrInfoExW), W32_FN(FreeAddrInfoExW), W32_AS("GetAddrInfoExCancel", w32_one1),
    W32_FN(WSALookupServiceBeginW), W32_FN(WSALookupServiceNextW), W32_AS("WSALookupServiceEnd", w32_zero1),
    W32_AS("WSASetServiceW", socket_error_set3), W32_AS("WSAEnumNameSpaceProvidersW", no_service_entries),
    W32_FN(WSAEnumProtocolsW), W32_FN(WSCEnumProtocols), W32_FN(WSCGetProviderPath), W32_FN(WSAGetOverlappedResult),
    W32_AS("WSCSetApplicationCategory", w32_zero7), W32_FN(WSAStartup),     W32_FN(WSACleanup),       W32_FN(WSAGetLastError), W32_FN(WSASetLastError),
    W32_FN(socket),         W32_FN(WSASocketA),       W32_AS("WSASocketW", WSASocketA), W32_FN(closesocket),
    W32_FN(bind),           W32_FN(listen),           W32_FN(accept),          W32_FN(connect),
    W32_FN(send),           W32_FN(recv),             W32_FN(sendto),          W32_FN(recvfrom),
    W32_FN(shutdown),       W32_FN(ioctlsocket),      W32_FN(setsockopt),      W32_FN(getsockopt),
    W32_FN(getsockname),    W32_FN(getpeername),      W32_FN(select),          W32_FN(__WSAFDIsSet),
    W32_FN(WSAPoll),        W32_AS("htonl", ws_htonl), W32_AS("ntohl", ws_htonl), W32_AS("htons", ws_htons),
    W32_AS("ntohs", ws_htons), W32_FN(inet_addr),     W32_FN(inet_ntoa),       W32_FN(inet_pton),
    W32_FN(inet_ntop),      W32_FN(gethostname),      W32_FN(GetHostNameW), W32_FN(gethostbyname),   W32_FN(gethostbyaddr),
    W32_FN(getaddrinfo),    W32_FN(freeaddrinfo),     W32_FN(GetAddrInfoW),    W32_FN(FreeAddrInfoW),
    W32_FN(getservbyname),  W32_FN(WSASend),          W32_FN(WSARecv),
    W32_FN(WSACreateEvent),
    W32_FN(WSASetEvent),
    W32_FN(WSAResetEvent),
    W32_FN(WSACloseEvent),
    W32_FN(WSAEnumNetworkEvents),
    W32_FN(WSAWaitForMultipleEvents),
    W32_AS("WSAAsyncSelect", WSAUnsupported4), W32_FN(WSAAsyncGetHostByName), W32_FN(WSAAsyncGetHostByAddr),
    W32_FN(WSACancelAsyncRequest),        W32_FN(WSAEventSelect),
    W32_FN(WSAIoctl),       W32_FN(WSASendTo),        W32_FN(WSARecvFrom),     W32_FN(WSAConnect),
    W32_FN(WSAStringToAddressW), W32_FN(WSAAddressToStringA), W32_FN(WSAAddressToStringW), W32_FN(getnameinfo), W32_FN(GetNameInfoW),    W32_FN(getprotobyname),
    W32_FN(getprotobynumber), W32_FN(getservbyport),  W32_FN(WSADuplicateSocketW),
    W32_FN(AcceptEx),       W32_FN(GetAcceptExSockaddrs),
};

static const char *const winsock_ordinals[] = {
    [1] = "accept",          [2] = "bind",           [3] = "closesocket",    [4] = "connect",
    [5] = "getpeername",     [6] = "getsockname",    [7] = "getsockopt",     [8] = "htonl",
    [9] = "htons",           [10] = "ioctlsocket",   [11] = "inet_addr",     [12] = "inet_ntoa",
    [13] = "listen",         [14] = "ntohl",         [15] = "ntohs",         [16] = "recv",
    [17] = "recvfrom",       [18] = "select",        [19] = "send",          [20] = "sendto",
    [21] = "setsockopt",     [22] = "shutdown",      [23] = "socket",        [51] = "gethostbyaddr",
    [52] = "gethostbyname",  [53] = "getprotobyname", [54] = "getprotobynumber", [55] = "getservbyname",
    [56] = "getservbyport", [57] = "gethostname",   [101] = "WSAAsyncSelect", [102] = "WSAAsyncGetHostByAddr", [103] = "WSAAsyncGetHostByName", [108] = "WSACancelAsyncRequest", [111] = "WSAGetLastError",
    [112] = "WSASetLastError", [115] = "WSAStartup", [116] = "WSACleanup",   [151] = "__WSAFDIsSet",
    [1141] = "AcceptEx", [1142] = "GetAcceptExSockaddrs",
};

W32_EXPORTS(winsock_module, "ws2_32.dll", winsock_exports, .attach = winsock_attach, .ordinals = winsock_ordinals,
            .ordinal_count = ARRAY_SIZE(winsock_ordinals));
/* Winsock 1 numbers inet_addr, inet_ntoa and ioctlsocket 10, 11, 12 */
static const char *const wsock32_ordinals[] = {
    [1] = "accept",          [2] = "bind",           [3] = "closesocket",    [4] = "connect",
    [5] = "getpeername",     [6] = "getsockname",    [7] = "getsockopt",     [8] = "htonl",
    [9] = "htons",           [10] = "inet_addr",     [11] = "inet_ntoa",     [12] = "ioctlsocket",
    [13] = "listen",         [14] = "ntohl",         [15] = "ntohs",         [16] = "recv",
    [17] = "recvfrom",       [18] = "select",        [19] = "send",          [20] = "sendto",
    [21] = "setsockopt",     [22] = "shutdown",      [23] = "socket",        [51] = "gethostbyaddr",
    [52] = "gethostbyname",  [53] = "getprotobyname", [54] = "getprotobynumber", [55] = "getservbyname",
    [56] = "getservbyport", [57] = "gethostname",   [101] = "WSAAsyncSelect", [102] = "WSAAsyncGetHostByAddr", [103] = "WSAAsyncGetHostByName", [108] = "WSACancelAsyncRequest", [111] = "WSAGetLastError",
    [112] = "WSASetLastError", [115] = "WSAStartup", [116] = "WSACleanup",   [151] = "__WSAFDIsSet",
    [1141] = "AcceptEx", [1142] = "GetAcceptExSockaddrs",
};

W32_EXPORTS(wsock32_module, "wsock32.dll", winsock_exports, .attach = winsock_attach, .ordinals = wsock32_ordinals,
            .ordinal_count = ARRAY_SIZE(wsock32_ordinals));

static const struct w32_export mswsock_exports[] = {
    W32_FN(AcceptEx),
    W32_FN(TransmitFile),
    W32_FN(GetAcceptExSockaddrs),
};

W32_EXPORTS(mswsock_module, "mswsock.dll", mswsock_exports);
