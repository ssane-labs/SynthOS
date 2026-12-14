/* Uses the Windows Filtering Platform the way a firewall or a VPN client's kill switch does: a dynamic session
   with its own provider and sublayer, then filters at the ALE layers that block or permit connections by port,
   protocol, address and application. It checks that connect, sendto, listen and accept obey them, that a
   heavier filter or sublayer wins as on Windows, that the filters read back (by id and by enumeration), that an
   aborted transaction leaves nothing behind, and that the dynamic session's objects go when it closes.
   programs/win32/wfp32.c builds the same program as a 32-bit one. */
#include <stdio.h>
#include <string.h>
#include <winsock2.h>
#include <windows.h>

#include <fwpmu.h>

#ifndef FWPM_SESSION_FLAG_DYNAMIC
#define FWPM_SESSION_FLAG_DYNAMIC 0x1
#endif
#ifndef FWPM_FILTER_FLAG_PERSISTENT
#define FWPM_FILTER_FLAG_PERSISTENT 0x1
#endif

#ifdef _WIN64
#define NAME "wfp64"
#else
#define NAME "wfp32"
#endif

#define G(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7) {a, b, c, {d0, d1, d2, d3, d4, d5, d6, d7}}

static const GUID layer_connect = G(0xc38d57d1, 0x05a7, 0x4c33, 0x90, 0x4f, 0x7f, 0xbc, 0xee, 0xe6, 0x0e, 0x82);
static const GUID layer_accept = G(0xe1cd9fe7, 0xf4b5, 0x4273, 0x96, 0xc0, 0x59, 0x2e, 0x48, 0x7b, 0x86, 0x50);
static const GUID layer_listen = G(0x88bb5dad, 0x76d7, 0x4227, 0x9c, 0x71, 0xdf, 0x0a, 0x3e, 0xd7, 0xbe, 0x7e);
static const GUID field_remote_addr = G(0xb235ae9a, 0x1d64, 0x49b8, 0xa4, 0x4c, 0x5f, 0xf3, 0xd9, 0x09, 0x50, 0x45);
static const GUID field_remote_port = G(0xc35a604d, 0xd22b, 0x4e1a, 0x91, 0xb4, 0x68, 0xf6, 0x74, 0xee, 0x67, 0x4b);
static const GUID field_local_port = G(0x0c1ba1af, 0x5765, 0x453f, 0xaf, 0x22, 0xa8, 0xf7, 0x91, 0xac, 0x77, 0x5b);
static const GUID field_protocol = G(0x3971ef2b, 0x623e, 0x4f9a, 0x8c, 0xb1, 0x6e, 0x79, 0xb8, 0x06, 0xb9, 0xa7);
static const GUID field_app = G(0xd78e1e87, 0x8644, 0x4ea5, 0x94, 0x37, 0xd8, 0x09, 0xec, 0xef, 0xc9, 0x71);

static const GUID my_provider = G(0x5a1e7700, 0x1111, 0x4000, 0x80, 0x00, 0, 0, 0, 0, 0, 1);
static const GUID my_sublayer = G(0x5a1e7700, 0x2222, 0x4000, 0x80, 0x00, 0, 0, 0, 0, 0, 2);
static const GUID top_sublayer = G(0x5a1e7700, 0x3333, 0x4000, 0x80, 0x00, 0, 0, 0, 0, 0, 3);
static const GUID block_key = G(0x5a1e7700, 0x4444, 0x4000, 0x80, 0x00, 0, 0, 0, 0, 0, 4);

static HANDLE engine;

static SOCKET listener(int port, BOOL do_listen)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    a.sin_addr.s_addr = inet_addr("127.0.0.1");
    bind(s, (struct sockaddr *)&a, sizeof(a));
    if (do_listen)
        listen(s, 4);
    return s;
}

/* connect to 127.0.0.1:port: 0, or the error */
static int try_connect(int port)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    a.sin_addr.s_addr = inet_addr("127.0.0.1");
    int r = connect(s, (struct sockaddr *)&a, sizeof(a)) ? WSAGetLastError() : 0;
    closesocket(s);
    return r;
}

static int try_sendto(int port)
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    a.sin_addr.s_addr = inet_addr("127.0.0.1");
    int r = sendto(s, "x", 1, 0, (struct sockaddr *)&a, sizeof(a)) < 0 ? WSAGetLastError() : 0;
    closesocket(s);
    return r;
}

/* the connection waiting on a listener: 1 if accept gave one, 0 if there was none */
static int accepted(SOCKET l)
{
    u_long nb = 1;
    ioctlsocket(l, FIONBIO, &nb);
    SOCKET c = accept(l, NULL, NULL);
    nb = 0;
    ioctlsocket(l, FIONBIO, &nb);
    if (c == INVALID_SOCKET)
        return WSAGetLastError() == WSAEWOULDBLOCK ? 0 : -WSAGetLastError();
    closesocket(c);
    return 1;
}

static DWORD add(const GUID *layer, const GUID *sublayer, const GUID *key, const wchar_t *name, UINT8 weight,
                 FWP_ACTION_TYPE action, FWPM_FILTER_CONDITION0 *conds, UINT32 n, UINT64 *id)
{
    FWPM_FILTER0 f = {0};
    if (key)
        f.filterKey = *key;
    f.displayData.name = (wchar_t *)name;
    f.displayData.description = L"SynthOS WFP test";
    f.providerKey = (GUID *)&my_provider;
    f.layerKey = *layer;
    f.subLayerKey = *sublayer;
    f.weight.type = FWP_UINT8;
    f.weight.uint8 = weight;
    f.numFilterConditions = n;
    f.filterCondition = conds;
    f.action.type = action;
    return FwpmFilterAdd0(engine, &f, NULL, id);
}

static void cond16(FWPM_FILTER_CONDITION0 *c, const GUID *field, UINT16 v)
{
    memset(c, 0, sizeof(*c));
    c->fieldKey = *field;
    c->matchType = FWP_MATCH_EQUAL;
    c->conditionValue.type = FWP_UINT16;
    c->conditionValue.uint16 = v;
}

static void cond8(FWPM_FILTER_CONDITION0 *c, const GUID *field, UINT8 v)
{
    memset(c, 0, sizeof(*c));
    c->fieldKey = *field;
    c->matchType = FWP_MATCH_EQUAL;
    c->conditionValue.type = FWP_UINT8;
    c->conditionValue.uint8 = v;
}

static DWORD open_engine(UINT32 flags)
{
    FWPM_SESSION0 session = {0};
    session.flags = flags;
    session.displayData.name = L"SynthOS WFP test";
    return FwpmEngineOpen0(NULL, RPC_C_AUTHN_WINNT, NULL, &session, &engine);
}

/* the filters at a layer that belong to the test's provider */
static UINT32 count_mine(const GUID *layer, int *named)
{
    FWPM_FILTER_ENUM_TEMPLATE0 t = {0};
    t.providerKey = (GUID *)&my_provider;
    t.layerKey = *layer;
    t.actionMask = 0xffffffff;
    HANDLE e = NULL;
    if (FwpmFilterCreateEnumHandle0(engine, &t, &e))
        return 999;
    FWPM_FILTER0 **list = NULL;
    UINT32 n = 0;
    DWORD st = FwpmFilterEnum0(engine, e, INFINITE, &list, &n);
    if (named) {
        *named = 0;
        for (UINT32 i = 0; i < n; i++)
            *named += list[i]->displayData.name && !wcscmp(list[i]->displayData.description, L"SynthOS WFP test");
    }
    if (list)
        FwpmFreeMemory0((void **)&list);
    FwpmFilterDestroyEnumHandle0(engine, e);
    return st ? 1000 + st : n;
}

int main(void)
{
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET l1 = listener(47001, TRUE), l2 = listener(47002, TRUE);

    DWORD st = open_engine(FWPM_SESSION_FLAG_DYNAMIC);
    printf(NAME " open 0x%lx\n", st);

    FWPM_PROVIDER0 p = {0};
    p.providerKey = my_provider;
    p.displayData.name = L"SynthOS test firewall";
    FWPM_SUBLAYER0 s = {0};
    s.subLayerKey = my_sublayer;
    s.displayData.name = L"SynthOS test sublayer";
    s.providerKey = (GUID *)&my_provider;
    s.weight = 0x100;
    DWORD txn = FwpmTransactionBegin0(engine, 0);
    DWORD pa = FwpmProviderAdd0(engine, &p, NULL), sa = FwpmSubLayerAdd0(engine, &s, NULL);
    DWORD again = FwpmSubLayerAdd0(engine, &s, NULL), commit = FwpmTransactionCommit0(engine);
    printf(NAME " setup txn 0x%lx provider 0x%lx sublayer 0x%lx again 0x%lx commit 0x%lx\n", txn, pa, sa, again,
           commit);
    printf(NAME " baseline connect %d other %d udp %d\n", try_connect(47001), try_connect(47002),
           try_sendto(47005));
    accepted(l1);
    accepted(l2);

    /* block TCP to port 47001 */
    FWPM_FILTER_CONDITION0 c[3];
    cond16(&c[0], &field_remote_port, 47001);
    cond8(&c[1], &field_protocol, IPPROTO_TCP);
    UINT64 block_id = 0;
    st = add(&layer_connect, &my_sublayer, &block_key, L"block 47001", 5, FWP_ACTION_BLOCK, c, 2, &block_id);
    printf(NAME " block add 0x%lx id %d connect %d other %d\n", st, block_id != 0, try_connect(47001),
           try_connect(47002));
    accepted(l2);

    /* conditions on one field are alternatives: block UDP to 47005 or 47006 */
    cond16(&c[0], &field_remote_port, 47005);
    cond16(&c[1], &field_remote_port, 47006);
    cond8(&c[2], &field_protocol, IPPROTO_UDP);
    UINT64 udp_id = 0;
    st = add(&layer_connect, &my_sublayer, NULL, L"block udp", 5, FWP_ACTION_BLOCK, c, 3, &udp_id);
    printf(NAME " udp add 0x%lx sendto %d %d %d\n", st, try_sendto(47005), try_sendto(47006), try_sendto(47007));

    /* a heavier permit for this program to 127.0.0.0/8 wins in the same sublayer */
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(NULL, self, MAX_PATH);
    FWP_BYTE_BLOB *app = NULL;
    DWORD appst = FwpmGetAppIdFromFileName0(self, &app);
    FWP_V4_ADDR_AND_MASK net = {0x7f000000, 0xff000000};
    memset(c, 0, sizeof(c));
    c[0].fieldKey = field_app;
    c[0].matchType = FWP_MATCH_EQUAL;
    c[0].conditionValue.type = FWP_BYTE_BLOB_TYPE;
    c[0].conditionValue.byteBlob = app;
    c[1].fieldKey = field_remote_addr;
    c[1].matchType = FWP_MATCH_EQUAL;
    c[1].conditionValue.type = FWP_V4_ADDR_MASK;
    c[1].conditionValue.v4AddrMask = &net;
    UINT64 permit_id = 0;
    st = add(&layer_connect, &my_sublayer, NULL, L"permit me", 10, FWP_ACTION_PERMIT, c, 2, &permit_id);
    int lower = app && app->size > 24 && !wcsncmp((wchar_t *)app->data, L"\\device\\harddiskvolume", 22);
    printf(NAME " permit app 0x%lx id %d add 0x%lx connect %d\n", appst, lower, st, try_connect(47001));
    accepted(l1);

    /* a heavier sublayer's block wins over a soft permit */
    FWPM_SUBLAYER0 top = s;
    top.subLayerKey = top_sublayer;
    top.weight = 0x200;
    DWORD ta = FwpmSubLayerAdd0(engine, &top, NULL);
    cond16(&c[0], &field_remote_port, 47001);
    UINT64 top_id = 0;
    st = add(&layer_connect, &top_sublayer, NULL, L"top block", 1, FWP_ACTION_BLOCK, c, 1, &top_id);
    int blocked = try_connect(47001);
    DWORD inuse = FwpmSubLayerDeleteByKey0(engine, &top_sublayer);
    DWORD del = FwpmFilterDeleteById0(engine, top_id), sdel = FwpmSubLayerDeleteByKey0(engine, &top_sublayer);
    printf(NAME " sublayer add 0x%lx filter 0x%lx connect %d inuse 0x%lx delete 0x%lx 0x%lx connect %d\n", ta, st,
           blocked, inuse, del, sdel, try_connect(47001));
    accepted(l1);

    /* read the block filter back */
    FWPM_FILTER0 *f = NULL;
    st = FwpmFilterGetById0(engine, block_id, &f);
    if (!st && f) {
        int same = !memcmp(&f->filterKey, &block_key, sizeof(GUID)) && !memcmp(&f->layerKey, &layer_connect, 16) &&
                   !memcmp(&f->subLayerKey, &my_sublayer, 16) && f->providerKey &&
                   !memcmp(f->providerKey, &my_provider, 16);
        printf(NAME " get 0x%lx keys %d name %d conds %u port %u proto %u action 0x%x weight %u effective %d id %d\n",
               st, same, !wcscmp(f->displayData.name, L"block 47001"), f->numFilterConditions,
               f->filterCondition[0].conditionValue.uint16, f->filterCondition[1].conditionValue.uint8,
               f->action.type, f->weight.uint8,
               f->effectiveWeight.type == FWP_UINT64 && (*f->effectiveWeight.uint64 >> 60) == 5,
               f->filterId == block_id);
        FwpmFreeMemory0((void **)&f);
    } else
        printf(NAME " get 0x%lx\n", st);
    FWPM_FILTER0 *g = NULL;
    st = FwpmFilterGetById0(engine, permit_id, &g);
    if (!st && g) {
        FWP_BYTE_BLOB *b = g->filterCondition[0].conditionValue.byteBlob;
        FWP_V4_ADDR_AND_MASK *m = g->filterCondition[1].conditionValue.v4AddrMask;
        printf(NAME " get permit app %d mask 0x%lx 0x%lx freed %d\n",
               b && app && b->size == app->size && !memcmp(b->data, app->data, app->size), (unsigned long)m->addr,
               (unsigned long)m->mask, (FwpmFreeMemory0((void **)&g), g == NULL));
    }
    int named = 0;
    UINT32 n = count_mine(&layer_connect, &named);
    printf(NAME " enum %u named %d accept %u\n", n, named, count_mine(&layer_accept, NULL));
    if (app)
        FwpmFreeMemory0((void **)&app);

    DWORD d1 = FwpmFilterDeleteById0(engine, permit_id), d2 = FwpmFilterDeleteByKey0(engine, &block_key);
    DWORD d3 = FwpmFilterDeleteById0(engine, udp_id), d4 = FwpmFilterDeleteById0(engine, udp_id);
    printf(NAME " deleted 0x%lx 0x%lx 0x%lx again 0x%lx connect %d sendto %d\n", d1, d2, d3, d4, try_connect(47001),
           try_sendto(47005));
    accepted(l1);

    /* listen and accept */
    cond16(&c[0], &field_local_port, 47003);
    UINT64 listen_id = 0, accept_id = 0;
    st = add(&layer_listen, &my_sublayer, NULL, L"no listen", 3, FWP_ACTION_BLOCK, c, 1, &listen_id);
    SOCKET l3 = listener(47003, FALSE);
    int lr = listen(l3, 4) ? WSAGetLastError() : 0;
    FwpmFilterDeleteById0(engine, listen_id);
    int lr2 = listen(l3, 4) ? WSAGetLastError() : 0;
    printf(NAME " listen add 0x%lx listen %d after %d\n", st, lr, lr2);
    closesocket(l3);
    cond16(&c[0], &field_local_port, 47001);
    st = add(&layer_accept, &my_sublayer, NULL, L"no accept", 3, FWP_ACTION_BLOCK, c, 1, &accept_id);
    int cr = try_connect(47001), a1 = accepted(l1);
    FwpmFilterDeleteById0(engine, accept_id);
    int cr2 = try_connect(47001), a2 = accepted(l1);
    printf(NAME " accept add 0x%lx connect %d accepted %d after %d %d\n", st, cr, a1, cr2, a2);

    /* an aborted transaction leaves nothing; a persistent filter has no place in a dynamic session */
    UINT64 txn_id = 0;
    DWORD tb = FwpmTransactionBegin0(engine, 0), tb2 = FwpmTransactionBegin0(engine, 0);
    cond16(&c[0], &field_remote_port, 47002);
    DWORD ta2 = add(&layer_connect, &my_sublayer, NULL, L"in txn", 3, FWP_ACTION_BLOCK, c, 1, &txn_id);
    int inside = try_connect(47002);
    accepted(l2);
    DWORD abort = FwpmTransactionAbort0(engine);
    FWPM_FILTER0 *gone = NULL;
    DWORD gs = FwpmFilterGetById0(engine, txn_id, &gone);
    printf(NAME " txn 0x%lx again 0x%lx add 0x%lx connect %d abort 0x%lx get 0x%lx connect %d\n", tb, tb2, ta2,
           inside, abort, gs, try_connect(47002));
    accepted(l2);
    FWPM_FILTER0 pf = {0};
    pf.flags = FWPM_FILTER_FLAG_PERSISTENT;
    pf.layerKey = layer_connect;
    pf.action.type = FWP_ACTION_BLOCK;
    UINT64 pid = 0;
    printf(NAME " persistent 0x%lx\n", FwpmFilterAdd0(engine, &pf, NULL, &pid));

    /* the dynamic session's objects go with it */
    cond16(&c[0], &field_remote_port, 47002);
    add(&layer_connect, &my_sublayer, NULL, L"left behind", 3, FWP_ACTION_BLOCK, c, 1, NULL);
    int before = try_connect(47002);
    DWORD closed = FwpmEngineClose0(engine);
    DWORD reopen = open_engine(0);
    FWPM_SUBLAYER0 *sl = NULL;
    DWORD sg = FwpmSubLayerGetByKey0(engine, &my_sublayer, &sl);
    printf(NAME " close 0x%lx connect %d reopen 0x%lx sublayer 0x%lx mine %u connect %d\n", closed, before, reopen,
           sg, count_mine(&layer_connect, NULL), try_connect(47002));
    FwpmEngineClose0(engine);
    closesocket(l1);
    closesocket(l2);
    WSACleanup();
    return 0;
}
