/* inetmib1.dll: the SNMP extension agent for MIB-II that tools load to read the network the way Windows' SNMP
   service does (BGInfo's network card, MAC, IP, mask and gateway fields). It answers GET and GET-NEXT on the
   system, interfaces (ifTable), ipAddrTable and ipRouteTable groups from the live interfaces. The structures
   are in snmp.h's pack(4) layout, which differs between 32- and 64-bit programs. */

#include <synth/hal.h>
#include <synth/string.h>

#include "win64.h"

#if defined(SYNTH_X32) || defined(SYNTH_W32SIG) /* the 32-bit kernel has no inetmib1.dll */

struct x32k_net_info {
    uint32_t ip, mask, gateway, dns;
    uint8_t mac[6];
    uint8_t wireless, up, dhcp, configured;
    uint64_t rx_bytes, tx_bytes;
    char name[16];
};
bool x32k_net_info(int index, struct x32k_net_info *out);

enum {
    ASN_INTEGER = 0x02,
    ASN_OCTETSTRING = 0x04,
    ASN_NULL = 0x05,
    ASN_IPADDRESS = 0x40,
    ASN_COUNTER32 = 0x41,
    ASN_GAUGE32 = 0x42,
    ASN_TIMETICKS = 0x43,
    PDU_GET = 0xa0,
    PDU_GETNEXT = 0xa1,
    ERR_NOSUCHNAME = 2,
    ERR_GENERR = 5,
};

#define MAX_OID 16
#define MAX_ENTRIES 160
#define MAX_IFS 5

struct entry {
    uint32_t oid[MAX_OID];
    uint8_t len, type, bytes;
    uint32_t value;
    const uint8_t *data;
};

struct mib {
    struct entry e[MAX_ENTRIES];
    int n;
    struct x32k_net_info ifs[MAX_IFS];
    int nifs;
    char descr[MAX_IFS][48];
    uint8_t addr[MAX_IFS][3][4];
    uint8_t routes[MAX_IFS * 2][3][4];
};

static const uint32_t mib2[] = {1, 3, 6, 1, 2, 1};

static struct entry *add(struct mib *m, const uint32_t *tail, int ntail, uint8_t type, uint32_t value)
{
    if (m->n >= MAX_ENTRIES || 6 + ntail > MAX_OID)
        return NULL;
    struct entry *e = &m->e[m->n++];
    memcpy(e->oid, mib2, sizeof(mib2));
    memcpy(e->oid + 6, tail, (size_t)ntail * 4);
    e->len = (uint8_t)(6 + ntail);
    e->type = type;
    e->value = value;
    e->bytes = 0;
    e->data = NULL;
    return e;
}

static void add_bytes(struct mib *m, const uint32_t *tail, int ntail, uint8_t type, const void *data,
                      int bytes)
{
    struct entry *e = add(m, tail, ntail, type, 0);
    if (e) {
        e->data = data;
        e->bytes = (uint8_t)bytes;
    }
}

static void put_ip(uint8_t out[4], uint32_t ip)
{
    out[0] = (uint8_t)(ip >> 24);
    out[1] = (uint8_t)(ip >> 16);
    out[2] = (uint8_t)(ip >> 8);
    out[3] = (uint8_t)ip;
}

static int oid_order(const uint32_t *a, int na, const uint32_t *b, int nb)
{
    for (int i = 0; i < na && i < nb; i++)
        if (a[i] != b[i])
            return a[i] < b[i] ? -1 : 1;
    return na < nb ? -1 : na > nb ? 1 : 0;
}

static void build(struct mib *m)
{
    static const char loop_name[] = "Software Loopback Interface 1";
    m->n = 0;
    m->nifs = 0;
    m->ifs[m->nifs++] =
        (struct x32k_net_info){.ip = 0x7f000001u, .mask = 0xff000000u, .up = 1, .configured = 1};
    str_copy(m->descr[0], loop_name, sizeof(m->descr[0]));
    for (int i = 0; m->nifs < MAX_IFS && x32k_net_info(i, &m->ifs[m->nifs]); i++) {
        str_copy(m->descr[m->nifs],
                 m->ifs[m->nifs].wireless ? "SynthOS Wireless adapter" : "SynthOS Ethernet adapter",
                 sizeof(m->descr[0]));
        m->nifs++;
    }

    static const char sys_descr[] =
        "Hardware: SynthOS PC - Software: Windows Version 6.3 (Build 19045 Multiprocessor Free)";
    add_bytes(m, (const uint32_t[]){1, 1, 0}, 3, ASN_OCTETSTRING, sys_descr, (int)strlen(sys_descr));
    add(m, (const uint32_t[]){1, 3, 0}, 3, ASN_TIMETICKS, (uint32_t)(hal_ticks_ms() / 10));
    add(m, (const uint32_t[]){2, 1, 0}, 3, ASN_INTEGER, (uint32_t)m->nifs);

    for (int i = 0; i < m->nifs; i++) {
        const struct x32k_net_info *f = &m->ifs[i];
        uint32_t idx = (uint32_t)i + 1;
        bool loop = i == 0;
        uint32_t type = loop ? 24 : f->wireless ? 71 : 6;
        add(m, (const uint32_t[]){2, 2, 1, 1, idx}, 5, ASN_INTEGER, idx);
        add_bytes(m, (const uint32_t[]){2, 2, 1, 2, idx}, 5, ASN_OCTETSTRING, m->descr[i],
                  (int)strlen(m->descr[i]));
        add(m, (const uint32_t[]){2, 2, 1, 3, idx}, 5, ASN_INTEGER, type);
        add(m, (const uint32_t[]){2, 2, 1, 4, idx}, 5, ASN_INTEGER, 1500);
        add(m, (const uint32_t[]){2, 2, 1, 5, idx}, 5, ASN_GAUGE32, loop ? 1073741824u : 1000000000u);
        add_bytes(m, (const uint32_t[]){2, 2, 1, 6, idx}, 5, ASN_OCTETSTRING, f->mac, loop ? 0 : 6);
        add(m, (const uint32_t[]){2, 2, 1, 7, idx}, 5, ASN_INTEGER, 1);
        add(m, (const uint32_t[]){2, 2, 1, 8, idx}, 5, ASN_INTEGER, f->up || loop ? 1 : 2);
        add(m, (const uint32_t[]){2, 2, 1, 9, idx}, 5, ASN_TIMETICKS, 0);
        add(m, (const uint32_t[]){2, 2, 1, 10, idx}, 5, ASN_COUNTER32, (uint32_t)f->rx_bytes);
        add(m, (const uint32_t[]){2, 2, 1, 16, idx}, 5, ASN_COUNTER32, (uint32_t)f->tx_bytes);
    }

    add(m, (const uint32_t[]){4, 1, 0}, 3, ASN_INTEGER, 2);
    add(m, (const uint32_t[]){4, 2, 0}, 3, ASN_INTEGER, 128);
    for (int i = 0; i < m->nifs; i++) {
        const struct x32k_net_info *f = &m->ifs[i];
        if (!f->ip)
            continue;
        uint8_t *a = m->addr[i][0], *mask = m->addr[i][1];
        put_ip(a, f->ip);
        put_ip(mask, f->mask);
        for (uint32_t col = 1; col <= 4; col++) {
            uint32_t t[] = {4, 20, 1, col, a[0], a[1], a[2], a[3]};
            if (col == 1)
                add_bytes(m, t, 8, ASN_IPADDRESS, a, 4);
            else if (col == 3)
                add_bytes(m, t, 8, ASN_IPADDRESS, mask, 4);
            else
                add(m, t, 8, ASN_INTEGER, col == 2 ? (uint32_t)i + 1 : 1);
        }
    }

    /* routes: the default route through each gateway, then each interface's own network */
    int nr = 0;
    for (int i = 0; i < m->nifs && nr + 2 <= MAX_IFS * 2; i++) {
        const struct x32k_net_info *f = &m->ifs[i];
        if (!f->ip)
            continue;
        for (int kind = 0; kind < 2; kind++) {
            uint32_t dest = kind ? f->ip & f->mask : 0, mask = kind ? f->mask : 0;
            uint32_t hop = kind ? f->ip : f->gateway;
            if (!kind && !f->gateway)
                continue;
            uint8_t(*r)[4] = m->routes[nr++];
            put_ip(r[0], dest);
            put_ip(r[1], hop);
            put_ip(r[2], mask);
            static const uint32_t cols[] = {1, 2, 3, 7, 8, 11};
            for (unsigned c = 0; c < ARRAY_SIZE(cols); c++) {
                uint32_t t[] = {4, 21, 1, cols[c], r[0][0], r[0][1], r[0][2], r[0][3]};
                if (cols[c] == 1 || cols[c] == 7 || cols[c] == 11)
                    add_bytes(m, t, 8, ASN_IPADDRESS, cols[c] == 1 ? r[0] : cols[c] == 7 ? r[1] : r[2], 4);
                else
                    add(m, t, 8, ASN_INTEGER,
                        cols[c] == 2   ? (uint32_t)i + 1
                        : cols[c] == 3 ? 1
                        : kind         ? 3
                                       : 4);
            }
        }
    }

    /* sorted, so GET-NEXT is the first entry after the asked name; two routes to one destination keep the
     * first */
    for (int i = 1; i < m->n; i++) {
        struct entry e = m->e[i];
        int j = i;
        while (j > 0 && oid_order(m->e[j - 1].oid, m->e[j - 1].len, e.oid, e.len) > 0) {
            m->e[j] = m->e[j - 1];
            j--;
        }
        m->e[j] = e;
    }
}

static const struct entry *lookup(const struct mib *m, uint8_t pdu, const uint32_t *oid, int len)
{
    for (int i = 0; i < m->n; i++) {
        int c = oid_order(m->e[i].oid, m->e[i].len, oid, len);
        if (pdu == PDU_GET ? c == 0 : c > 0)
            return &m->e[i];
    }
    return NULL;
}

/* the layouts: AsnObjectIdentifier {UINT len; UINT *ids}, AsnAny {BYTE type; union at 4}, AsnOctetString
   {BYTE *stream; UINT length; BOOL dynamic}, SnmpVarBind {name; value}, SnmpVarBindList {SnmpVarBind *list;
   UINT len} */
struct layout {
    bool x64;
    int ptr, bind, value, list_len, str_len;
};

static const struct layout lay32 = {false, 4, 24, 8, 4, 4};
static const struct layout lay64 = {true, 8, 32, 12, 8, 8};

static uint64_t rd_ptr(const struct layout *l, const uint8_t *p)
{
    uint64_t v = 0;
    memcpy(&v, p, (size_t)l->ptr);
    return v;
}

static void *user(const struct layout *l, uint64_t v)
{
    return l->x64 ? w64_ptr(v) : (void *)(uintptr_t)v;
}

static void wr_ptr(const struct layout *l, uint8_t *p, const void *v)
{
    uint64_t x = (uintptr_t)v;
    memcpy(p, &x, (size_t)l->ptr);
}

static void wr32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, 4);
}

static uint32_t rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static bool answer(const struct layout *l, uint8_t *bind, const struct entry *e)
{
    UINT *ids = w32_alloc((size_t)e->len * 4);
    uint8_t *data = e->bytes ? w32_alloc(e->bytes) : NULL;
    if (!ids || (e->bytes && !data)) {
        w32_free(ids);
        w32_free(data);
        return false;
    }
    memcpy(ids, e->oid, (size_t)e->len * 4);
    /* the old name and value stay with the caller, which may own them in any way */
    wr32(bind, e->len);
    wr_ptr(l, bind + 4, ids);
    uint8_t *any = bind + l->value;
    memset(any, 0, l->x64 ? 20 : 16);
    any[0] = e->type;
    if (e->type == ASN_OCTETSTRING || e->type == ASN_IPADDRESS) {
        if (data)
            memcpy(data, e->data, e->bytes);
        wr_ptr(l, any + 4, data);
        wr32(any + 4 + l->str_len, e->bytes);
        wr32(any + 4 + l->str_len + 4, data ? 1 : 0);
    } else {
        wr32(any + 4, e->value);
    }
    return true;
}

static int query(const struct layout *l, uint8_t pdu, uint8_t *list, int32_t *status, int32_t *index)
{
    if (status)
        *status = 0;
    if (index)
        *index = 0;
    if (!list)
        return 0;
    if (pdu != PDU_GET && pdu != PDU_GETNEXT) {
        if (status)
            *status = ERR_NOSUCHNAME;
        return 1;
    }
    uint8_t *binds = user(l, rd_ptr(l, list));
    uint32_t n = rd32(list + l->list_len);
    struct mib *m = kzalloc(sizeof(*m));
    if (!m)
        return 0;
    build(m);
    for (uint32_t i = 0; i < n && binds; i++) {
        uint8_t *b = binds + i * (uint32_t)l->bind;
        uint32_t len = MIN(rd32(b), 64u);
        const uint32_t *ids = user(l, rd_ptr(l, b + 4));
        uint32_t want[64];
        if (len && ids)
            memcpy(want, ids, len * 4);
        const struct entry *e = lookup(m, pdu, want, ids ? (int)len : 0);
        if (!e || !answer(l, b, e)) {
            if (status)
                *status = e ? ERR_GENERR : ERR_NOSUCHNAME;
            if (index)
                *index = (int32_t)i + 1;
            break;
        }
    }
    kfree(m);
    return 1;
}

/* the region this agent serves: 1.3.6.1.2.1 */
static void region(const struct layout *l, uint8_t *oid)
{
    if (!oid)
        return;
    UINT *ids = w32_alloc(sizeof(mib2));
    if (ids)
        memcpy(ids, mib2, sizeof(mib2));
    wr32(oid, ids ? 6 : 0);
    wr_ptr(l, oid + 4, ids);
}

static BOOL WINAPI SnmpExtensionInit(DWORD uptime, HANDLE *trap, uint8_t *view)
{
    UNUSED(uptime);
    if (trap)
        *trap = NULL;
    region(&lay32, view);
    return TRUE;
}

static BOOL WINAPI SnmpExtensionInitEx(uint8_t *view)
{
    UNUSED(view);
    return FALSE;
}

static BOOL WINAPI SnmpExtensionQuery(DWORD pdu, uint8_t *list, int32_t *status, int32_t *index)
{
    return query(&lay32, (uint8_t)pdu, list, status, index);
}

static BOOL WINAPI SnmpExtensionTrap(void *enterprise, int32_t *generic, int32_t *specific, void *stamp,
                                     void *binds)
{
    UNUSED(enterprise);
    UNUSED(generic);
    UNUSED(specific);
    UNUSED(stamp);
    UNUSED(binds);
    return FALSE;
}

static const struct w32_export inetmib_exports[] = {
    W32_FN(SnmpExtensionInit),
    W32_FN(SnmpExtensionInitEx),
    W32_FN(SnmpExtensionQuery),
    W32_FN(SnmpExtensionTrap),
};

W32_EXPORTS(inetmib_module, "inetmib1.dll", inetmib_exports);

static uint64_t h_init(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    uint8_t *trap = w64_ptr(a[1]);
    if (trap)
        memset(trap, 0, 8);
    region(&lay64, w64_ptr(a[2]));
    return 1;
}

static uint64_t h_query(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return (uint64_t)query(&lay64, (uint8_t)a[0], w64_ptr(a[1]), w64_ptr(a[2]), w64_ptr(a[3]));
}

static uint64_t h_false(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(a);
    UNUSED(f);
    UNUSED(t);
    return 0;
}

static const struct w64_export inetmib64_exports[] = {
    W64_FN("SnmpExtensionInit", h_init),
    W64_FN("SnmpExtensionInitEx", h_false),
    W64_FN("SnmpExtensionQuery", h_query),
    W64_FN("SnmpExtensionTrap", h_false),
};

W64_EXPORTS(inetmib64_module, "inetmib1.dll", inetmib64_exports);

#endif
