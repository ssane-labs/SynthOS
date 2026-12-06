#!/usr/bin/env python3
"""Writes a test disk with an MBR and two partitions: exFAT (p1) and NTFS (p2), each with the files below.
The exFAT volume follows the specification (up-case table, name hashes, set and boot checksums), since SynthOS
writes to it and tests/exfatcheck.py checks the result; so does the NTFS one (system files, $MFT bitmap, $UpCase, a
clean $LogFile, a file with an 8.3 name), checked by tests/ntfscheck.py. usage: foreignfs.py OUT.img"""
import struct
import sys

SECTOR = 512
BIG = bytes((i * 7 + i // 251) & 0xff for i in range(70000))   # spans several clusters
FILES = {
    "readme.txt": b"hello from exfat\n",
    "Docs/Report Ünïcode.txt": b"nested file\n",
    "big.bin": BIG,
}


def u16(v): return struct.pack("<H", v)
def u32(v): return struct.pack("<I", v)
def u64(v): return struct.pack("<Q", v)


# ---------------- exFAT ----------------
def upcase_table():
    """the up-case table, compressed: a run of identities is 0xffff and its length"""
    table = []
    for c in range(0x10000):
        u = chr(c).upper() if not 0xd800 <= c < 0xe000 else chr(c)
        table.append(ord(u) if len(u) == 1 and ord(u) < 0x10000 else c)
    out, c = [], 0
    while c < 0x10000:
        run = 0
        while c + run < 0x10000 and table[c + run] == c + run:
            run += 1
        if run > 2:
            out += [0xffff, run]
            c += run
        else:
            out.append(table[c])
            c += 1
    return table, b"".join(u16(v) for v in out)


def checksum32(data, skip=()):
    c = 0
    for i, b in enumerate(data):
        if i not in skip:
            c = (((c >> 1) | (c << 31)) + b) & 0xffffffff
    return c


def name_hash(name, table):
    h = 0
    raw = name.encode("utf-16-le")
    for ch in struct.unpack("<%dH" % (len(raw) // 2), raw):
        u = table[ch]
        for b in (u & 0xff, u >> 8):
            h = (((h >> 1) | (h << 15)) + b) & 0xffff
    return h


def set_checksum(data):
    c = 0
    for i, b in enumerate(data):
        if i not in (2, 3):
            c = (((c >> 1) | (c << 15)) + b) & 0xffff
    return c


def exfat(size):
    spc_shift = 3                         # 4 KB clusters
    cb = SECTOR << spc_shift
    fat_off = 128                         # sectors
    heap_off = 256
    clusters = (size // SECTOR - heap_off) >> spc_shift
    img = bytearray(size)
    fat = {}
    nxt = [2]
    taken = []

    def alloc(n, chain_gap=False):
        """n clusters; chain_gap leaves a hole between them so the file needs its FAT chain"""
        out = []
        for _ in range(n):
            out.append(nxt[0])
            taken.append(nxt[0])
            nxt[0] += 2 if chain_gap else 1
        for a, b in zip(out, out[1:]):
            fat[a] = b
        if out:
            fat[out[-1]] = 0xffffffff
        return out

    def put(cl, data):
        for i, c in enumerate(cl):
            chunk = data[i * cb:(i + 1) * cb]
            o = (heap_off << 9) + (c - 2) * cb
            img[o:o + len(chunk)] = chunk

    def entry_set(name, attr, first, length, nofat):
        name16 = name.encode("utf-16-le")
        chars = len(name16) // 2
        n_names = (chars + 14) // 15
        f = bytearray(32)
        f[0] = 0x85
        f[1] = 1 + n_names
        f[4:6] = u16(attr)
        f[12:16] = u32((45 << 25) | (6 << 21) | (15 << 16) | (12 << 11))   # 2025-06-15 12:00
        s = bytearray(32)
        s[0] = 0xc0
        s[1] = 1 | (2 if nofat else 0)
        s[3] = chars
        s[4:6] = u16(name_hash(name, table))
        s[8:16] = u64(length)
        s[20:24] = u32(first)
        s[24:32] = u64(length)
        out = f + s
        for k in range(n_names):
            e = bytearray(32)
            e[0] = 0xc1
            part = name16[k * 30:(k + 1) * 30]
            e[2:2 + len(part)] = part
            out += e
        out[2:4] = u16(set_checksum(out))
        return out

    table, packed = upcase_table()
    bitmap_cl = alloc(1)
    upcase_cl = alloc((len(packed) + cb - 1) // cb)
    root_cl = alloc(1)
    docs_cl = alloc(1)
    readme_cl = alloc(1)
    report_cl = alloc(1)
    big_n = (len(BIG) + cb - 1) // cb
    big_cl = alloc(big_n, chain_gap=True)
    # the directory "Docs"
    docs = entry_set("Report Ünïcode.txt", 0x20, report_cl[0], len(FILES["Docs/Report Ünïcode.txt"]), True)
    put(docs_cl, bytes(docs))
    put(readme_cl, FILES["readme.txt"])
    put(report_cl, FILES["Docs/Report Ünïcode.txt"])
    put(big_cl, BIG)
    bitmap = bytearray((clusters + 7) // 8)
    for c in taken:
        bitmap[(c - 2) // 8] |= 1 << ((c - 2) % 8)
    put(bitmap_cl, bytes(bitmap))
    put(upcase_cl, packed)
    root = bytearray()
    label = "EXTEST".encode("utf-16-le")
    root += bytes([0x83, 6]) + label + bytes(32 - 2 - len(label))
    root += bytes([0x81, 0]) + bytes(18) + u32(bitmap_cl[0]) + u64(len(bitmap))
    root += bytes([0x82]) + bytes(3) + u32(checksum32(packed)) + bytes(12) + u32(upcase_cl[0]) + u64(len(packed))
    root += entry_set("readme.txt", 0x20, readme_cl[0], len(FILES["readme.txt"]), True)
    root += entry_set("Docs", 0x10, docs_cl[0], cb, True)
    root += entry_set("big.bin", 0x20, big_cl[0], len(BIG), False)
    put(root_cl, bytes(root))
    # FAT: only the chained file needs entries, the rest are contiguous
    for c, v in fat.items():
        o = fat_off * SECTOR + c * 4
        img[o:o + 4] = u32(v)
    b = bytearray(SECTOR)
    b[0:3] = b"\xeb\x76\x90"
    b[3:11] = b"EXFAT   "
    b[72:80] = u64(size // SECTOR)
    b[80:84] = u32(fat_off)
    b[84:88] = u32(heap_off - fat_off)
    b[88:92] = u32(heap_off)
    b[92:96] = u32(clusters)
    b[96:100] = u32(root_cl[0])
    b[108] = 9
    b[109] = spc_shift
    b[110] = 1
    b[112] = 0xff
    b[510:512] = b"\x55\xaa"
    img[0:SECTOR] = b
    # the boot region: eight extended boot sectors, OEM parameters, a reserved sector, then its checksum; and a copy
    for k in range(1, 9):
        img[k * SECTOR + 510:k * SECTOR + 512] = b"\x55\xaa"
    total = checksum32(img[0:11 * SECTOR], skip=(106, 107, 112))
    img[11 * SECTOR:12 * SECTOR] = u32(total) * (SECTOR // 4)
    img[12 * SECTOR:24 * SECTOR] = img[0:12 * SECTOR]
    return bytes(img)


# ---------------- NTFS ----------------
REC = 1024
INDX = 4096
CB = 4096
FT = (1750000000 + 11644473600) * 10000000   # a FILETIME


def fixed(data, size, magic, at=None):
    """a record with its update sequence: the last two bytes of each sector move into the array"""
    d = bytearray(data.ljust(size, b"\0"))
    d[0:4] = magic
    if at is None:
        at = 0x28 if magic == b"INDX" else 0x30
    count = size // SECTOR + 1
    d[4:6] = u16(at)
    d[6:8] = u16(count)
    usn = b"\x01\x00"
    d[at:at + 2] = usn
    for i in range(1, count):
        end = i * SECTOR - 2
        d[at + i * 2:at + i * 2 + 2] = d[end:end + 2]
        d[end:end + 2] = usn
    return bytes(d)


def attr_resident(atype, value, name="", indexed=False):
    nm = name.encode("utf-16-le")
    off = 24 + len(nm)
    off = (off + 7) & ~7
    length = (off + len(value) + 7) & ~7
    a = bytearray(length)
    a[0:4] = u32(atype)
    a[4:8] = u32(length)
    a[8] = 0
    a[9] = len(nm) // 2
    a[10:12] = u16(24)
    a[24:24 + len(nm)] = nm
    a[16:20] = u32(len(value))
    a[20:22] = u16(off)
    a[22] = 1 if indexed else 0
    a[off:off + len(value)] = value
    return bytes(a)


def runlist(runs):
    out = bytearray()
    prev = 0
    for lcn, n in runs:
        ln = n.to_bytes(8, "little").rstrip(b"\0") or b"\0"
        d = lcn - prev
        prev = lcn
        dl = d.to_bytes(8, "little", signed=True)
        k = 8
        while k > 1 and ((dl[k - 1] == 0 and dl[k - 2] < 0x80) or (dl[k - 1] == 0xff and dl[k - 2] >= 0x80)):
            k -= 1
        out += bytes([len(ln) | (k << 4)]) + ln + dl[:k]
    return bytes(out + b"\0")


def attr_nonresident(atype, runs, size, name=""):
    nm = name.encode("utf-16-le")
    rl = runlist(runs)
    off = (64 + len(nm) + 7) & ~7
    length = (off + len(rl) + 7) & ~7
    total = sum(n for _, n in runs)
    a = bytearray(length)
    a[0:4] = u32(atype)
    a[4:8] = u32(length)
    a[8] = 1
    a[9] = len(nm) // 2
    a[10:12] = u16(64)
    a[64:64 + len(nm)] = nm
    a[16:24] = u64(0)
    a[24:32] = u64(total - 1)
    a[32:34] = u16(off)
    a[40:48] = u64(total * CB)
    a[48:56] = u64(size)
    a[56:64] = u64(size)
    a[off:off + len(rl)] = rl
    return bytes(a)


def std_info(attrs=0x20):
    v = bytearray(72)
    for o in (0, 8, 16, 24):
        v[o:o + 8] = u64(FT)
    v[32:36] = u32(attrs)
    v[52:56] = u32(0x100)   # security id
    return attr_resident(0x10, bytes(v))


def record(number, attrs, directory=False, links=0):
    body = bytearray(0x38)
    body[16:18] = u16(1)
    body[18:20] = u16(links)
    body[20:22] = u16(0x38)
    body[22:24] = u16(1 | (2 if directory else 0))
    for i, a in enumerate(attrs):
        a = bytearray(a)
        a[14:16] = u16(i)
        body += a
    body += b"\xff\xff\xff\xff\0\0\0\0"
    body[24:28] = u32(len(body))
    body[28:32] = u32(REC)
    body[40:42] = u16(len(attrs))
    body[44:48] = u32(number)
    return fixed(bytes(body), REC, b"FILE")


def file_name(parent, name, size, directory, space=1):
    nm = name.encode("utf-16-le")
    v = bytearray(66)
    v[0:8] = u64(parent | (1 << 48))
    for o in (8, 16, 24, 32):
        v[o:o + 8] = u64(FT)
    v[40:48] = u64(0 if directory else (size + CB - 1) // CB * CB)
    v[48:56] = u64(0 if directory else size)
    v[56:60] = u32(0x10000000 if directory else 0x20)
    v[64] = len(nm) // 2
    v[65] = space
    return bytes(v) + nm


def fn_attr(parent, name, size, directory, space=1):
    return attr_resident(0x30, file_name(parent, name, size, directory, space), indexed=True)


def index_entries(parent, children):
    """children: (record, name, size, directory[, namespace]), sorted as NTFS collates names"""
    out = bytearray()
    for c in sorted(children, key=lambda c: c[1].upper()):
        ref, name, size, directory = c[:4]
        key = file_name(parent, name, size, directory, c[4] if len(c) > 4 else 1)
        if name == "." and ref == 5:
            key = file_name(5, ".", 0, True, 3)
        ln = (16 + len(key) + 7) & ~7
        e = bytearray(ln)
        e[0:8] = u64(ref | (1 << 48))
        e[8:10] = u16(ln)
        e[10:12] = u16(len(key))
        e[16:16 + len(key)] = key
        out += e
    end = bytearray(16)
    end[8:10] = u16(16)
    end[12:14] = u16(2)
    return bytes(out + end)


def index_root(entries, large=False):
    hdr = bytearray(16)
    hdr[0:4] = u32(16)
    hdr[4:8] = u32(16 + len(entries))
    hdr[8:12] = u32(16 + len(entries))
    hdr[12] = 1 if large else 0
    return attr_resident(0x90, u32(0x30) + u32(1) + u32(INDX) + bytes([1, 0, 0, 0]) + bytes(hdr) + entries, "$I30")


def restart_page():
    """a $LogFile restart page of a volume Windows shut down cleanly"""
    p = bytearray(4096)
    p[0x10:0x14] = u32(4096)
    p[0x14:0x18] = u32(4096)
    p[0x18:0x1a] = u16(0x30)
    p[0x1a:0x1c] = u16(1)
    p[0x1c:0x1e] = u16(1)
    ra = 0x30
    p[ra + 8:ra + 10] = u16(1)          # log clients
    p[ra + 10:ra + 12] = u16(0)         # free list
    p[ra + 12:ra + 14] = u16(0xffff)    # nobody in use
    p[ra + 14:ra + 16] = u16(2)         # clean
    return fixed(bytes(p), 4096, b"RSTR", 0x1e)


def ntfs(size):
    img = bytearray(size)
    clusters = size // CB
    mft_lcn = 4
    nrec = 128
    mft_clusters = nrec * REC // CB
    nxt = [mft_lcn + mft_clusters]
    taken = set(range(nxt[0]))

    def alloc(n, gap=False):
        runs = []
        for _ in range(n):
            lcn = nxt[0]
            taken.add(lcn)
            nxt[0] += 2 if gap else 1
            if runs and runs[-1][0] + runs[-1][1] == lcn:
                runs[-1] = (runs[-1][0], runs[-1][1] + 1)
            else:
                runs.append((lcn, 1))
        return runs

    def write_runs(runs, data):
        pos = 0
        for lcn, n in runs:
            chunk = data[pos:pos + n * CB]
            img[lcn * CB:lcn * CB + len(chunk)] = chunk
            pos += n * CB

    def system(number, name, attrs=(), directory=False):
        return record(number, [std_info(0x06), fn_attr(5, name, 0, directory)] + list(attrs), directory, 1)

    recs = {}
    mirr_runs = alloc(1)
    log_runs = alloc(16)
    write_runs(log_runs, restart_page() + restart_page() + b"\xff" * (14 * 4096))
    up = bytearray()
    for c in range(0x10000):
        u = chr(c).upper() if not 0xd800 <= c < 0xe000 else chr(c)
        up += u16(ord(u) if len(u) == 1 and ord(u) < 0x10000 else c)
    up_runs = alloc(len(up) // CB)
    write_runs(up_runs, bytes(up))
    mbm_runs = alloc(1)
    mbm = bytearray(nrec // 8)
    recs[0] = system(0, "$MFT", [attr_nonresident(0x80, [(mft_lcn, mft_clusters)], nrec * REC),
                                 attr_nonresident(0xb0, mbm_runs, len(mbm))])
    recs[2] = system(2, "$LogFile", [attr_nonresident(0x80, log_runs, 16 * 4096)])
    recs[3] = system(3, "$Volume", [attr_resident(0x60, "NTTEST".encode("utf-16-le")),
                                    attr_resident(0x70, bytes(8) + bytes([3, 1]) + u16(0))])
    recs[7] = system(7, "$Boot", [attr_nonresident(0x80, [(0, mft_lcn)], mft_lcn * CB)])
    recs[10] = system(10, "$UpCase", [attr_nonresident(0x80, up_runs, len(up))])
    for n in (4, 8, 9, 11, 12, 13, 14, 15):
        recs[n] = system(n, "$Sys%d" % n)
    # files
    recs[24] = record(24, [std_info(), fn_attr(5, "readme.txt", 17, False),
                           attr_resident(0x80, b"hello from ntfs!\n")], links=1)
    big_runs = alloc((len(BIG) + CB - 1) // CB, gap=True)
    write_runs(big_runs, BIG)
    recs[25] = record(25, [std_info(), fn_attr(5, "big.bin", len(BIG), False),
                           attr_nonresident(0x80, big_runs, len(BIG))], links=1)
    recs[27] = record(27, [std_info(), fn_attr(26, "Report Ünïcode.txt", 12, False),
                           attr_resident(0x80, b"nested file\n")], links=1)
    # a file Windows made, with a long name and its 8.3 name
    recs[28] = record(28, [std_info(), fn_attr(5, "Long Windows Name.txt", 8, False, 1),
                           fn_attr(5, "LONGWI~1.TXT", 8, False, 2), attr_resident(0x80, b"windows\n")], links=2)
    # "Docs" keeps its entries in an index block (INDEX_ALLOCATION + BITMAP), the root in INDEX_ROOT
    entries = index_entries(26, [(27, "Report Ünïcode.txt", 12, False)])
    hdr = bytearray(16)
    hdr[0:4] = u32(0x28)   # past the update sequence array at 0x28
    hdr[4:8] = u32(0x28 + len(entries))
    hdr[8:12] = u32(INDX - 24)
    blk = bytearray(24) + hdr + bytes(0x28 - 16) + entries
    blk[16:24] = u64(0)
    blk = fixed(bytes(blk), INDX, b"INDX")
    docs_runs = alloc(1)
    write_runs(docs_runs, blk)
    sub_e = bytearray(24)
    sub_e[8:10] = u16(24)
    sub_e[12:14] = u16(3)
    recs[26] = record(26, [std_info(0), fn_attr(5, "Docs", 0, True), index_root(bytes(sub_e), True),
                           attr_nonresident(0xa0, docs_runs, INDX, "$I30"),
                           attr_resident(0xb0, b"\x01\0\0\0\0\0\0\0", "$I30")], directory=True, links=1)
    root_entries = index_entries(5, [(24, "readme.txt", 17, False), (25, "big.bin", len(BIG), False),
                                     (26, "Docs", 0, True), (5, ".", 0, True),
                                     (28, "Long Windows Name.txt", 8, False, 1),
                                     (28, "LONGWI~1.TXT", 8, False, 2)])
    recs[5] = record(5, [std_info(0x06), attr_resident(0x30, file_name(5, ".", 0, True, 3), indexed=True),
                         index_root(root_entries)], directory=True, links=1)
    # $Bitmap
    bm_runs = alloc(((clusters + 7) // 8 + CB - 1) // CB)
    bm = bytearray((clusters + 7) // 8)
    for c in taken:
        bm[c // 8] |= 1 << (c % 8)
    write_runs(bm_runs, bytes(bm))
    recs[6] = system(6, "$Bitmap", [attr_nonresident(0x80, bm_runs, len(bm))])
    recs[1] = system(1, "$MFTMirr", [attr_nonresident(0x80, mirr_runs, 4 * REC)])
    for n in list(range(24)) + list(recs):
        mbm[n // 8] |= 1 << (n % 8)
    write_runs(mbm_runs, bytes(mbm))
    for n, r in recs.items():
        o = mft_lcn * CB + n * REC
        img[o:o + REC] = r
    img[mirr_runs[0][0] * CB:mirr_runs[0][0] * CB + 4 * REC] = img[mft_lcn * CB:mft_lcn * CB + 4 * REC]
    b = bytearray(SECTOR)
    b[0:3] = b"\xeb\x52\x90"
    b[3:11] = b"NTFS    "
    b[11:13] = u16(512)
    b[13] = CB // SECTOR
    b[21] = 0xf8
    b[40:48] = u64(size // SECTOR - 1)
    b[48:56] = u64(mft_lcn)
    b[56:64] = u64(mirr_runs[0][0])
    b[64] = 0xf6   # 2^10 = 1024-byte records
    b[68] = 1      # one cluster per index block
    b[510:512] = b"\x55\xaa"
    img[0:SECTOR] = b
    img[size - SECTOR:size] = b   # the backup boot sector
    return bytes(img)


def main():
    part = 8 << 20
    ex = exfat(part)
    nt = ntfs(part)
    mbr = bytearray(SECTOR)
    start = 2048
    for i, (kind, n) in enumerate(((0x07, len(ex)), (0x07, len(nt)))):
        e = 446 + i * 16
        mbr[e + 4] = kind
        mbr[e + 8:e + 12] = u32(start)
        mbr[e + 12:e + 16] = u32(n // SECTOR)
        start += n // SECTOR
    mbr[510:512] = b"\x55\xaa"
    with open(sys.argv[1], "wb") as f:
        f.write(mbr + bytes((2048 - 1) * SECTOR) + ex + nt)


if __name__ == "__main__":
    main()
