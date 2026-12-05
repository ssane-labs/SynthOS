/* The shares of a computer: NetShareEnumAll (MS-SRVS) over the \PIPE\srvsvc named pipe, DCE/RPC with NDR. */

struct share_entry {
    char name[80];
    char remark[80];
    uint32_t type; /* 0 disk, 1 printer, 3 IPC; 0x80000000 hidden ($) */
};

static const uint8_t srvsvc_uuid[16] = {0xc8, 0x4f, 0x32, 0x4b, 0x70, 0x16, 0xd3, 0x01,
                                        0x12, 0x78, 0x5a, 0x47, 0xbf, 0x6e, 0xe1, 0x88};
static const uint8_t ndr_uuid[16] = {0x04, 0x5d, 0x88, 0x8a, 0xeb, 0x1c, 0xc9, 0x11,
                                     0x9f, 0xe8, 0x08, 0x00, 0x2b, 0x10, 0x48, 0x60};

static size_t rpc_header(uint8_t *p, int type, size_t len, uint32_t call)
{
    memset(p, 0, 16);
    p[0] = 5;
    p[2] = (uint8_t)type;
    p[3] = 3; /* first and last fragment */
    p[4] = 0x10; /* little-endian, ASCII, IEEE */
    put16(p + 8, (uint32_t)len);
    put32(p + 12, call);
    return 16;
}

/* a string the NDR way: max count, offset, count, UTF-16 with the NUL, padded to 4 */
static size_t ndr_string(uint8_t *p, const char *s)
{
    size_t n = to_utf16(s, p + 12, 400, false);
    p[12 + n] = p[13 + n] = 0;
    n += 2;
    put32(p, (uint32_t)(n / 2));
    put32(p + 4, 0);
    put32(p + 8, (uint32_t)(n / 2));
    size_t at = 12 + n;
    while (at & 3)
        p[at++] = 0;
    return at;
}

/* a string out of a reply, or NULL past its end */
static const uint8_t *ndr_get_string(const uint8_t *p, const uint8_t *end, char *out, size_t cap)
{
    if (p + 12 > end)
        return NULL;
    uint32_t count = get32(p + 8);
    if (count > 4096 || p + 12 + count * 2 > end)
        return NULL;
    from_utf16(p + 12, count * 2 - (count ? 2 : 0), out, cap);
    size_t at = 12 + count * 2;
    while (at & 3)
        at++;
    return p + at;
}

/* write a PDU to the pipe and read the whole answer into *out (kmalloc'd) */
static int rpc_call(struct smb_conn *c, const uint8_t fid[16], const uint8_t *pdu, size_t n, uint8_t **out,
                    size_t *len)
{
    long k = smb_write(c, fid, 0, pdu, n);
    if (k < 0)
        return (int)k;
    size_t cap = 8192, have = 0;
    uint8_t *buf = kmalloc(cap);
    if (!buf)
        return E_NOMEM;
    for (;;) {
        if (have + 4280 > cap) {
            uint8_t *bigger = krealloc(buf, cap * 2);
            if (!bigger) {
                kfree(buf);
                return E_NOMEM;
            }
            buf = bigger, cap *= 2;
        }
        k = smb_read(c, fid, 0, buf + have, 4280);
        if (k < 0 && c->status != ST_BUFFER_OVERFLOW) {
            kfree(buf);
            return (int)k;
        }
        if (c->status == ST_BUFFER_OVERFLOW) { /* the reply is longer than we asked: the rest comes next */
            const uint8_t *r = c->buf + 64;
            uint32_t at = r[2], got = get32(r + 4);
            if (at + got > c->len || got > 4280) {
                kfree(buf);
                return E_IO;
            }
            memcpy(buf + have, c->buf + at, got);
            have += got;
            continue;
        }
        have += (size_t)k;
        if (have < 16 || have >= get16(buf + 8))
            break;
    }
    *out = buf;
    *len = have;
    return 0;
}

/* the shares of the computer c is signed in to (on its IPC$ share); the count, or an error */
static int rpc_shares(struct smb_conn *c, struct share_entry *out, int max)
{
    uint8_t fid[16], pdu[600], *reply = NULL;
    size_t rl;
    int err = smb_create(c, "srvsvc", 0x12019f, DISP_OPEN, 0, fid, NULL);
    if (err)
        return smb_fail(c, err, "%s does not list its shares", c->host);
    /* bind to srvsvc 3.0 with NDR */
    size_t n = 16;
    put16(pdu + n, 4280), put16(pdu + n + 2, 4280), put32(pdu + n + 4, 0);
    n += 8;
    put32(pdu + n, 1); /* one context */
    n += 4;
    put16(pdu + n, 0), put16(pdu + n + 2, 1);
    memcpy(pdu + n + 4, srvsvc_uuid, 16);
    put32(pdu + n + 20, 3);
    memcpy(pdu + n + 24, ndr_uuid, 16);
    put32(pdu + n + 40, 2);
    n += 44;
    rpc_header(pdu, 11, n, 1);
    if ((err = rpc_call(c, fid, pdu, n, &reply, &rl)))
        goto out;
    if (rl < 16 || reply[2] != 12) { /* bind_ack */
        err = smb_fail(c, E_IO, "%s refused the share list", c->host);
        goto out;
    }
    kfree(reply);
    reply = NULL;
    /* NetShareEnumAll(\\host, level 1, all of it) */
    n = 24;
    put32(pdu + n, 0x20000); /* the server name: a pointer */
    n += 4;
    char server[120];
    ksnprintf(server, sizeof(server), "\\\\%s", c->host);
    n += ndr_string(pdu + n, server);
    put32(pdu + n, 1), put32(pdu + n + 4, 1), put32(pdu + n + 8, 0x20004); /* level 1, its container */
    put32(pdu + n + 12, 0), put32(pdu + n + 16, 0);                       /* no entries, a null buffer */
    put32(pdu + n + 20, 0xffffffffu);                                    /* any length */
    put32(pdu + n + 24, 0x20008), put32(pdu + n + 28, 0);                /* resume handle */
    n += 32;
    rpc_header(pdu, 0, n, 2);
    put32(pdu + 16, (uint32_t)(n - 24)); /* alloc hint */
    put16(pdu + 20, 0), put16(pdu + 22, 15); /* context 0, opnum 15 */
    if ((err = rpc_call(c, fid, pdu, n, &reply, &rl)))
        goto out;
    if (rl < 24 || reply[2] != 2) {
        err = smb_fail(c, E_IO, "%s refused the share list", c->host);
        goto out;
    }
    const uint8_t *p = reply + 24, *end = reply + rl;
    if (p + 24 > end) {
        err = E_IO;
        goto out;
    }
    uint32_t count = get32(p + 12);
    p += 20; /* level, union level, container pointer, count, array pointer */
    if (!count || get32(p - 4) == 0) {
        err = 0;
        goto out;
    }
    p += 4; /* the array's max count */
    if (count > 1000 || p + count * 12 > end) {
        err = E_IO;
        goto out;
    }
    const uint8_t *fixed = p;
    p += count * 12;
    int got = 0;
    for (uint32_t i = 0; i < count && p; i++) {
        struct share_entry e = {0};
        e.type = get32(fixed + i * 12 + 4);
        if (get32(fixed + i * 12))
            p = ndr_get_string(p, end, e.name, sizeof(e.name));
        if (p && get32(fixed + i * 12 + 8))
            p = ndr_get_string(p, end, e.remark, sizeof(e.remark));
        if (p && got < max)
            out[got++] = e;
    }
    err = got;
out:
    kfree(reply);
    smb_close(c, fid);
    return err;
}
