#!/usr/bin/env python3
"""Builds the pieces of "SynthOS Setup.exe" (tools/windows/setup).

  mkwinsetup.py icon OUT.ico
      the SynthOS mark (the one setup.c draws) at the icon sizes Windows uses
  mkwinsetup.py pack PROGRAM OUT.exe WALLPAPER NAME=PATH...
      the program with its payload appended: the wallpaper scaled and blurred for the window (raw RGB), then each
      file under its name. The layout is what setup.c reads: per entry a u32 name length, the UTF-8 name, a u64
      size and the bytes; a zero length ends them; the last 16 bytes are "SYNTHPK1" and the payload's offset.
"""

import math
import struct
import sys

from PIL import Image, ImageEnhance, ImageFilter

BG_W, BG_H = 1320, 870


def mix(a, b, t):
    t = min(max(t, 0.0), 1.0)
    return tuple(a[i] + (b[i] - a[i]) * t for i in range(3))


def mark(size):
    """The mark at size x size, 4x supersampled: a sun cut by two waves in the accent gradient."""
    ss = 4
    n = size * ss
    img = Image.new("RGBA", (n, n), (0, 0, 0, 0))
    px = img.load()
    rad = n / 2 - ss
    c = n / 2
    for y in range(n):
        for x in range(n):
            qx, qy = x + 0.5 - c, y + 0.5 - c
            cov = min(max(0.5 * ss - (math.hypot(qx, qy) - rad), 0), ss) / ss
            if cov <= 0:
                continue
            u, v = qx / rad, qy / rad
            for k in range(2):
                mid = 0.18 + 0.36 * k + 0.07 * math.sin(u * 3.2 + 0.6 + k * 1.3)
                half = 0.075 - 0.01 * k
                dist = abs(v - mid) * rad - half * rad
                cov *= min(max(dist / ss + 0.5, 0), 1)
            if cov <= 0:
                continue
            t = (v + 1) / 2
            col = mix((255, 211, 165), (240, 139, 200), t * 2) if t < 0.5 else \
                mix((240, 139, 200), (138, 124, 248), (t - 0.5) * 2)
            px[x, y] = (int(col[0]), int(col[1]), int(col[2]), int(255 * cov))
    return img.resize((size, size), Image.LANCZOS)


def icon(out):
    sizes = [256, 64, 48, 32, 24, 16]
    big = mark(256)
    big.save(out, format="ICO", sizes=[(s, s) for s in sizes])


def wallpaper(path):
    img = Image.open(path).convert("RGB")
    # cover BG_W x BG_H
    scale = max(BG_W / img.width, BG_H / img.height)
    img = img.resize((math.ceil(img.width * scale), math.ceil(img.height * scale)), Image.LANCZOS)
    left, top = (img.width - BG_W) // 2, (img.height - BG_H) // 2
    sharp = img.crop((left, top, left + BG_W, top + BG_H))
    blur = sharp.filter(ImageFilter.GaussianBlur(42))
    blur = ImageEnhance.Color(blur).enhance(1.35)
    return sharp.tobytes(), blur.tobytes()


def pack(program, out, wall, files):
    with open(program, "rb") as f:
        data = f.read()
    start = len(data)
    sharp, blur = wallpaper(wall)
    with open(out, "wb") as o:
        o.write(data)

        def entry(name, payload=None, path=None):
            raw = name.encode()
            o.write(struct.pack("<I", len(raw)) + raw)
            if path is None:
                o.write(struct.pack("<Q", len(payload)))
                o.write(payload)
                return
            with open(path, "rb") as src:
                src.seek(0, 2)
                size = src.tell()
                src.seek(0)
                o.write(struct.pack("<Q", size))
                while True:
                    chunk = src.read(1 << 22)
                    if not chunk:
                        break
                    o.write(chunk)

        entry("bg/sharp.rgb", sharp)
        entry("bg/blur.rgb", blur)
        for spec in files:
            name, path = spec.split("=", 1)
            entry(name, path=path)
        o.write(struct.pack("<I", 0))
        o.write(b"SYNTHPK1" + struct.pack("<Q", start))


def main():
    if len(sys.argv) >= 3 and sys.argv[1] == "icon":
        icon(sys.argv[2])
    elif len(sys.argv) >= 5 and sys.argv[1] == "pack":
        pack(sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5:])
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
