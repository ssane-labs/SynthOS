#!/usr/bin/env python3
"""A small SMB2/SMB3 file server for the tests of the smb module: NTLMv2 sign-in (alice / wonderland), signing
checked both ways (AES-CMAC on SMB 3.0.2 on the first port, HMAC-SHA256 on SMB 2.1 on the second), the share
"public" backed by a temporary folder, and the share list over \\PIPE\\srvsvc.

    smbserver.py <port>        listens on port (3.0.2) and port + 1 (2.1)
"""
import hashlib
import hmac
import os
import socket
import struct
import sys
import tempfile
import threading
import time

from cryptography.hazmat.primitives.cmac import CMAC
from cryptography.hazmat.primitives.ciphers import algorithms

USER, PASSWORD, DOMAIN = "alice", "wonderland", "WORKGROUP"
ROOT = tempfile.mkdtemp(prefix="smbtest")
SHARES = {"public": ROOT}


def md4(data):
    def rol(x, n):
        return ((x << n) | (x >> (32 - n))) & 0xffffffff
    msg = bytearray(data) + b"\x80"
    while len(msg) % 64 != 56:
        msg.append(0)
    msg += struct.pack("<Q", len(data) * 8)
    h = [0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476]
    for off in range(0, len(msg), 64):
        x = struct.unpack("<16I", msg[off:off + 64])
        a, b, c, d = h
        for i in range(16):
            a, b, c, d = d, rol((a + ((b & c) | (~b & d)) + x[i]) & 0xffffffff, (3, 7, 11, 19)[i % 4]), b, c
        for i in range(16):
            k = (i % 4) * 4 + i // 4
            a, b, c, d = d, rol((a + ((b & c) | (b & d) | (c & d)) + x[k] + 0x5a827999) & 0xffffffff,
                                (3, 5, 9, 13)[i % 4]), b, c
        order = (0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15)
        for i in range(16):
            a, b, c, d = d, rol((a + (b ^ c ^ d) + x[order[i]] + 0x6ed9eba1) & 0xffffffff, (3, 9, 11, 15)[i % 4]), b, c
        h = [(v + w) & 0xffffffff for v, w in zip(h, (a, b, c, d))]
    return struct.pack("<4I", *h)


def kdf(key, label, context):
    return hmac.new(key, struct.pack(">I", 1) + label + b"\0" + context + struct.pack(">I", 128),
                    hashlib.sha256).digest()[:16]


def cmac(key, data):
    c = CMAC(algorithms.AES(key))
    c.update(data)
    return c.finalize()


def filetime(t):
    return int((t + 11644473600) * 10000000)


def u16(s):
    return s.encode("utf-16-le")


ST_OK, ST_MORE, ST_LOGON, ST_DENIED = 0, 0xc0000016, 0xc000006d, 0xc0000022
ST_NOT_FOUND, ST_PATH_NOT_FOUND, ST_COLLISION, ST_NO_MORE = 0xc0000034, 0xc000003a, 0xc0000035, 0x80000006
ST_EOF, ST_BAD_SHARE, ST_NOT_EMPTY, ST_IS_DIR, ST_NOT_DIR = 0xc0000011, 0xc00000cc, 0xc0000101, 0xc00000ba, 0xc0000103
ST_INVALID = 0xc000000d


class Open:
    def __init__(self, path, is_dir, pipe=False):
        self.path, self.is_dir, self.pipe = path, is_dir, pipe
        self.delete = False
        self.listed = False
        self.reply = b""


class Session:
    def __init__(self, sock, dialect):
        self.sock, self.dialect = sock, dialect
        self.session_id = 0x1000 + int.from_bytes(os.urandom(2), "little")
        self.key = None
        self.trees = {}
        self.opens = {}
        self.next_fid = 1
        self.challenge = os.urandom(8)
        self.last_tree = 0

    def recv_exact(self, n):
        data = b""
        while len(data) < n:
            part = self.sock.recv(n - len(data))
            if not part:
                raise ConnectionError
            data += part
        return data

    def sign(self, msg):
        if self.dialect >= 0x300:
            return cmac(self.key, msg)
        return hmac.new(self.key, msg, hashlib.sha256).digest()[:16]

    def run(self):
        while True:
            head = self.recv_exact(4)
            msg = self.recv_exact(int.from_bytes(head[1:], "big"))
            cmd, flags = struct.unpack_from("<H", msg, 12)[0], struct.unpack_from("<I", msg, 16)[0]
            if self.key and cmd not in (0, 1):
                if not flags & 8:
                    raise ConnectionError("an unsigned request after sign-in")
                want = self.sign(msg[:48] + b"\0" * 16 + msg[64:])
                if want != msg[48:64]:
                    raise ConnectionError("a request with a wrong signature")
            status, body = self.handle(cmd, msg)
            self.reply(msg, cmd, status, body)

    def reply(self, req, cmd, status, body):
        mid = struct.unpack_from("<Q", req, 24)[0]
        tree = struct.unpack_from("<I", req, 36)[0]
        if cmd == 3 and status == ST_OK:
            tree = self.last_tree
        flags = 1
        sid = self.session_id if cmd not in (0,) else 0
        hdr = bytearray(struct.pack("<4sHHIHHIIQIIQ16s", b"\xfeSMB", 64, 1, status, cmd, 64, flags, 0, mid, 0xfeff,
                                    tree, sid, b"\0" * 16))
        msg = bytes(hdr) + body
        if self.key and cmd != 0 and (cmd != 1 or status == ST_OK):
            hdr[16] |= 8
            msg = bytes(hdr) + body
            msg = msg[:48] + self.sign(msg) + msg[64:]
        self.sock.sendall(struct.pack(">I", len(msg)) + msg)

    def negotiate_body(self):
        d = self.dialect
        now = filetime(time.time())
        return struct.pack("<HHHH16sIIIIQQHHI", 65, 3, d, 0, b"synthos-test-srv", 0, 1 << 20, 1 << 16, 1 << 16,
                           now, 0, 128, 0, 0) + b"\0"

    def handle(self, cmd, m):
        b = m[64:]
        if cmd == 0:  # NEGOTIATE
            count = struct.unpack_from("<H", b, 2)[0]
            offered = struct.unpack_from("<%dH" % count, b, 36)
            if self.dialect not in offered:
                return ST_INVALID, struct.pack("<HH", 9, 0) + b"\0" * 5
            return ST_OK, self.negotiate_body()
        if cmd == 1:  # SESSION_SETUP
            off, n = struct.unpack_from("<HH", b, 12)
            token = m[off:off + n]
            i = token.find(b"NTLMSSP\0")
            if i < 0:
                return ST_LOGON, struct.pack("<HHHH", 9, 0, 0, 0) + b"\0"
            ntlm = token[i:]
            kind = struct.unpack_from("<I", ntlm, 8)[0]
            if kind == 1:
                info = struct.pack("<HH", 2, len(u16(DOMAIN))) + u16(DOMAIN) + struct.pack("<HH", 1, 8) + \
                    u16("TEST") + struct.pack("<HHQ", 7, 8, filetime(time.time())) + b"\0\0\0\0"
                chal = b"NTLMSSP\0" + struct.pack("<IHHI", 2, len(u16(DOMAIN)), len(u16(DOMAIN)), 56) + \
                    struct.pack("<I", 0xe2898215) + self.challenge + b"\0" * 8 + \
                    struct.pack("<HHI", len(info), len(info), 56 + len(u16(DOMAIN))) + b"\x06\x01\xb1\x1d\0\0\0\x0f"
                chal += u16(DOMAIN) + info
                body = struct.pack("<HHHH", 9, 0, 72, len(chal)) + chal
                return ST_MORE, body
            if kind != 3:
                return ST_LOGON, struct.pack("<HHHH", 9, 0, 0, 0) + b"\0"

            def field(at):
                ln, _, o = struct.unpack_from("<HHI", ntlm, at)
                return ntlm[o:o + ln]
            nt, dom, user = field(20), field(28), field(36)
            user = user.decode("utf-16-le")
            if not user:  # anonymous: a guest
                return ST_OK, struct.pack("<HHHH", 9, 1, 0, 0)
            nt_hash = md4(u16(PASSWORD))
            v2 = hmac.new(nt_hash, u16(user.upper()) + dom, hashlib.md5).digest()
            proof = hmac.new(v2, self.challenge + nt[16:], hashlib.md5).digest()
            if user.lower() != USER or proof != nt[:16]:
                return ST_LOGON, struct.pack("<HHHH", 9, 0, 0, 0) + b"\0"
            base = hmac.new(v2, proof, hashlib.md5).digest()
            self.key = kdf(base, b"SMB2AESCMAC\0", b"SmbSign\0") if self.dialect >= 0x300 else base
            return ST_OK, struct.pack("<HHHH", 9, 0, 0, 0)
        if cmd == 2:  # LOGOFF
            return ST_OK, struct.pack("<HH", 4, 0)
        if cmd == 3:  # TREE_CONNECT
            off, n = struct.unpack_from("<HH", b, 4)
            path = m[off:off + n].decode("utf-16-le")
            name = path.split("\\")[-1].lower()
            if name == "ipc$":
                tid = self.last_tree = 2
                self.trees[tid] = None
                return ST_OK, struct.pack("<HBBIII", 16, 2, 0, 0, 0, 0x1f01ff)
            if name not in SHARES:
                return ST_BAD_SHARE, struct.pack("<HH", 9, 0) + b"\0"
            tid = self.last_tree = 1
            self.trees[tid] = SHARES[name]
            return ST_OK, struct.pack("<HBBIII", 16, 1, 0, 0, 0, 0x1f01ff)
        tid = struct.unpack_from("<I", m, 36)[0]
        if cmd == 4:  # TREE_DISCONNECT
            return ST_OK, struct.pack("<HH", 4, 0)
        root = self.trees.get(tid, "missing")
        if root == "missing":
            return 0xc00000c9, struct.pack("<HH", 9, 0) + b"\0"
        if cmd == 5:
            return self.create(root, m, b)
        fid = None
        if cmd in (6, 8, 9, 14, 16, 17):
            at = {6: 8, 8: 16, 9: 16, 14: 8, 16: 24, 17: 16}[cmd]
            fid = struct.unpack_from("<Q", b, at)[0]
            if fid not in self.opens:
                return 0xc0000128, struct.pack("<HH", 9, 0) + b"\0"
            o = self.opens[fid]
        if cmd == 6:  # CLOSE
            del self.opens[fid]
            if o.delete:
                try:
                    if o.is_dir:
                        os.rmdir(o.path)
                    else:
                        os.unlink(o.path)
                except OSError:
                    pass
            return ST_OK, struct.pack("<HHI", 60, 0, 0) + b"\0" * 52
        if cmd == 8:  # READ
            n, off = struct.unpack_from("<IQ", b, 4)
            if o.pipe:
                data, o.reply = o.reply[:n], o.reply[n:]
                status = 0x80000005 if o.reply else ST_OK
            else:
                with open(o.path, "rb") as f:
                    f.seek(off)
                    data = f.read(n)
                status = ST_OK
                if not data:
                    return ST_EOF, struct.pack("<HH", 9, 0) + b"\0"
            return status, struct.pack("<HBBII4x", 17, 80, 0, len(data), 0) + data
        if cmd == 9:  # WRITE
            doff, n, off = struct.unpack_from("<HIQ", b, 2)
            data = m[doff:doff + n]
            if o.pipe:
                o.reply = self.rpc(data)
            else:
                with open(o.path, "r+b") as f:
                    f.seek(off)
                    f.write(data)
            return ST_OK, struct.pack("<HHIIHH", 17, 0, n, 0, 0, 0)
        if cmd == 14:  # QUERY_DIRECTORY
            cls, flags = b[2], b[3]
            if flags & 1:
                o.listed = False
            if o.listed:
                return ST_NO_MORE, struct.pack("<HH", 9, 0) + b"\0"
            o.listed = True
            out = b""
            names = [".", ".."] + sorted(os.listdir(o.path))
            entries = []
            for name in names:
                st = os.stat(os.path.join(o.path, name))
                isdir = os.path.isdir(os.path.join(o.path, name))
                nm = u16(name)
                e = struct.pack("<IIQQQQQQII", 0, 0, filetime(st.st_ctime), filetime(st.st_atime),
                                filetime(st.st_mtime), filetime(st.st_mtime), 0 if isdir else st.st_size,
                                0 if isdir else st.st_size, 0x10 if isdir else 0x80, len(nm)) + nm
                e += b"\0" * (-len(e) % 8)
                entries.append(e)
            for i, e in enumerate(entries):
                if i + 1 < len(entries):
                    e = struct.pack("<I", len(e)) + e[4:]
                out += e
            return ST_OK, struct.pack("<HHI", 9, 72, len(out)) + out
        if cmd == 16:  # QUERY_INFO: only the size of the share
            if b[2] == 2 and b[3] == 7:
                info = struct.pack("<QQQII", 1 << 20, 1 << 19, 1 << 19, 8, 512)
                return ST_OK, struct.pack("<HHI", 9, 72, len(info)) + info
            return 0xc0000003, struct.pack("<HH", 9, 0) + b"\0"
        if cmd == 17:  # SET_INFO
            cls, n, boff = b[3], struct.unpack_from("<I", b, 4)[0], struct.unpack_from("<H", b, 8)[0]
            data = m[boff:boff + n]
            if cls == 20:
                os.truncate(o.path, struct.unpack_from("<Q", data)[0])
            elif cls == 13:
                o.delete = bool(data[0])
            elif cls == 10:
                ln = struct.unpack_from("<I", data, 16)[0]
                target = data[20:20 + ln].decode("utf-16-le").replace("\\", "/")
                dest = os.path.join(root, target)
                if os.path.exists(dest) and not data[0]:
                    return ST_COLLISION, struct.pack("<HH", 2, 0)
                os.replace(o.path, dest)
                o.path = dest
            else:
                return 0xc0000003, struct.pack("<HH", 9, 0) + b"\0"
            return ST_OK, struct.pack("<H", 2)
        return 0xc0000002, struct.pack("<HH", 9, 0) + b"\0"

    def create(self, root, m, b):
        access, attrs, share, disp, opts, noff, nlen = struct.unpack_from("<IIIIIHH", b, 24)
        name = m[noff:noff + nlen].decode("utf-16-le")
        fail = struct.pack("<HH", 9, 0) + b"\0"
        if root is None:  # IPC$
            if name.lower() != "srvsvc":
                return ST_NOT_FOUND, fail
            o = Open(None, False, pipe=True)
            path, isdir, size, mtime = None, False, 0, time.time()
        else:
            if ".." in name.split("\\"):
                return ST_DENIED, fail
            path = os.path.join(root, name.replace("\\", "/")) if name else root
            parent = os.path.dirname(path)
            exists = os.path.exists(path)
            if not os.path.isdir(parent):
                return ST_PATH_NOT_FOUND, fail
            if disp == 2 and exists:
                return ST_COLLISION, fail
            if disp == 1 and not exists:
                return ST_NOT_FOUND, fail
            if not exists:
                if opts & 1:
                    os.mkdir(path)
                else:
                    open(path, "wb").close()
            elif disp in (4, 5):
                open(path, "wb").close()
            isdir = os.path.isdir(path)
            if opts & 1 and not isdir:
                return ST_NOT_DIR, fail
            if opts & 0x40 and isdir:
                return ST_IS_DIR, fail
            if opts & 0x1000 and isdir and os.listdir(path):
                return ST_NOT_EMPTY, fail
            o = Open(path, isdir)
            o.delete = bool(opts & 0x1000)
            st = os.stat(path)
            size, mtime = (0 if isdir else st.st_size), st.st_mtime
        fid = self.next_fid
        self.next_fid += 1
        self.opens[fid] = o
        t = filetime(mtime)
        body = struct.pack("<HBBIQQQQQQII", 89, 0, 0, 1, t, t, t, t, size, size, 0x10 if isdir else 0x80, 0)
        body += struct.pack("<QQII", fid, fid, 0, 0)
        return ST_OK, body

    def rpc(self, pdu):
        ptype, call = pdu[2], struct.unpack_from("<I", pdu, 12)[0]

        def header(kind, body):
            return struct.pack("<BBBB4sHHI", 5, 0, kind, 3, b"\x10\0\0\0", 16 + len(body), 0, call) + body
        if ptype == 11:  # bind
            port = b"\\PIPE\\srvsvc\0"
            body = struct.pack("<HHI", 4280, 4280, 0x1234) + struct.pack("<H", len(port)) + port
            body += b"\0" * (-(16 + len(body)) % 4)
            body += struct.pack("<I", 1) + struct.pack("<HH", 0, 0) + bytes.fromhex(
                "045d888aeb1cc9119fe808002b104860") + struct.pack("<I", 2)
            return header(12, body)
        shares = [("public", 0, "Files for everyone"), ("IPC$", 0x80000003, "Remote IPC"),
                  ("printer", 1, "")]
        refs = 0x20000

        def ndr_str(s):
            data = u16(s) + b"\0\0"
            out = struct.pack("<III", len(data) // 2, 0, len(data) // 2) + data
            return out + b"\0" * (-len(out) % 4)
        stub = struct.pack("<III", 1, 1, refs) + struct.pack("<II", len(shares), refs + 4)
        stub += struct.pack("<I", len(shares))
        for i, (name, kind, remark) in enumerate(shares):
            stub += struct.pack("<III", refs + 8 + i * 8, kind, refs + 12 + i * 8)
        for name, kind, remark in shares:
            stub += ndr_str(name) + ndr_str(remark)
        stub += struct.pack("<III", len(shares), 0, 0)  # total, no resume handle, WERR_OK
        return header(2, struct.pack("<IHBB", len(stub), 0, 0, 0) + stub)


def serve(port, dialect):
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("127.0.0.1", port))
    s.listen(8)
    while True:
        conn, _ = s.accept()

        def run(conn=conn):
            try:
                Session(conn, dialect).run()
            except (ConnectionError, OSError) as e:
                if str(e):
                    print("smbserver:", e, file=sys.stderr)
            conn.close()
        threading.Thread(target=run, daemon=True).start()


def main():
    port = int(sys.argv[1])
    os.makedirs(os.path.join(ROOT, "Docs"))
    with open(os.path.join(ROOT, "readme.txt"), "w") as f:
        f.write("hello from the server\n")
    with open(os.path.join(ROOT, "Docs", "big.bin"), "wb") as f:
        f.write(bytes(i * 7 % 251 for i in range(200000)))
    threading.Thread(target=serve, args=(port + 1, 0x210), daemon=True).start()
    serve(port, 0x302)


if __name__ == "__main__":
    main()
