/* iphlpapi's view of the network: GetAdaptersInfo, GetAdaptersAddresses and GetNetworkParams describe the
   machine's interfaces (address, mask, gateway, DNS server, hardware address) in the 32-bit or the 64-bit
   layout of the calling program. Every structure and the strings and socket addresses they point to go in the
   caller's buffer. */

#include <synth/fmt.h>
#include <synth/net.h>
#include <synth/string.h>

#include "win32.h"

#if defined(SYNTH_X32) || defined(SYNTH_W32SIG) /* the 32-bit kernel keeps the stubs in sysdlls.c */

#include <synth/x32k_net.h>

enum { ERROR_BUFFER_OVERFLOW_ = 111, ERROR_NO_DATA_ = 232, ERROR_INVALID_PARAMETER_ = 87 };

static int interfaces(struct x32k_net_info *list, int max)
{
    int n = 0;
    for (int i = 0; n < max && x32k_net_info(i, &list[n]); i++)
        n++;
    return n;
}

static void put_ptr(uint8_t *p, const void *v)
{
    uint64_t x = (uintptr_t)v;
    memcpy(p, &x, w32->win64 ? 8 : 4);
}

static void put32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, 4);
}

static void ip_text(uint32_t ip, char *out)
{
    net_format_ip(ip, out, 16);
}

/* IP_ADDR_STRING: next, address and mask as text, context */
static void addr_string(uint8_t *p, uint32_t ip, uint32_t mask)
{
    ip_text(ip, (char *)p + (w32->win64 ? 8 : 4));
    ip_text(mask, (char *)p + (w32->win64 ? 24 : 20));
}

static void adapter_guid(int index, char *out, size_t cap)
{
    ksnprintf(out, cap, "{5A1E0000-0000-4000-8000-0000000000%02X}", index + 1);
}

static DWORD WINAPI GetAdaptersInfo(uint8_t *buf, ULONG *size)
{
    struct x32k_net_info nets[4];
    int n = interfaces(nets, 4);
    bool x64 = w32->win64;
    uint32_t one = x64 ? 704 : 648, need = one * (uint32_t)n;
    if (!size)
        return ERROR_INVALID_PARAMETER_;
    if (!n)
        return ERROR_NO_DATA_;
    if (!buf || *size < need) {
        *size = need;
        return ERROR_BUFFER_OVERFLOW_;
    }
    memset(buf, 0, need);
    for (int i = 0; i < n; i++) {
        uint8_t *a = buf + one * (uint32_t)i;
        int at = x64 ? 8 : 4; /* after Next */
        put_ptr(a, i + 1 < n ? a + one : NULL);
        put32(a + at, (uint32_t)i + 1);
        adapter_guid(i, (char *)a + at + 4, 260);
        str_copy((char *)a + at + 264,
                 nets[i].desc[0]    ? nets[i].desc
                 : nets[i].wireless ? "SynthOS Wi-Fi adapter"
                                    : "SynthOS Ethernet adapter",
                 132);
        at += 396; /* AddressLength */
        put32(a + at, 6);
        memcpy(a + at + 4, nets[i].mac, 6);
        put32(a + at + 12, (uint32_t)i + 1); /* Index */
        put32(a + at + 16, nets[i].wireless ? 71 : 6);
        put32(a + at + 20, nets[i].dhcp);
        int list = x64 ? 440 : 428, item = x64 ? 48 : 40;
        put_ptr(a + list - (x64 ? 8 : 4), a + list); /* CurrentIpAddress */
        addr_string(a + list, nets[i].ip, nets[i].mask);
        addr_string(a + list + item, nets[i].gateway, 0);
        addr_string(a + list + 2 * item, nets[i].dhcp ? nets[i].gateway : 0, 0);
    }
    return 0;
}

/* FIXED_INFO: host and domain names and the DNS servers */
static DWORD WINAPI GetNetworkParams(uint8_t *buf, ULONG *size)
{
    bool x64 = w32->win64;
    uint32_t need = x64 ? 600 : 584;
    if (!size)
        return ERROR_INVALID_PARAMETER_;
    if (!buf || *size < need) {
        *size = need;
        return ERROR_BUFFER_OVERFLOW_;
    }
    memset(buf, 0, need);
    typedef BOOL WINAPI (*name_fn)(char *, DWORD *);
    name_fn name = (name_fn)w32_builtin_lookup("kernel32.dll", "GetComputerNameA");
    DWORD cap = 128;
    if (!name || !name((char *)buf, &cap))
        str_copy((char *)buf, "SYNTH", 128);
    struct x32k_net_info net;
    int list = x64 ? 272 : 268;
    put_ptr(buf + (x64 ? 264 : 264), buf + list);
    if (x32k_net_info(0, &net) && net.dns)
        addr_string(buf + list, net.dns, 0);
    put32(buf + list + (x64 ? 48 : 40), 8); /* NodeType: hybrid */
    put32(buf + need - (x64 ? 8 : 4), 1);   /* EnableDns */
    return 0;
}

/* SOCKET_ADDRESS {lpSockaddr, iSockaddrLength} pointing to a sockaddr_in */
static uint8_t *socket_address(uint8_t *field, uint8_t *sa, uint32_t ip)
{
    memset(sa, 0, 16);
    sa[0] = 2;
    uint32_t be = net_htonl(ip);
    memcpy(sa + 4, &be, 4);
    put_ptr(field, sa);
    put32(field + (w32->win64 ? 8 : 4), 16);
    return sa + 16;
}

static size_t wide_copy(uint8_t *at, const char *s)
{
    size_t n = strlen(s);
    for (size_t i = 0; i <= n; i++) {
        WCHAR c = (WCHAR)(uint8_t)s[i];
        memcpy(at + i * 2, &c, 2);
    }
    return (n + 1) * 2;
}

/* IP_ADAPTER_ADDRESSES_LH with one unicast address, and the gateway and DNS server it asks for */
static DWORD WINAPI GetAdaptersAddresses(DWORD family, DWORD flags, void *reserved, uint8_t *buf, ULONG *size)
{
    UNUSED(reserved);
    enum { SKIP_UNICAST = 1, SKIP_DNS = 8, GATEWAYS = 0x80 };
    struct x32k_net_info nets[5];
    int n = family == 23 ? 0 : interfaces(nets, 4);
    if (family != 23) /* Windows lists its loopback interface too */
        nets[n++] = (struct x32k_net_info){.ip = 0x7f000001u, .mask = 0xff000000u, .up = 1, .configured = 1};
    bool x64 = w32->win64;
    uint32_t head = x64 ? 448 : 376, uni = x64 ? 64 : 48, gw = x64 ? 32 : 24;
    uint32_t one =
        head + uni + 2 * gw + 3 * 16 + 64 + 96 + 96 + 8; /* the records, three sockaddrs and the strings */
    if (!size)
        return ERROR_INVALID_PARAMETER_;
    if (!n)
        return ERROR_NO_DATA_;
    if (!buf || *size < one * (uint32_t)n) {
        *size = one * (uint32_t)n;
        return ERROR_BUFFER_OVERFLOW_;
    }
    memset(buf, 0, one * (uint32_t)n);
    for (int i = 0; i < n; i++) {
        uint8_t *a = buf + one * (uint32_t)i, *u = a + head, *g = u + uni, *d = g + gw, *sa = d + gw;
        uint8_t *text = sa + 3 * 16;
        int ps = x64 ? 8 : 4;
        put32(a, head);
        put32(a + 4, (uint32_t)i + 1);
        put_ptr(a + 8, i + 1 < n ? a + one : NULL);
        char guid[48];
        adapter_guid(i, guid, sizeof(guid));
        str_copy((char *)text, guid, 64);
        put_ptr(a + 8 + ps, text); /* AdapterName */
        if (!(flags & SKIP_UNICAST) && nets[i].ip) {
            put32(u, uni);
            sa = socket_address(u + (x64 ? 16 : 12), sa, nets[i].ip);
            put32(u + (x64 ? 32 : 20), nets[i].dhcp ? 3 : 1); /* PrefixOrigin: DHCP or manual */
            put32(u + (x64 ? 36 : 24), nets[i].dhcp ? 3 : 1); /* SuffixOrigin */
            put32(u + (x64 ? 40 : 28), 4);                    /* DadState: preferred */
            for (int k = 0; k < 3; k++)
                put32(u + (x64 ? 44 : 32) + k * 4, 0xffffffffu); /* lifetimes */
            for (uint32_t m = nets[i].mask; m; m <<= 1)
                u[x64 ? 56 : 44]++;
            put_ptr(a + 8 + 2 * ps, u);
        }
        if (!(flags & SKIP_DNS) && nets[i].dns) {
            put32(d, gw);
            sa = socket_address(d + (x64 ? 16 : 12), sa, nets[i].dns);
            put_ptr(a + 8 + 5 * ps, d);
        }
        uint8_t *w = text + 64;
        put_ptr(a + 8 + 6 * ps, w); /* DnsSuffix */
        w += wide_copy(w, "");
        put_ptr(a + 8 + 7 * ps, w); /* Description */
        bool loop = nets[i].ip == 0x7f000001u;
        uint32_t type = loop ? 24 : nets[i].wireless ? 71 : 6;
        w += wide_copy(w, loop               ? "Software Loopback Interface 1"
                          : nets[i].desc[0]  ? nets[i].desc
                          : nets[i].wireless ? "SynthOS Wi-Fi adapter"
                                             : "SynthOS Ethernet adapter");
        put_ptr(a + 8 + 8 * ps, w); /* FriendlyName */
        wide_copy(w, loop ? "Loopback Pseudo-Interface 1" : nets[i].wireless ? "Wi-Fi" : "Ethernet");
        uint8_t *p = a + 8 + 9 * ps; /* PhysicalAddress */
        memcpy(p, nets[i].mac, 6);
        put32(p + 8, loop ? 0 : 6);
        put32(p + 12, 0x80 | 0x40 | (nets[i].dhcp ? 4 : 0) | 1); /* IPv4, register DNS, DHCP */
        put32(p + 16, 1500);
        put32(p + 20, type);
        put32(p + 24, nets[i].up && nets[i].ip ? 1 : 2);
        put32(p + 28, (uint32_t)i + 1); /* Ipv6IfIndex */
        uint8_t *speeds = a + (x64 ? 184 : 144);
        uint64_t speed = 1000000000ull;
        memcpy(speeds, &speed, 8);
        memcpy(speeds + 8, &speed, 8);
        if ((flags & GATEWAYS) && nets[i].gateway) {
            put32(g, gw);
            sa = socket_address(g + (x64 ? 16 : 12), sa, nets[i].gateway);
            put_ptr(a + (x64 ? 208 : 164), g);
        }
        put32(a + (x64 ? 216 : 168), 25); /* Ipv4Metric */
        uint64_t luid = (uint64_t)type << 48 | (uint64_t)(i + 1) << 24;
        memcpy(a + (x64 ? 224 : 176), &luid, 8);
        put32(a + (x64 ? 248 : 192), 1);               /* CompartmentId */
        memcpy(a + (x64 ? 252 : 196), nets[i].mac, 6); /* NetworkGuid */
        put32(a + (x64 ? 268 : 212), 1);               /* ConnectionType: dedicated */
    }
    return 0;
}

/* AddIPAddress: a static address (network byte order) on the interface with that index; the context it
   returns is what DeleteIPAddress takes */
static DWORD WINAPI AddIPAddress(DWORD address, DWORD mask, DWORD index, ULONG *context, ULONG *instance)
{
    struct x32k_net_info net;
    if (!index || !x32k_net_info((int)index - 1, &net))
        return ERROR_INVALID_PARAMETER_;
    if (!x32k_net_set((int)index - 1, net_htonl(address), net_htonl(mask)))
        return ERROR_INVALID_PARAMETER_;
    if (context)
        *context = index;
    if (instance)
        *instance = 0;
    return 0;
}

static DWORD WINAPI DeleteIPAddress(ULONG context)
{
    return context && x32k_net_set((int)context - 1, 0, 0) ? 0 : ERROR_INVALID_PARAMETER_;
}

/* ICMP echo (icmp.dll, iphlpapi.dll): the reply as ICMP_ECHO_REPLY, the data echoed after it */
#define ICMP_HANDLE ((HANDLE)(uintptr_t)0x1c3f0004u)
enum { IP_SUCCESS_ = 0, IP_BUF_TOO_SMALL_ = 11001, IP_REQ_TIMED_OUT_ = 11010, ERROR_IO_PENDING_ = 997 };

static HANDLE WINAPI IcmpCreateFile(void)
{
    return ICMP_HANDLE;
}

static BOOL WINAPI IcmpCloseHandle(HANDLE h)
{
    return h == ICMP_HANDLE;
}

static DWORD echo(DWORD dest, const void *data, DWORD size_, uint8_t *reply, DWORD reply_size, DWORD timeout)
{
    static uint32_t seq;
    uint16_t size = (uint16_t)size_;
    bool x64 = w32->win64;
    uint32_t head = x64 ? 0x28 : 0x1c;
    if (!reply || reply_size < head + size + 8) {
        w32_set_error(IP_BUF_TOO_SMALL_);
        return 0;
    }
    memset(reply, 0, head);
    uint32_t rtt = 0;
    uint8_t ttl = 0;
    int err = x32k_net_ping(net_htonl(dest), ++seq, size, timeout ? timeout : 4000, &rtt, &ttl);
    put32(reply, dest);
    put32(reply + 4, err ? IP_REQ_TIMED_OUT_ : IP_SUCCESS_);
    if (err) {
        w32_set_error(IP_REQ_TIMED_OUT_);
        return 0;
    }
    put32(reply + 8, rtt);
    memcpy(reply + 12, &size, 2);
    if (size && data)
        memcpy(reply + head, data, size);
    put_ptr(reply + 0x10, reply + head);
    reply[x64 ? 0x18 : 0x14] = ttl; /* Options.Ttl */
    return 1;
}

static DWORD WINAPI IcmpSendEcho(HANDLE h, DWORD dest, void *data, DWORD size, void *options, void *reply,
                                 DWORD reply_size, DWORD timeout)
{
    UNUSED(options);
    if (h != ICMP_HANDLE) {
        w32_set_error(ERROR_INVALID_PARAMETER_);
        return 0;
    }
    return echo(dest, data, size, reply, reply_size, timeout);
}

/* with an event or an APC Windows answers later; this answers at once, then sets the event */
static DWORD WINAPI IcmpSendEcho2(HANDLE h, HANDLE event, void *apc, void *apc_ctx, DWORD dest, void *data,
                                  DWORD size, void *options, void *reply, DWORD reply_size, DWORD timeout)
{
    UNUSED(apc);
    UNUSED(apc_ctx);
    DWORD n = IcmpSendEcho(h, dest, data, size, options, reply, reply_size, timeout);
    if (!event)
        return n;
    typedef BOOL WINAPI (*set_fn)(HANDLE);
    set_fn set = (set_fn)w32_builtin_lookup("kernel32.dll", "SetEvent");
    if (set)
        set(event);
    w32_set_error(ERROR_IO_PENDING_);
    return 0;
}

static DWORD WINAPI IcmpParseReplies(void *reply, DWORD size)
{
    UNUSED(size);
    uint32_t status;
    memcpy(&status, (uint8_t *)reply + 4, 4);
    return reply && status == IP_SUCCESS_ ? 1 : 0;
}

static const struct w32_export adapters_exports[] = {
    W32_FN(GetAdaptersInfo), W32_FN(GetAdaptersAddresses), W32_FN(GetNetworkParams), W32_FN(AddIPAddress),
    W32_FN(DeleteIPAddress), W32_FN(IcmpCreateFile),       W32_FN(IcmpCloseHandle),  W32_FN(IcmpSendEcho),
    W32_FN(IcmpSendEcho2),   W32_FN(IcmpParseReplies),
};

static const struct w32_export icmp_exports[] = {
    W32_FN(IcmpCreateFile), W32_FN(IcmpCloseHandle),  W32_FN(IcmpSendEcho),
    W32_FN(IcmpSendEcho2),  W32_FN(IcmpParseReplies),
};

W32_EXPORTS(adapters_module, "iphlpapi.dll", adapters_exports);
W32_EXPORTS(icmp_module, "icmp.dll", icmp_exports);
#endif
