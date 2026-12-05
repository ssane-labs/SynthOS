#!/usr/bin/env python3
"""Checks the exFAT volume of a test disk (partition 1 of tests/foreignfs.py) the way a careful fsck would, after
SynthOS has written to it: the boot checksum, every entry set (checksum, name hash from the volume's up-case table,
secondary count, stream sizes), every cluster chain (in the heap, used once, marked in the allocation bitmap) and no
cluster marked that nothing uses. Prints each file with its size and SHA-256, then "exfat: ok" or the problems.
usage: exfatcheck.py DISK.img"""
import hashlib
import struct
import sys

SECTOR = 512


def le(data, off, n):
    return int.from_bytes(data[off:off + n], "little")


def main():
    disk = open(sys.argv[1], "rb").read()
    start = le(disk, 446 + 8, 4) * SECTOR
    vol = disk[start:start + le(disk, 446 + 12, 4) * SECTOR]
    problems = []
    boot = vol[:SECTOR]
    assert boot[3:11] == b"EXFAT   ", "not exFAT"
    ss = 1 << boot[108]
    cb = ss << boot[109]
    fat_off, heap_off = le(boot, 80, 4) * ss, le(boot, 88, 4) * ss
    clusters, root = le(boot, 92, 4), le(boot, 96, 4)
    c = 0
    for i, b in enumerate(vol[:11 * ss]):
        if i not in (106, 107, 112):
            c = (((c >> 1) | (c << 31)) + b) & 0xffffffff
    if le(vol, 11 * ss, 4) != c:
        problems.append("boot checksum")

    def fat(n):
        return le(vol, fat_off + n * 4, 4)

    def cluster(n):
        return vol[heap_off + (n - 2) * cb:heap_off + (n - 1) * cb]

    used = {}

    def chain(first, count, contiguous, what):
        """the clusters of a stream; count None follows the FAT to its end"""
        out, n = [], first
        while (count is None or len(out) < count) and 2 <= n < clusters + 2:
            if n in used:
                problems.append("%s: cluster %d also in %s" % (what, n, used[n]))
            used[n] = what
            out.append(n)
            n = n + 1 if contiguous else fat(n)
        if count is not None and len(out) < count:
            problems.append("%s: %d clusters of %d" % (what, len(out), count))
        return out

    def read(first, length, contiguous, what):
        cl = chain(first, (length + cb - 1) // cb, contiguous, what) if first else []
        return b"".join(cluster(n) for n in cl)[:length]

    root_raw = b"".join(cluster(n) for n in chain(root, None, False, "/"))
    bitmap = upcase = None
    for i in range(0, len(root_raw), 32):
        e = root_raw[i:i + 32]
        if e[0] == 0x81:
            bitmap = read(le(e, 20, 4), le(e, 24, 8), False, "(bitmap)")
        elif e[0] == 0x82:
            packed = read(le(e, 20, 4), le(e, 24, 8), False, "(up-case table)")
            upcase, k = [], 0
            while k + 1 < len(packed):
                v = le(packed, k, 2)
                if v == 0xffff:
                    upcase += range(len(upcase), len(upcase) + le(packed, k + 2, 2))
                    k += 4
                else:
                    upcase.append(v)
                    k += 2
            upcase += range(len(upcase), 0x10000)
    if bitmap is None or upcase is None:
        problems.append("no bitmap or up-case table")
        upcase = list(range(0x10000))
    files = []

    def walk(raw, path):
        i = 0
        while i + 32 <= len(raw) and raw[i]:
            e = raw[i:i + 32]
            if e[0] != 0x85:
                i += 32
                continue
            count = e[1]
            s = raw[i:i + 32 * (count + 1)]
            c = 0
            for k, b in enumerate(s):
                if k not in (2, 3):
                    c = (((c >> 1) | (c << 15)) + b) & 0xffff
            stream = s[32:64]
            chars = stream[3]
            units = []
            for k in range(2, count + 1):
                if s[32 * k] != 0xc1:
                    problems.append("%s: entry %d of a set is %02x" % (path, k, s[32 * k]))
                units += struct.unpack("<15H", s[32 * k + 2:32 * k + 32])
            units = units[:chars]
            name = struct.pack("<%dH" % len(units), *units).decode("utf-16-le", "replace")
            full = path + name
            if le(s, 2, 2) != c:
                problems.append("%s: set checksum" % full)
            if stream[0] != 0xc0 or count != 1 + (chars + 14) // 15:
                problems.append("%s: stream entry or secondary count" % full)
            h = 0
            for u in units:
                for b in (upcase[u] & 0xff, upcase[u] >> 8):
                    h = (((h >> 1) | (h << 15)) + b) & 0xffff
            if le(stream, 4, 2) != h:
                problems.append("%s: name hash" % full)
            valid, first, length = le(stream, 8, 8), le(stream, 20, 4), le(stream, 24, 8)
            if valid > length:
                problems.append("%s: valid length past the end" % full)
            if (length and not first) or not stream[1] & 1:
                problems.append("%s: allocation" % full)
            data = read(first, length, stream[1] & 2, full)
            if le(e, 4, 2) & 0x10:
                walk(data, full + "/")
            else:
                data = data[:valid] + bytes(length - valid)
                files.append("%s %d %s" % (full, length, hashlib.sha256(data).hexdigest()[:16]))
            i += 32 * (count + 1)

    walk(root_raw, "/")
    if bitmap is not None:
        for n in range(2, clusters + 2):
            marked = bitmap[(n - 2) // 8] >> ((n - 2) % 8) & 1
            if marked and n not in used:
                problems.append("cluster %d marked but unused" % n)
            elif not marked and n in used:
                problems.append("cluster %d of %s not marked" % (n, used[n]))
    for f in sorted(files):
        print(f)
    for p in problems:
        print("problem:", p)
    print("exfat: ok" if not problems else "exfat: %d problems" % len(problems))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
