#!/usr/bin/env python3
"""Checks the NTFS volume of a test disk (partition 2 of tests/foreignfs.py) the way a careful chkdsk would, after
SynthOS has written to it: every record in use (update sequence, number, attributes in order, sizes), the $MFT
bitmap against the records in use, every cluster run (inside the volume, used once, marked in $Bitmap) and no
cluster marked that nothing uses, every directory index (a balanced B-tree, names in collation order by the
volume's $UpCase, blocks marked in its bitmap and used once, entries matching the names in the records) and every
name of a record present in its parent's index, the $LogFile (clean or reset) and $MFTMirr. Prints each file with
its size and SHA-256, then "ntfs: ok" or the problems.
usage: ntfscheck.py DISK.img"""
import hashlib
import sys

SECTOR = 512


def le(data, off, n):
    return int.from_bytes(data[off:off + n], "little")


def unfix(raw, magic, problems, what):
    d = bytearray(raw)
    if d[0:4] != magic:
        problems.append("%s: magic %r" % (what, bytes(d[0:4])))
        return None
    at, count = le(d, 4, 2), le(d, 6, 2)
    if count != len(d) // SECTOR + 1:
        problems.append("%s: update sequence count %d" % (what, count))
        return None
    usn = d[at:at + 2]
    for i in range(1, count):
        end = i * SECTOR - 2
        if d[end:end + 2] != usn:
            problems.append("%s: torn sector %d" % (what, i))
            return None
        d[end:end + 2] = d[at + i * 2:at + i * 2 + 2]
    return bytes(d)


def runs_of(a):
    out, p, lcn, vcn = [], le(a, 32, 2), 0, le(a, 16, 8)
    while p < len(a) and a[p]:
        h = a[p]
        ls, os_ = h & 15, h >> 4
        n = le(a, p + 1, ls)
        if os_:
            d = int.from_bytes(a[p + 1 + ls:p + 1 + ls + os_], "little", signed=True)
            lcn += d
            out.append((vcn, lcn, n))
        else:
            out.append((vcn, None, n))
        vcn += n
        p += 1 + ls + os_
    return out


def attrs_of(rec):
    out, p = [], le(rec, 20, 2)
    while p + 8 <= len(rec):
        t = le(rec, p, 4)
        if t == 0xffffffff:
            return out, p
        ln = le(rec, p + 4, 4)
        if ln < 24 or p + ln > len(rec):
            return out, None
        a = rec[p:p + ln]
        name = a[le(a, 10, 2):le(a, 10, 2) + a[9] * 2].decode("utf-16-le", "replace")
        at = {"type": t, "name": name, "nonres": a[8], "raw": a, "flags": le(a, 12, 2)}
        if a[8]:
            at.update(runs=runs_of(a), alloc=le(a, 40, 8), size=le(a, 48, 8), init=le(a, 56, 8))
        else:
            at["value"] = a[le(a, 20, 2):le(a, 20, 2) + le(a, 16, 4)]
        out.append(at)
        p += ln
    return out, None


def main():
    disk = open(sys.argv[1], "rb").read()
    start = le(disk, 446 + 16 + 8, 4) * SECTOR
    vol = disk[start:start + le(disk, 446 + 16 + 12, 4) * SECTOR]
    problems = []
    b = vol[:SECTOR]
    assert b[3:11] == b"NTFS    ", "not NTFS"
    bps = le(b, 11, 2)
    cb = bps * b[13]
    total = le(b, 40, 8) // b[13]
    rs = cb * b[64] if b[64] < 0x80 else 1 << (256 - b[64])
    isz = cb * b[68] if b[68] < 0x80 else 1 << (256 - b[68])
    vcn_size = cb if isz >= cb else SECTOR
    mft_lcn = le(b, 48, 8)

    def read_runs(runs, length):
        out = bytearray()
        for _, lcn, n in runs:
            out += bytes(n * cb) if lcn is None else vol[lcn * cb:(lcn + n) * cb]
        return bytes(out[:length])

    rec0 = unfix(vol[mft_lcn * cb:mft_lcn * cb + rs], b"FILE", problems, "record 0")
    a0, _ = attrs_of(rec0)
    mft_data = [a for a in a0 if a["type"] == 0x80][0]
    mft = read_runs(mft_data["runs"], mft_data["size"])
    mbm_attr = [a for a in a0 if a["type"] == 0xb0][0]
    mbm = read_runs(mbm_attr["runs"], mbm_attr["size"]) if mbm_attr["nonres"] else mbm_attr["value"]
    nrec = len(mft) // rs
    owner = {}
    recs = {}

    def data_of(attrs):
        d = [a for a in attrs if a["type"] == 0x80 and not a["name"]]
        if not d:
            return b""
        d = d[0]
        if not d["nonres"]:
            return d["value"]
        return read_runs(d["runs"], d["init"]) + bytes(d["size"] - d["init"])

    for n in range(nrec):
        raw = mft[n * rs:(n + 1) * rs]
        marked = mbm[n // 8] >> (n % 8) & 1
        if raw[0:4] != b"FILE":
            if marked and not 16 <= n < 24:
                problems.append("record %d marked but empty" % n)
            continue
        rec = unfix(raw, b"FILE", problems, "record %d" % n)
        if rec is None:
            continue
        inuse = le(rec, 22, 2) & 1
        if inuse != marked and not 16 <= n < 24:
            problems.append("record %d: in use %d, marked %d" % (n, inuse, marked))
        if not inuse:
            continue
        if le(rec, 44, 4) != n:
            problems.append("record %d: number field %d" % (n, le(rec, 44, 4)))
        attrs, end = attrs_of(rec)
        if end is None or le(rec, 24, 4) != end + 8 or le(rec, 24, 4) > le(rec, 28, 4):
            problems.append("record %d: attribute list or bytes in use" % n)
        types = [(a["type"], a["name"]) for a in attrs]
        if types != sorted(types, key=lambda t: t[0]):
            problems.append("record %d: attributes out of order %s" % (n, types))
        ids = [le(a["raw"], 14, 2) for a in attrs]
        if len(set(ids)) != len(ids) or (ids and max(ids) >= le(rec, 40, 2)):
            problems.append("record %d: attribute instances %s, next %d" % (n, ids, le(rec, 40, 2)))
        for a in attrs:
            what = "record %d attribute %x%s" % (n, a["type"], a["name"])
            if a["nonres"]:
                clusters = sum(k for _, _, k in a["runs"])
                if a["alloc"] != clusters * cb or a["size"] > a["alloc"] or a["init"] > a["size"]:
                    problems.append("%s: sizes %d %d %d for %d clusters" % (what, a["alloc"], a["size"],
                                                                             a["init"], clusters))
                if le(a["raw"], 24, 8) != clusters - 1 and clusters:
                    problems.append("%s: highest vcn" % what)
                for _, lcn, k in a["runs"]:
                    for c in range(lcn, lcn + k) if lcn is not None else ():
                        if c >= total:
                            problems.append("%s: cluster %d past the end" % (what, c))
                        elif c in owner:
                            problems.append("%s: cluster %d also in %s" % (what, c, owner[c]))
                        owner[c] = what
            elif le(a["raw"], 20, 2) + len(a["value"]) > len(a["raw"]):
                problems.append("%s: resident value past the attribute" % what)
        recs[n] = (rec, attrs)
    bmr = recs[6][1]
    bitmap = data_of(bmr)
    for c in range(total):
        marked = bitmap[c // 8] >> (c % 8) & 1
        if marked and c not in owner:
            problems.append("cluster %d marked but unused" % c)
        elif not marked and c in owner:
            problems.append("cluster %d of %s not marked" % (c, owner[c]))

    up = data_of(recs[10][1])
    upcase = [le(up, i * 2, 2) for i in range(len(up) // 2)] if len(up) == 0x20000 else list(range(0x10000))
    if len(up) != 0x20000:
        problems.append("$UpCase is %d bytes" % len(up))

    def collate(x, y):
        ux, uy = [upcase[c] for c in x], [upcase[c] for c in y]
        return (ux > uy) - (ux < uy) or (x > y) - (x < y)

    def units(key):
        return [le(key, 66 + i * 2, 2) for i in range(key[64])]

    log = data_of(recs[2][1])
    if log[:4] == b"RSTR":
        page = unfix(log[:4096], b"RSTR", problems, "$LogFile")
        if page:
            ra = le(page, 0x18, 2)
            if le(page, ra + 12, 2) != 0xffff and not le(page, ra + 14, 2) & 2:
                problems.append("$LogFile not clean")
    elif log != b"\xff" * len(log):
        problems.append("$LogFile neither clean nor reset")
    mirr = data_of(recs[1][1])
    if mirr != mft[:len(mirr)]:
        problems.append("$MFTMirr differs from the first records")

    listed = {}   # (parent, ref, name, namespace)
    tree = {}     # parent -> [(name units, ref, key)]
    for n, (rec, attrs) in recs.items():
        root = [a for a in attrs if a["type"] == 0x90 and a["name"] == "$I30"]
        if not root:
            continue
        what = "index of %d" % n
        v = root[0]["value"]
        alloc = [a for a in attrs if a["type"] == 0xa0 and a["name"] == "$I30"]
        bma = [a for a in attrs if a["type"] == 0xb0 and a["name"] == "$I30"]
        blocks = read_runs(alloc[0]["runs"], alloc[0]["size"]) if alloc else b""
        ibm = (read_runs(bma[0]["runs"], bma[0]["size"]) if bma[0]["nonres"] else bma[0]["value"]) if bma else b""
        if le(v, 0, 4) != 0x30 or le(v, 4, 4) != 1 or le(v, 8, 4) != isz:
            problems.append("%s: root header" % what)
        if bool(alloc) != bool(bma):
            problems.append("%s: allocation without bitmap or the other way round" % what)
        used = set()
        leaves = set()
        order = []

        def node(hdr_at, data, depth, where):
            first, length = le(data, hdr_at, 4), le(data, hdr_at + 4, 4)
            big = data[hdr_at + 12] & 1
            p, end = hdr_at + first, hdr_at + length
            while p + 16 <= end:
                ln, kl, fl = le(data, p + 8, 2), le(data, p + 10, 2), le(data, p + 12, 2)
                if ln < 16 or p + ln > end:
                    problems.append("%s: bad entry in %s" % (what, where))
                    return
                if bool(fl & 1) != bool(big):
                    problems.append("%s: subnode flag of an entry in %s" % (what, where))
                if fl & 1:
                    child = le(data, p + ln - 8, 8)
                    if child in used:
                        problems.append("%s: block %d used twice" % (what, child))
                    used.add(child)
                    off = child * vcn_size
                    blk = unfix(blocks[off:off + isz], b"INDX", problems, "%s block %d" % (what, child))
                    if blk is None:
                        return
                    if le(blk, 16, 8) != child:
                        problems.append("%s: block %d says vcn %d" % (what, child, le(blk, 16, 8)))
                    if not (child * vcn_size // isz < len(ibm) * 8 and ibm[child * vcn_size // isz // 8] >>
                            (child * vcn_size // isz % 8) & 1):
                        problems.append("%s: block %d not marked" % (what, child))
                    node(0x18, blk, depth + 1, "block %d" % child)
                if fl & 2:
                    if not fl & 1:
                        leaves.add(depth)
                    return
                key = data[p + 16:p + 16 + kl]
                order.append((units(key), le(data, p, 8), key))
                p += ln
            problems.append("%s: no end entry in %s" % (what, where))

        node(16, v, 0, "the root")
        if len(leaves) > 1:
            problems.append("%s: leaves at depths %s" % (what, sorted(leaves)))
        for i in range(1, len(order)):
            if collate(order[i - 1][0], order[i][0]) >= 0:
                problems.append("%s: %r not before %r" % (what, order[i - 1][2][66:].decode("utf-16-le", "?"),
                                                          order[i][2][66:].decode("utf-16-le", "?")))
        for k in range(len(ibm) * 8):
            if ibm[k // 8] >> (k % 8) & 1 and k * isz // vcn_size not in used:
                problems.append("%s: block %d marked but unused" % (what, k))
        for name, ref, key in order:
            r = ref & 0xffffffffffff
            if r not in recs:
                problems.append("%s: entry for record %d not in use" % (what, r))
                continue
            rec, attrs = recs[r]
            if ref >> 48 != le(rec, 16, 2):
                problems.append("%s: entry for record %d has sequence %d" % (what, r, ref >> 48))
            fns = [a["value"] for a in attrs if a["type"] == 0x30]
            match = [f for f in fns if f[64:] == key[64:] and le(f, 0, 6) == n]
            if not match or le(key, 0, 8) != le(match[0], 0, 8):
                problems.append("%s: entry %r matches no name of record %d" %
                                (what, key[66:].decode("utf-16-le", "?"), r))
            data = [a for a in attrs if a["type"] == 0x80 and not a["name"]]
            size = (data[0]["size"] if data[0]["nonres"] else len(data[0]["value"])) if data else 0
            if not le(key, 56, 4) & 0x10000000 and le(key, 48, 8) != size and r >= 24:
                problems.append("%s: entry %r says %d bytes, the file has %d" %
                                (what, key[66:].decode("utf-16-le", "?"), le(key, 48, 8), size))
            listed[(n, r, key[64:])] = True
            if key[65] != 2:
                tree.setdefault(n, []).append((key[66:].decode("utf-16-le", "replace"), r))
    for n, (rec, attrs) in recs.items():
        if n < 24 and n != 5:
            continue
        for a in attrs:
            if a["type"] == 0x30:
                f = a["value"]
                if (le(f, 0, 6), n, f[64:]) not in listed:
                    problems.append("record %d: name %r not in the index of %d" %
                                    (n, f[66:].decode("utf-16-le", "?"), le(f, 0, 6)))

    files = []

    def walk(d, path, seen):
        for name, r in tree.get(d, []):
            if r == d or r in seen:
                continue
            rec, attrs = recs[r]
            if le(rec, 22, 2) & 2:
                walk(r, path + name + "/", seen | {r})
            else:
                data = data_of(attrs)
                files.append("%s %d %s" % (path + name, len(data), hashlib.sha256(data).hexdigest()[:16]))

    walk(5, "/", {5})
    for f in sorted(files):
        print(f)
    for p in problems:
        print("problem:", p)
    print("ntfs: ok" if not problems else "ntfs: %d problems" % len(problems))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
