/* The SMB2 and SMB3 client (MS-SMB2): dialects 2.0.2, 2.1, 3.0 and 3.0.2 over TCP port 445, signed with
   HMAC-SHA256 or AES-CMAC. One request at a time; replies that only say "pending" are waited past. */

#define SMB_PORT 445
#define SMB_TIMEOUT 20000
#define SMB_CHUNK 65536u /* a read or write: one credit */
#define SMB_MAX_MSG (SMB_CHUNK + 1024)

enum {
    SMB2_NEGOTIATE = 0,
    SMB2_SESSION_SETUP = 1,
    SMB2_LOGOFF = 2,
    SMB2_TREE_CONNECT = 3,
    SMB2_TREE_DISCONNECT = 4,
    SMB2_CREATE = 5,
    SMB2_CLOSE = 6,
    SMB2_READ = 8,
    SMB2_WRITE = 9,
    SMB2_QUERY_DIRECTORY = 14,
    SMB2_QUERY_INFO = 16,
    SMB2_SET_INFO = 17,
};

#define ST_OK 0u
#define ST_PENDING 0x103u
#define ST_MORE_PROCESSING 0xc0000016u
#define ST_NO_MORE_FILES 0x80000006u
#define ST_END_OF_FILE 0xc0000011u
#define ST_BUFFER_OVERFLOW 0x80000005u
#define ST_NETWORK_SESSION_EXPIRED 0xc000035cu
#define ST_USER_SESSION_DELETED 0xc0000203u
#define ST_NETWORK_NAME_DELETED 0xc00000c9u
#define ST_FILE_CLOSED 0xc0000128u
#define ST_INVALID_HANDLE 0xc0000008u

#define FLAG_SIGNED 0x8u

struct smb_conn {
    int sock;
    char host[96];
    uint32_t ip;
    uint16_t dialect;
    bool sign; /* every request after sign-in is signed */
    bool guest;
    uint64_t msg_id, session;
    uint32_t tree;
    uint32_t max_read, max_write;
    uint8_t key[16]; /* the session key; for SMB3 the derived signing key */
    uint8_t *buf; /* the last reply, SMB_MAX_MSG bytes */
    uint32_t len;
    uint32_t status;
    char error[120];
};

static int smb_fail(struct smb_conn *c, int err, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(c->error, sizeof(c->error), fmt, ap);
    va_end(ap);
    return err;
}

/* what an NT status means for a file operation */
static int status_err(uint32_t st)
{
    switch (st) {
    case ST_OK:
        return 0;
    case 0xc0000034u: /* OBJECT_NAME_NOT_FOUND */
    case 0xc000003au: /* OBJECT_PATH_NOT_FOUND */
    case 0xc000000fu: /* NO_SUCH_FILE */
    case 0xc00000ccu: /* BAD_NETWORK_NAME */
        return E_NOENT;
    case 0xc0000035u: /* OBJECT_NAME_COLLISION */
        return E_EXIST;
    case 0xc0000022u: /* ACCESS_DENIED */
    case 0xc000006du: /* LOGON_FAILURE */
    case 0xc0000056u: /* DELETE_PENDING */
    case 0xc00000a2u: /* MEDIA_WRITE_PROTECTED */
        return E_PERM;
    case 0xc00000bau: /* FILE_IS_A_DIRECTORY */
        return E_ISDIR;
    case 0xc0000103u: /* NOT_A_DIRECTORY */
        return E_NOTDIR;
    case 0xc0000101u: /* DIRECTORY_NOT_EMPTY */
        return E_NOTEMPTY;
    case 0xc000007fu: /* DISK_FULL */
        return E_NOSPC;
    case 0xc0000043u: /* SHARING_VIOLATION */
        return E_BUSY;
    case 0xc0000033u: /* OBJECT_NAME_INVALID */
        return E_INVAL;
    default:
        return E_IO;
    }
}

static const char *status_text(uint32_t st)
{
    switch (st) {
    case 0xc000006du:
        return "the user name or password is wrong";
    case 0xc0000022u:
        return "access denied";
    case 0xc00000ccu:
        return "there is no such share";
    case 0xc0000072u:
        return "the account is disabled";
    case 0xc0000071u:
        return "the password has expired";
    case 0xc0000225u:
        return "the server does not offer that";
    default:
        return NULL;
    }
}

/* ---- signing ---- */

static void cmac_shift(uint8_t *b)
{
    uint8_t carry = b[0] >> 7;
    for (int i = 0; i < 15; i++)
        b[i] = (uint8_t)(b[i] << 1 | b[i + 1] >> 7);
    b[15] = (uint8_t)(b[15] << 1);
    if (carry)
        b[15] ^= 0x87;
}

/* AES-128-CMAC (RFC 4493) */
static void aes_cmac(const uint8_t key[16], const uint8_t *m, size_t n, uint8_t out[16])
{
    struct aes a;
    aes_init(&a, key, 16);
    uint8_t k1[16] = {0}, x[16] = {0}, last[16];
    aes_encrypt(&a, k1, k1);
    cmac_shift(k1);
    size_t blocks = n ? (n + 15) / 16 : 1;
    bool whole = n && n % 16 == 0;
    for (size_t i = 0; i + 1 < blocks; i++) {
        for (int j = 0; j < 16; j++)
            x[j] ^= m[i * 16 + j];
        aes_encrypt(&a, x, x);
    }
    size_t rest = n - (blocks - 1) * 16;
    memset(last, 0, 16);
    memcpy(last, m + (blocks - 1) * 16, rest);
    if (!whole) {
        last[rest] = 0x80;
        cmac_shift(k1); /* K2 */
    }
    for (int j = 0; j < 16; j++)
        x[j] ^= last[j] ^ k1[j];
    aes_encrypt(&a, x, out);
}

/* SP800-108 in counter mode with HMAC-SHA256, as SMB 3.0 derives its keys */
static void smb3_kdf(const uint8_t key[16], const char *label, size_t ll, const char *ctx, size_t cl, uint8_t out[16])
{
    uint8_t in[64], h[32];
    size_t n = 0;
    put32(in, 0x01000000u); /* i = 1, big-endian */
    n = 4;
    memcpy(in + n, label, ll);
    n += ll;
    in[n++] = 0;
    memcpy(in + n, ctx, cl);
    n += cl;
    put32(in + n, 0x80000000u); /* L = 128, big-endian */
    n += 4;
    hmac(&hash_sha256, key, 16, in, n, h);
    memcpy(out, h, 16);
}

/* the signature of msg as if its signature field were zero (out may be that field) */
static void smb_signature(struct smb_conn *c, uint8_t *msg, size_t n, uint8_t out[16])
{
    uint8_t saved[16], sig[32];
    memcpy(saved, msg + 48, 16);
    memset(msg + 48, 0, 16);
    if (c->dialect >= 0x300)
        aes_cmac(c->key, msg, n, sig);
    else
        hmac(&hash_sha256, c->key, 16, msg, n, sig);
    memcpy(msg + 48, saved, 16);
    memcpy(out, sig, 16);
}

/* ---- the transport ---- */

static int smb_send(struct smb_conn *c, const uint8_t *p, size_t n)
{
    uint64_t start = hal_ticks_ms();
    while (n) {
        long k = net_send(c->sock, p, n);
        if (k == E_AGAIN) {
            if (hal_ticks_ms() - start > SMB_TIMEOUT)
                return smb_fail(c, E_TIMEDOUT, "%s does not answer", c->host);
            net_wait(1);
            continue;
        }
        if (k < 0)
            return smb_fail(c, (int)k, "%s: %s", c->host, err_str((int)k));
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

static int smb_recv_exact(struct smb_conn *c, uint8_t *p, size_t n)
{
    uint64_t start = hal_ticks_ms();
    while (n) {
        long k = net_recv(c->sock, p, n);
        if (k == E_AGAIN) {
            if (hal_ticks_ms() - start > SMB_TIMEOUT)
                return smb_fail(c, E_TIMEDOUT, "%s does not answer", c->host);
            net_wait(1);
            continue;
        }
        if (k <= 0)
            return smb_fail(c, k ? (int)k : E_CONNRESET, "%s closed the connection", c->host);
        p += k;
        n -= (size_t)k;
        start = hal_ticks_ms();
    }
    return 0;
}

/* one reply into c->buf */
static int smb_recv(struct smb_conn *c)
{
    uint8_t nb[4];
    int err = smb_recv_exact(c, nb, 4);
    if (err)
        return err;
    uint32_t n = (uint32_t)nb[1] << 16 | (uint32_t)nb[2] << 8 | nb[3];
    if (nb[0] || n < 64 || n > SMB_MAX_MSG)
        return smb_fail(c, E_IO, "%s: not an SMB2 reply", c->host);
    if ((err = smb_recv_exact(c, c->buf, n)))
        return err;
    if (memcmp(c->buf, "\xfeSMB", 4))
        return smb_fail(c, E_IO, memcmp(c->buf, "\xfdSMB", 4) ? "%s: not an SMB2 reply"
                                                               : "%s wants encryption, which is not supported",
                        c->host);
    c->len = n;
    return 0;
}

/* a request: the 64-byte header is filled in here, the body (n bytes after it) by the caller. The reply's status in
   c->status, its body at c->buf + 64. */
static int smb_call(struct smb_conn *c, int cmd, uint8_t *msg, size_t n)
{
    if (c->sock < 0)
        return smb_fail(c, E_NOTCONN, "not connected to %s", c->host);
    uint8_t *h = msg + 4;
    memset(h, 0, 64);
    memcpy(h, "\xfeSMB", 4);
    put16(h + 4, 64);
    put16(h + 6, c->dialect >= 0x210 ? 1 : 0); /* credit charge */
    put16(h + 12, (uint32_t)cmd);
    put16(h + 14, 64); /* credits asked for */
    uint64_t id = c->msg_id++;
    put64(h + 24, id);
    put32(h + 32, 0xfeff); /* process id */
    put32(h + 36, c->tree);
    put64(h + 40, c->session);
    bool sign = c->sign && cmd != SMB2_NEGOTIATE && cmd != SMB2_SESSION_SETUP;
    if (sign) {
        put32(h + 16, FLAG_SIGNED);
        smb_signature(c, h, 64 + n, h + 48);
    }
    size_t total = 64 + n;
    msg[0] = 0, msg[1] = (uint8_t)(total >> 16), msg[2] = (uint8_t)(total >> 8), msg[3] = (uint8_t)total;
    int err = smb_send(c, msg, total + 4);
    if (err)
        return err;
    for (;;) {
        if ((err = smb_recv(c)))
            return err;
        if (get64(c->buf + 24) != id) /* an oplock break or a late reply: not ours */
            continue;
        c->status = get32(c->buf + 8);
        if (c->status == ST_PENDING && (get32(c->buf + 16) & 2)) /* async interim reply */
            continue;
        break;
    }
    if (sign && (get32(c->buf + 16) & FLAG_SIGNED)) {
        uint8_t want[16];
        smb_signature(c, c->buf, c->len, want);
        if (!crypto_equal(want, c->buf + 48, 16))
            return smb_fail(c, E_IO, "%s: a reply with a wrong signature", c->host);
    }
    return 0;
}

/* the request buffer: 4 bytes of transport, 64 of header, then the body */
#define BODY(msg) ((msg) + 68)

static void smb_disconnect(struct smb_conn *c)
{
    if (c->sock >= 0)
        net_close(c->sock);
    c->sock = -1;
}

static int smb_negotiate(struct smb_conn *c, uint8_t *msg)
{
    static const uint16_t dialects[] = {0x202, 0x210, 0x300, 0x302};
    uint8_t *b = BODY(msg);
    memset(b, 0, 36 + 8);
    put16(b, 36);
    put16(b + 2, ARRAY_SIZE(dialects));
    put16(b + 4, 1);    /* signing enabled */
    /* capabilities: none (no encryption, leases or multichannel) */
    random_bytes(b + 12, 16);
    for (size_t i = 0; i < ARRAY_SIZE(dialects); i++)
        put16(b + 36 + i * 2, dialects[i]);
    int err = smb_call(c, SMB2_NEGOTIATE, msg, 36 + 8);
    if (err)
        return err;
    if (c->status)
        return smb_fail(c, E_IO, "%s refused every SMB2 dialect", c->host);
    const uint8_t *r = c->buf + 64;
    c->dialect = (uint16_t)get16(r + 4);
    if (c->dialect == 0x311 || c->dialect == 0x2ff || c->dialect > 0x302)
        return smb_fail(c, E_IO, "%s chose an unknown dialect %x", c->host, c->dialect);
    c->sign = (get16(r + 2) & 2) != 0; /* the server requires signing */
    c->max_read = MIN(get32(r + 32), SMB_CHUNK);
    c->max_write = MIN(get32(r + 36), SMB_CHUNK);
    if (c->max_read < 4096 || c->max_write < 4096)
        c->max_read = c->max_write = 4096;
    return 0;
}

static int smb_session(struct smb_conn *c, uint8_t *msg, const char *user, const char *password, const char *domain)
{
    uint8_t tok[64], *b = BODY(msg);
    size_t tl = spnego_init(tok, ntlm_negotiate(tok), b + 24);
    memset(b, 0, 24);
    put16(b, 25);
    b[3] = 1; /* signing enabled */
    put16(b + 12, 64 + 24);
    put16(b + 14, (uint32_t)tl);
    int err = smb_call(c, SMB2_SESSION_SETUP, msg, 24 + tl);
    if (err)
        return err;
    if (c->status != ST_MORE_PROCESSING)
        return smb_fail(c, E_PERM, "%s: sign-in refused (%x)", c->host, c->status);
    c->session = get64(c->buf + 40);
    const uint8_t *r = c->buf + 64;
    uint32_t off = get16(r + 4), len = get16(r + 6);
    size_t nl;
    const uint8_t *nm = off + len <= c->len ? ntlm_find(c->buf + off, len, &nl) : NULL;
    struct ntlm_challenge ch;
    if (!nm || !ntlm_parse_challenge(nm, nl, &ch))
        return smb_fail(c, E_IO, "%s does not sign in with NTLM", c->host);
    /* the challenge lives in c->buf, which the next call reuses: keep a copy */
    uint8_t *copy = kmalloc(nl);
    if (!copy)
        return E_NOMEM;
    memcpy(copy, nm, nl);
    ntlm_parse_challenge(copy, nl, &ch);
    uint8_t key[16];
    size_t al = ntlm_authenticate(&ch, user, password, domain, b + 24, 4096, key);
    kfree(copy);
    if (!al)
        return smb_fail(c, E_NOMEM, "sign-in: out of memory");
    al = spnego_resp(b + 24, al);
    memset(b, 0, 24);
    put16(b, 25);
    b[3] = 1;
    put16(b + 12, 64 + 24);
    put16(b + 14, (uint32_t)al);
    if ((err = smb_call(c, SMB2_SESSION_SETUP, msg, 24 + al)))
        return err;
    if (c->status) {
        const char *why = status_text(c->status);
        return why ? smb_fail(c, E_PERM, "%s: %s", c->host, why)
                   : smb_fail(c, E_PERM, "%s: sign-in refused (%x)", c->host, c->status);
    }
    uint32_t flags = get16(c->buf + 64 + 2);
    c->guest = (flags & 3) != 0 || !user[0]; /* a guest or anonymous session: nothing to sign with */
    if (c->guest) {
        if (c->sign && user[0])
            return smb_fail(c, E_PERM, "%s signed us in as a guest but requires signing", c->host);
        c->sign = false;
        return 0;
    }
    if (c->dialect >= 0x300)
        smb3_kdf(key, "SMB2AESCMAC", 12, "SmbSign", 8, c->key);
    else
        memcpy(c->key, key, 16);
    c->sign = true; /* we always sign once we can: the server then cannot be impersonated */
    return 0;
}

static int smb_tree(struct smb_conn *c, uint8_t *msg, const char *share)
{
    char unc[200];
    ksnprintf(unc, sizeof(unc), "\\\\%s\\%s", c->host, share);
    uint8_t *b = BODY(msg);
    memset(b, 0, 8);
    put16(b, 9);
    size_t n = to_utf16(unc, b + 8, 800, false);
    put16(b + 4, 64 + 8);
    put16(b + 6, (uint32_t)n);
    c->tree = 0;
    int err = smb_call(c, SMB2_TREE_CONNECT, msg, 8 + n);
    if (err)
        return err;
    if (c->status) {
        const char *why = status_text(c->status);
        return why ? smb_fail(c, status_err(c->status), "%s: %s", share, why)
                   : smb_fail(c, status_err(c->status), "%s: refused (%x)", share, c->status);
    }
    if (get32(c->buf + 64 + 4) & 0x8000)
        return smb_fail(c, E_PERM, "%s needs encryption, which is not supported", share);
    c->tree = get32(c->buf + 36);
    return 0;
}

/* connect, sign in and open the share */
static int smb_connect(struct smb_conn *c, const char *host, const char *share, const char *user,
                       const char *password, const char *domain)
{
    uint8_t *keep = c->buf;
    memset(c, 0, sizeof(*c));
    c->buf = keep;
    c->sock = -1;
    str_copy(c->host, host, sizeof(c->host));
    uint16_t port = SMB_PORT;
    char *colon = strchr(c->host, ':'); /* server:port, for a server on another port */
    if (colon) {
        port = (uint16_t)str_to_long(colon + 1, NULL, 10);
        *colon = 0;
    }
    if (!c->buf && !(c->buf = kmalloc(SMB_MAX_MSG)))
        return E_NOMEM;
    int err = net_resolve(c->host, &c->ip, 5000);
    if (err)
        return smb_fail(c, err, "%s: no such computer", c->host);
    if ((c->sock = net_socket(NET_TCP)) < 0)
        return smb_fail(c, c->sock, "no socket");
    if ((err = net_connect(c->sock, c->ip, port, 8000))) {
        smb_disconnect(c);
        return smb_fail(c, err, "%s: %s", c->host, err == E_CONNREFUSED ? "file sharing is off" : err_str(err));
    }
    uint8_t *msg = kmalloc(4096 + 128);
    if (!msg)
        return E_NOMEM;
    if (!(err = smb_negotiate(c, msg)) && !(err = smb_session(c, msg, user, password, domain)))
        err = smb_tree(c, msg, share);
    kfree(msg);
    if (err)
        smb_disconnect(c);
    return err;
}

static void smb_logoff(struct smb_conn *c)
{
    uint8_t msg[68 + 8];
    if (c->sock < 0)
        return;
    memset(BODY(msg), 0, 4);
    put16(BODY(msg), 4);
    if (c->tree)
        smb_call(c, SMB2_TREE_DISCONNECT, msg, 4);
    c->tree = 0;
    memset(BODY(msg), 0, 4);
    put16(BODY(msg), 4);
    smb_call(c, SMB2_LOGOFF, msg, 4);
    smb_disconnect(c);
}

/* ---- files ---- */

enum {
    ACC_READ = 0x1, /* also "list directory" */
    ACC_WRITE = 0x2,
    ACC_APPEND = 0x4,
    ACC_READ_EA = 0x8,
    ACC_READ_ATTR = 0x80,
    ACC_WRITE_ATTR = 0x100,
    ACC_DELETE = 0x10000,
    ACC_SYNC = 0x100000,
};

enum { DISP_OPEN = 1, DISP_CREATE = 2, DISP_OPEN_IF = 3, DISP_OVERWRITE_IF = 5 };
enum { OPT_DIRECTORY = 0x1, OPT_NON_DIRECTORY = 0x40, OPT_DELETE_ON_CLOSE = 0x1000 };

struct smb_info {
    bool dir;
    uint64_t size;
    uint32_t mtime;
};

/* "Docs/a.txt" as "Docs\a.txt" in UTF-16 */
static size_t smb_name(const char *path, uint8_t *out, size_t cap)
{
    while (*path == '/')
        path++;
    size_t n = to_utf16(path, out, cap, false);
    for (size_t i = 0; i + 1 < n; i += 2)
        if (out[i] == '/' && !out[i + 1])
            out[i] = '\\';
    return n;
}

static int smb_create(struct smb_conn *c, const char *path, uint32_t access, uint32_t disp, uint32_t opts,
                      uint8_t fid[16], struct smb_info *info)
{
    uint8_t msg[68 + 56 + 1024];
    uint8_t *b = BODY(msg);
    memset(b, 0, 56);
    put16(b, 57);
    put32(b + 4, 2); /* impersonation */
    put32(b + 24, access);
    put32(b + 28, opts & OPT_DIRECTORY ? 0x10 : 0x80); /* attributes: directory or normal */
    put32(b + 32, 7); /* share read, write and delete */
    put32(b + 36, disp);
    put32(b + 40, opts);
    size_t n = smb_name(path, b + 56, 1000);
    put16(b + 44, 64 + 56);
    put16(b + 46, (uint32_t)n);
    if (!n)
        b[56] = 0; /* the root: an empty name, but the buffer has a byte */
    int err = smb_call(c, SMB2_CREATE, msg, 56 + (n ? n : 1));
    if (err)
        return err;
    if (c->status)
        return status_err(c->status);
    const uint8_t *r = c->buf + 64;
    memcpy(fid, r + 64, 16);
    if (info) {
        info->mtime = unix_of(get64(r + 24));
        info->size = get64(r + 48);
        info->dir = (get32(r + 56) & 0x10) != 0;
    }
    return 0;
}

static int smb_close(struct smb_conn *c, const uint8_t fid[16])
{
    uint8_t msg[68 + 24];
    uint8_t *b = BODY(msg);
    memset(b, 0, 24);
    put16(b, 24);
    memcpy(b + 8, fid, 16);
    int err = smb_call(c, SMB2_CLOSE, msg, 24);
    return err ? err : status_err(c->status);
}

/* up to n bytes at off; the count read (0 at the end) */
static long smb_read(struct smb_conn *c, const uint8_t fid[16], uint64_t off, void *buf, size_t n)
{
    uint8_t msg[68 + 49];
    uint8_t *b = BODY(msg);
    size_t done = 0;
    while (done < n) {
        uint32_t want = (uint32_t)MIN(n - done, (size_t)c->max_read);
        memset(b, 0, 49);
        put16(b, 49);
        b[2] = 0x50;
        put32(b + 4, want);
        put64(b + 8, off + done);
        memcpy(b + 16, fid, 16);
        int err = smb_call(c, SMB2_READ, msg, 49);
        if (err)
            return err;
        if (c->status == ST_END_OF_FILE)
            break;
        if (c->status)
            return status_err(c->status);
        const uint8_t *r = c->buf + 64;
        uint32_t at = r[2], got = get32(r + 4);
        if (at + got > c->len || got > want)
            return E_IO;
        memcpy((uint8_t *)buf + done, c->buf + at, got);
        done += got;
        if (got < want)
            break;
    }
    return (long)done;
}

static long smb_write(struct smb_conn *c, const uint8_t fid[16], uint64_t off, const void *buf, size_t n)
{
    uint8_t *msg = kmalloc(68 + 48 + SMB_CHUNK);
    if (!msg)
        return E_NOMEM;
    uint8_t *b = BODY(msg);
    size_t done = 0;
    long result = 0;
    while (done < n) {
        uint32_t chunk = (uint32_t)MIN(n - done, (size_t)c->max_write);
        memset(b, 0, 48);
        put16(b, 49);
        put16(b + 2, 64 + 48);
        put32(b + 4, chunk);
        put64(b + 8, off + done);
        memcpy(b + 16, fid, 16);
        memcpy(b + 48, (const uint8_t *)buf + done, chunk);
        int err = smb_call(c, SMB2_WRITE, msg, 48 + chunk);
        if (!err && c->status)
            err = status_err(c->status);
        if (err) {
            result = err;
            break;
        }
        uint32_t wrote = get32(c->buf + 64 + 4);
        done += wrote;
        if (!wrote) {
            result = E_IO;
            break;
        }
    }
    kfree(msg);
    return result < 0 ? result : (long)done;
}

static int smb_set_info(struct smb_conn *c, const uint8_t fid[16], int cls, const uint8_t *data, size_t n)
{
    uint8_t msg[68 + 32 + 1100];
    uint8_t *b = BODY(msg);
    memset(b, 0, 32);
    put16(b, 33);
    b[2] = 1; /* file information */
    b[3] = (uint8_t)cls;
    put32(b + 4, (uint32_t)n);
    put16(b + 8, 64 + 32);
    memcpy(b + 16, fid, 16);
    memcpy(b + 32, data, n);
    int err = smb_call(c, SMB2_SET_INFO, msg, 32 + n);
    return err ? err : status_err(c->status);
}

static int smb_set_size(struct smb_conn *c, const uint8_t fid[16], uint64_t size)
{
    uint8_t v[8];
    put64(v, size);
    return smb_set_info(c, fid, 20, v, 8); /* FileEndOfFileInformation */
}

static int smb_rename(struct smb_conn *c, const char *from, const char *to)
{
    uint8_t fid[16], info[20 + 1024];
    int err = smb_create(c, from, ACC_DELETE | ACC_READ_ATTR | ACC_SYNC, DISP_OPEN, 0, fid, NULL);
    if (err)
        return err;
    memset(info, 0, 20);
    info[0] = 1; /* replace an existing one */
    size_t n = smb_name(to, info + 20, 1024);
    put32(info + 16, (uint32_t)n);
    err = smb_set_info(c, fid, 10, info, 20 + n); /* FileRenameInformation */
    smb_close(c, fid);
    return err;
}

static int smb_delete(struct smb_conn *c, const char *path)
{
    uint8_t fid[16];
    int err = smb_create(c, path, ACC_DELETE | ACC_READ_ATTR, DISP_OPEN, OPT_DELETE_ON_CLOSE, fid, NULL);
    if (err)
        return err;
    return smb_close(c, fid);
}

/* the entries of a folder; fn gets each (not . and ..) */
static int smb_list(struct smb_conn *c, const char *path, void (*fn)(void *ctx, const char *name,
                                                                     const struct smb_info *i), void *ctx)
{
    uint8_t fid[16];
    int err = smb_create(c, path, ACC_READ | ACC_READ_ATTR | ACC_SYNC, DISP_OPEN, OPT_DIRECTORY, fid, NULL);
    if (err)
        return err;
    uint8_t msg[68 + 40];
    for (bool first = true;; first = false) {
        uint8_t *b = BODY(msg);
        memset(b, 0, 40);
        put16(b, 33);
        b[2] = 1; /* FileDirectoryInformation */
        b[3] = first ? 1 : 0; /* restart */
        memcpy(b + 8, fid, 16);
        put16(b + 24, 64 + 32);
        put16(b + 26, 2);
        put32(b + 28, SMB_CHUNK - 256);
        b[32] = '*', b[33] = 0;
        if ((err = smb_call(c, SMB2_QUERY_DIRECTORY, msg, 34)))
            return err;
        if (c->status == ST_NO_MORE_FILES)
            break;
        if (c->status) {
            err = status_err(c->status);
            break;
        }
        const uint8_t *r = c->buf + 64;
        uint32_t off = get16(r + 2), len = get32(r + 4);
        if (off + len > c->len)
            break;
        const uint8_t *p = c->buf + off, *end = p + len;
        while (p + 64 <= end) {
            uint32_t next = get32(p), nl = get32(p + 60);
            if (p + 64 + nl > end)
                break;
            char name[NAME_MAX_LEN];
            from_utf16(p + 64, nl, name, sizeof(name));
            if (strcmp(name, ".") && strcmp(name, "..")) {
                struct smb_info i = {(get32(p + 56) & 0x10) != 0, get64(p + 40), unix_of(get64(p + 24))};
                fn(ctx, name, &i);
            }
            if (!next)
                break;
            p += next;
        }
    }
    smb_close(c, fid);
    return err;
}

/* total and free bytes of the share */
static int smb_space(struct smb_conn *c, uint64_t *total, uint64_t *avail)
{
    uint8_t fid[16];
    int err = smb_create(c, "", ACC_READ_ATTR | ACC_SYNC, DISP_OPEN, OPT_DIRECTORY, fid, NULL);
    if (err)
        return err;
    uint8_t msg[68 + 41];
    uint8_t *b = BODY(msg);
    memset(b, 0, 40);
    put16(b, 41);
    b[2] = 2; /* file system information */
    b[3] = 7; /* FileFsFullSizeInformation */
    put32(b + 4, 32);
    memcpy(b + 24, fid, 16);
    b[40] = 0;
    if (!(err = smb_call(c, SMB2_QUERY_INFO, msg, 41)) && !(err = status_err(c->status))) {
        const uint8_t *r = c->buf + 64;
        uint32_t off = get16(r + 2);
        if (off + 32 > c->len)
            err = E_IO;
        else {
            const uint8_t *p = c->buf + off;
            uint64_t unit = (uint64_t)get32(p + 24) * get32(p + 28);
            *total = get64(p) * unit;
            *avail = get64(p + 8) * unit;
        }
    }
    smb_close(c, fid);
    return err;
}
