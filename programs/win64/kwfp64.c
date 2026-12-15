/* Loads the Windows Filtering Platform callout driver (synthwfp.sys) through the service manager, the way a
   firewall, a VPN client or a parental control installs its own, and checks what its callout decides: blocks,
   permits that nothing lighter can change, permits that leave the rest free to decide, the values and metadata
   it is given about the connection, and the notifications as filters that call it come and go. A program's own
   filter here names the driver's callout too, as management tools do. A filter on a callout no driver
   registered blocks, unless it asks to permit then. Once the driver stops, its callout and filters are gone. */
#include <stdio.h>
#include <string.h>
#include <winsock2.h>
#include <windows.h>

#include <fwpmu.h>

#ifndef FWPM_SESSION_FLAG_DYNAMIC
#define FWPM_SESSION_FLAG_DYNAMIC 0x1
#endif

#define IOCTL_STATS CTL_CODE(FILE_DEVICE_NETWORK, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define G(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7) {a, b, c, {d0, d1, d2, d3, d4, d5, d6, d7}}

static const GUID layer_connect = G(0xc38d57d1, 0x05a7, 0x4c33, 0x90, 0x4f, 0x7f, 0xbc, 0xee, 0xe6, 0x0e, 0x82);
static const GUID field_remote_port = G(0xc35a604d, 0xd22b, 0x4e1a, 0x91, 0xb4, 0x68, 0xf6, 0x74, 0xee, 0x67, 0x4b);
/* the driver's callout and this program's sublayer */
static const GUID callout_key = G(0x5a1e7701, 0x1111, 0x4000, 0x80, 0, 0, 0, 0, 0, 0, 1);
static const GUID my_sublayer = G(0x5a1e7702, 0x1111, 0x4000, 0x80, 0, 0, 0, 0, 0, 0, 1);

/* what the driver reports (programs/win64/drv/synthwfp.c) */
static struct {
    LONG bfe, inject, reg, reg_id, open, txn, sublayer, callout, callout_id, absent, filter, absent_filters, commit;
    LONG classified, adds, deletes, layer, count, protocol, remote_ip, remote_port, app, pid, rights, context,
        callout_seen, filter_id;
} st;

static HANDLE dev;

static BOOL stats(void)
{
    DWORD n = 0;
    return DeviceIoControl(dev, IOCTL_STATS, NULL, 0, &st, sizeof(st), &n, NULL) && n == sizeof(st);
}

static SOCKET listener(int port)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    a.sin_addr.s_addr = inet_addr("127.0.0.1");
    bind(s, (struct sockaddr *)&a, sizeof(a));
    listen(s, 8);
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

static DWORD add(HANDLE engine, UINT16 port, UINT32 action, const GUID *callout, UINT64 context)
{
    FWPM_FILTER_CONDITION0 c = {0};
    c.fieldKey = field_remote_port;
    c.matchType = FWP_MATCH_EQUAL;
    c.conditionValue.type = FWP_UINT16;
    c.conditionValue.uint16 = port;
    FWPM_FILTER0 f = {0};
    f.displayData.name = L"kwfp64 filter";
    f.layerKey = layer_connect;
    f.subLayerKey = my_sublayer;
    f.weight.type = FWP_EMPTY;
    f.numFilterConditions = 1;
    f.filterCondition = &c;
    f.action.type = action;
    if (callout)
        f.action.calloutKey = *callout;
    f.rawContext = context;
    UINT64 id = 0;
    return FwpmFilterAdd0(engine, &f, NULL, &id);
}

int main(void)
{
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    for (int p = 47101; p <= 47107; p++)
        listener(p);

    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char *slash = strrchr(path, '\\');
    strcpy(slash ? slash + 1 : path, "synthwfp.sys");
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    SC_HANDLE svc =
        CreateServiceA(scm, "SynthWfp", "Synth WFP callout driver", SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
                       SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, path, NULL, NULL, NULL, NULL, NULL);
    if (!svc)
        svc = OpenServiceA(scm, "SynthWfp", SERVICE_ALL_ACCESS);
    BOOL started = svc && StartServiceA(svc, 0, NULL);
    printf("kwfp start %d err %lu\n", started, started ? 0 : GetLastError());
    dev = CreateFileA("\\\\.\\SynthWfp", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    BOOL got = stats();
    printf("kwfp setup %d bfe %ld inject 0x%lx register 0x%lx id %d open 0x%lx txn 0x%lx sublayer 0x%lx "
           "callout 0x%lx same %ld absent 0x%lx filters 0x%lx 0x%lx commit 0x%lx adds %ld\n",
           got, st.bfe, st.inject, st.reg, st.reg_id != 0, st.open, st.txn, st.sublayer, st.callout,
           st.callout_id, st.absent, st.filter, st.absent_filters, st.commit, st.adds);

    /* the driver blocks 47101, permits 47102 and 47103; 47105 and 47106 meet the unregistered callout's filters */
    int c1 = try_connect(47101), c2 = try_connect(47102), c3 = try_connect(47103), c5 = try_connect(47105),
        c6 = try_connect(47106), c7 = try_connect(47107);
    stats();
    printf("kwfp connect 47101 %d 47102 %d 47103 %d 47105 %d 47106 %d 47107 %d calls %ld\n", c1, c2, c3, c5, c6,
           c7, st.classified);
    printf("kwfp classify layer %ld count %ld protocol %ld addr %d port %ld app %ld pid %d rights %ld context %d "
           "callout %ld filter %ld\n",
           st.layer, st.count, st.protocol, st.remote_ip == 0x7f000001, st.remote_port, st.app,
           st.pid == (LONG)GetCurrentProcessId(), st.rights, st.context == 0x5157, st.callout_seen, st.filter_id);

    /* a program's own filters in a lighter sublayer: they decide what the driver leaves open */
    HANDLE engine = NULL;
    FWPM_SESSION0 session = {0};
    session.flags = FWPM_SESSION_FLAG_DYNAMIC;
    DWORD open = FwpmEngineOpen0(NULL, RPC_C_AUTHN_WINNT, NULL, &session, &engine);
    FWPM_CALLOUT0 *found = NULL;
    DWORD get = FwpmCalloutGetByKey0(engine, &callout_key, &found);
    stats();
    printf("kwfp callout open 0x%lx get 0x%lx id %d\n", open, get, found && (LONG)found->calloutId == st.reg_id);
    if (found)
        FwpmFreeMemory0((void **)&found);
    FWPM_SUBLAYER0 s = {0};
    s.subLayerKey = my_sublayer;
    s.displayData.name = L"kwfp64 sublayer";
    s.weight = 0x10;
    DWORD sa = FwpmSubLayerAdd0(engine, &s, NULL);
    DWORD b2 = add(engine, 47102, FWP_ACTION_BLOCK, NULL, 0), b3 = add(engine, 47103, FWP_ACTION_BLOCK, NULL, 0);
    LONG adds = st.adds;
    DWORD b4 = add(engine, 47104, FWP_ACTION_CALLOUT_TERMINATING, &callout_key, 0xb10c);
    stats();
    printf("kwfp mine 0x%lx 0x%lx 0x%lx 0x%lx notified %ld connect 47102 %d 47103 %d 47104 %d\n", sa, b2, b3, b4,
           st.adds - adds, try_connect(47102), try_connect(47103), try_connect(47104));
    LONG deletes = st.deletes;
    FwpmEngineClose0(engine);
    stats();
    printf("kwfp closed deleted %ld connect 47104 %d\n", st.deletes - deletes, try_connect(47104));

    CloseHandle(dev);
    SERVICE_STATUS ss;
    BOOL stopped = ControlService(svc, SERVICE_CONTROL_STOP, &ss);
    int after = try_connect(47101);
    engine = NULL;
    FwpmEngineOpen0(NULL, RPC_C_AUTHN_WINNT, NULL, NULL, &engine);
    found = NULL;
    get = FwpmCalloutGetByKey0(engine, &callout_key, &found);
    printf("kwfp stopped %d connect 47101 %d callout 0x%lx\n", stopped, after, get);
    FwpmEngineClose0(engine);
    DeleteService(svc);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}
