#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <initguid.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <iphlpapi.h>
#include <winternl.h>

typedef NTSTATUS(NTAPI *create_fn)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG,
                                   ULONG, ULONG, ULONG, PVOID, ULONG);
typedef NTSTATUS(NTAPI *ioctl_fn)(HANDLE, HANDLE, PVOID, PVOID, PIO_STATUS_BLOCK, ULONG, PVOID, ULONG, PVOID, ULONG);

/* mio (tokio) waits for sockets through \Device\Afd and IOCTL_AFD_POLL completed on a port */
static int afd_poll(SOCKET s)
{
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    create_fn create = (create_fn)(void *)GetProcAddress(nt, "NtCreateFile");
    ioctl_fn ioctl = (ioctl_fn)(void *)GetProcAddress(nt, "NtDeviceIoControlFile");
    UNICODE_STRING name = {30, 32, L"\\Device\\Afd\\Mio"};
    OBJECT_ATTRIBUTES oa = {.Length = sizeof(oa), .ObjectName = &name};
    IO_STATUS_BLOCK iosb;
    HANDLE afd = NULL;
    if (!create || !ioctl || create(&afd, SYNCHRONIZE, &oa, &iosb, NULL, 0, 3, 1, 0, NULL, 0) != 0)
        return 0;
    HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
    CreateIoCompletionPort(afd, port, 7, 0);
    struct {
        LONGLONG timeout;
        ULONG count, exclusive;
        struct {
            ULONGLONG socket;
            ULONG events, status;
        } h[1];
    } info = {INT64_MAX, 1, 0, {{(ULONGLONG)s, 1, 0}}};
    IO_STATUS_BLOCK pio;
    NTSTATUS st = ioctl(afd, NULL, NULL, &pio, &pio, 0x12024, &info, sizeof(info), &info, sizeof(info));
    DWORD bytes = 0;
    ULONG_PTR key = 0;
    OVERLAPPED *ov = NULL;
    BOOL got = GetQueuedCompletionStatus(port, &bytes, &key, &ov, 2000);
    CloseHandle(port);
    CloseHandle(afd);
    return st == 0x103 && got && key == 7 && ov == (OVERLAPPED *)&pio && (info.h[0].events & 1) ? 1 : 2;
}

/* Steam's client accepts its interface's connections with AcceptEx on a port, then looks up in the TCP table which
   process is at the other end, and lets only its own web helper in */
static void accept_ex(void)
{
    SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP), conn = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    SOCKET c = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in a = {0}, mine = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int len = sizeof(a);
    bind(srv, (struct sockaddr *)&a, sizeof(a));
    listen(srv, 4);
    getsockname(srv, (struct sockaddr *)&a, &len);
    HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
    CreateIoCompletionPort((HANDLE)srv, port, 5, 0);

    LPFN_ACCEPTEX accept_fn = NULL;
    LPFN_GETACCEPTEXSOCKADDRS addresses = NULL;
    GUID accept_id = WSAID_ACCEPTEX, addresses_id = WSAID_GETACCEPTEXSOCKADDRS;
    DWORD n = 0;
    WSAIoctl(srv, SIO_GET_EXTENSION_FUNCTION_POINTER, &accept_id, sizeof(accept_id), &accept_fn, sizeof(accept_fn),
             &n, NULL, NULL);
    WSAIoctl(srv, SIO_GET_EXTENSION_FUNCTION_POINTER, &addresses_id, sizeof(addresses_id), &addresses,
             sizeof(addresses), &n, NULL, NULL);
    if (!accept_fn || !addresses) {
        printf("sock6 acceptex missing\n");
        return;
    }
    static char buf[4 + 2 * (sizeof(struct sockaddr_in) + 16)];
    static OVERLAPPED ov;
    DWORD got = 0, room = sizeof(struct sockaddr_in) + 16;
    BOOL now = accept_fn(srv, conn, buf, 4, room, room, &got, &ov);
    int pending = !now && WSAGetLastError() == WSA_IO_PENDING;

    connect(c, (struct sockaddr *)&a, sizeof(a));
    send(c, "ping", 4, 0);
    ULONG_PTR key = 0;
    OVERLAPPED *done = NULL;
    DWORD bytes = 0;
    int completed = GetQueuedCompletionStatus(port, &bytes, &key, &done, 3000) && key == 5 && done == &ov;

    struct sockaddr_in *local = NULL, *remote = NULL;
    int local_len = 0, remote_len = 0;
    addresses(buf, 4, room, room, (struct sockaddr **)&local, &local_len, (struct sockaddr **)&remote, &remote_len);
    len = sizeof(mine);
    getsockname(c, (struct sockaddr *)&mine, &len);
    int named = remote && local && remote->sin_port == mine.sin_port && local->sin_port == a.sin_port;

    char back[8] = "";
    send(conn, "pong", 4, 0);
    int back_n = recv(c, back, 4, 0);

    typedef DWORD(WINAPI * table_fn)(PVOID, PDWORD, BOOL, ULONG, TCP_TABLE_CLASS, ULONG);
    table_fn table = (table_fn)(void *)GetProcAddress(LoadLibraryA("iphlpapi.dll"), "GetExtendedTcpTable");
    static DWORD rows[1024];
    DWORD size = sizeof(rows);
    int owned = 0;
    if (table && !table(rows, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0)) {
        const MIB_TCPTABLE_OWNER_PID *t = (const MIB_TCPTABLE_OWNER_PID *)rows;
        for (DWORD i = 0; i < t->dwNumEntries; i++)
            if ((USHORT)t->table[i].dwLocalPort == mine.sin_port &&
                (USHORT)t->table[i].dwRemotePort == a.sin_port)
                owned = t->table[i].dwOwningPid == GetCurrentProcessId();
    }
    printf("sock6 acceptex pending=%d completed=%d data=%.*s named=%d back=%.*s owner=%d\n", pending, completed,
           (int)bytes, buf, named, back_n > 0 ? back_n : 0, back, owned);
    closesocket(conn);
    closesocket(c);
    closesocket(srv);
    CloseHandle(port);
}

/* Steam's interface talks to its client over an IPv6 loopback socket */
int main(void)
{
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET srv = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in6 a = {0};
    a.sin6_family = AF_INET6;
    inet_pton(AF_INET6, "::1", &a.sin6_addr);
    int v6only = 0;
    setsockopt(srv, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&v6only, sizeof(v6only));
    int ok = bind(srv, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(srv, 1) == 0;
    int len = sizeof(a);
    getsockname(srv, (struct sockaddr *)&a, &len);
    SOCKET c = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    ok = ok && connect(c, (struct sockaddr *)&a, sizeof(a)) == 0;
    struct sockaddr_in6 peer;
    int plen = sizeof(peer);
    SOCKET s = accept(srv, (struct sockaddr *)&peer, &plen);
    char buf[8] = "", text[64] = "";
    send(c, "hi6", 3, 0);
    int afd = afd_poll(s);
    int n = recv(s, buf, sizeof(buf), 0);
    inet_ntop(AF_INET6, &peer.sin6_addr, text, sizeof(text));
    printf("sock6 ok=%d family=%d len=%d port=%d recv=%.*s peer=%s afd=%d\n", ok, a.sin6_family, len, ntohs(a.sin6_port) != 0,
           n > 0 ? n : 0, buf, text, afd);
    closesocket(s);
    closesocket(c);
    closesocket(srv);
    accept_ex();
    return 0;
}
