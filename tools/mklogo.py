#!/usr/bin/env python3
"""Draws the SynthOS logo in its variants.

  mklogo.py system DIR      the wordmarks the system shows (DIR/synth-light.png on light glass, synth-dark.png on dark)
  mklogo.py sheet OUT.png   every variant on one sheet, for docs/BRAND.md

The wordmark is SYNTH in Inter Display Black, cut by two thin waves - the waves of the mark, a sun cut by two
waves - with the letters under the lower wave in the accent blue. Needs Pillow and the Inter fonts.
"""

import math
import os
import sys

from PIL import Image, ImageDraw, ImageFont

INTER = "/usr/share/fonts/opentype/inter/"
BLACK = INTER + "InterDisplay-Black.otf"
SEMI = INTER + "InterDisplay-SemiBold.otf"

INK_LIGHT = (29, 29, 31)  # on light backgrounds
INK_DARK = (245, 245, 247)  # on dark ones
BLUE = (0, 122, 255)
BLUE_DARK = (10, 132, 255)
SS = 4  # supersampling


def waves(v, u, height):
    """Coverage left by the two wave cuts at v (0 top .. 1 bottom of the capitals), u along the text (in heights),
    and whether the point is under the first wave."""
    cov, below = 1.0, False
    for k in range(2):
        mid = 0.5 + 0.2 * k + 0.035 * math.sin(u * 2.4 + 0.6 + k * 1.3)
        half = 0.034 - 0.006 * k
        cov *= min(max((abs(v - mid) - half) * height + 0.5, 0.0), 1.0)
        if k == 0:
            below = v > mid
    return cov, below


def wordmark(cap, ink, accent, text="SYNTH"):
    """The wordmark with capitals cap pixels tall, on a transparent background."""
    size = int(cap / 0.727 * SS)
    font = ImageFont.truetype(BLACK, size)
    left, top, right, bottom = font.getbbox(text)
    w, h = right - left + 2 * SS, bottom - top + 2 * SS
    mask = Image.new("L", (w, h), 0)
    ImageDraw.Draw(mask).text((SS - left, SS - top), text, font=font, fill=255)
    m = mask.load()
    ink_top, ink_bottom = SS, h - SS
    height = ink_bottom - ink_top
    out = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    o = out.load()
    for y in range(h):
        v = (y + 0.5 - ink_top) / height
        for x in range(w):
            a = m[x, y]
            if not a:
                continue
            cov, below = waves(v, (x - SS) / height, height)
            if cov <= 0:
                continue
            col = accent if below and accent else ink
            o[x, y] = col + (int(a * cov),)
    return out.resize((max(1, w // SS), max(1, h // SS)), Image.LANCZOS)


def mark(size, color):
    """The mark: a sun cut by two see-through waves."""
    n = size * SS
    img = Image.new("RGBA", (n, n), (0, 0, 0, 0))
    px = img.load()
    rad = n / 2 - SS
    c = n / 2
    for y in range(n):
        for x in range(n):
            qx, qy = x + 0.5 - c, y + 0.5 - c
            cov = min(max(0.5 * SS - (math.hypot(qx, qy) - rad), 0), SS) / SS
            if cov <= 0:
                continue
            u, v = qx / rad, qy / rad
            for k in range(2):
                mid = 0.18 + 0.36 * k + 0.07 * math.sin(u * 3.2 + 0.6 + k * 1.3)
                half = 0.075 - 0.01 * k
                cov *= min(max((abs(v - mid) - half) * rad / SS + 0.5, 0), 1)
            if cov > 0:
                px[x, y] = color + (int(255 * cov),)
    return img.resize((size, size), Image.LANCZOS)


def squircle(size, color):
    n = size * SS
    img = Image.new("RGBA", (n, n), (0, 0, 0, 0))
    ImageDraw.Draw(img).rounded_rectangle((0, 0, n - 1, n - 1), radius=int(n * 0.225), fill=color + (255,))
    return img.resize((size, size), Image.LANCZOS)


def app_icon(size, back, fore):
    icon = squircle(size, back)
    m = mark(int(size * 0.62), fore)
    icon.alpha_composite(m, ((size - m.width) // 2, (size - m.height) // 2))
    return icon


def monogram(size, back, ink, accent):
    """S in a squircle, cut by the waves."""
    icon = squircle(size, back)
    s = wordmark(int(size * 0.5), ink, accent, "S")
    icon.alpha_composite(s, ((size - s.width) // 2, (size - s.height) // 2))
    return icon


def lockup(cap, ink, accent, mark_color):
    w = wordmark(cap, ink, accent)
    m = mark(int(cap * 1.25), mark_color)
    out = Image.new("RGBA", (m.width + int(cap * 0.4) + w.width, max(m.height, w.height)), (0, 0, 0, 0))
    out.alpha_composite(m, (0, (out.height - m.height) // 2))
    out.alpha_composite(w, (m.width + int(cap * 0.4), (out.height - w.height) // 2))
    return out


def system(path):
    os.makedirs(path, exist_ok=True)
    wordmark(56, INK_LIGHT, BLUE).save(os.path.join(path, "synth-light.png"), optimize=True)
    wordmark(56, INK_DARK, BLUE_DARK).save(os.path.join(path, "synth-dark.png"), optimize=True)


def sheet(out):
    W, cell_h = 1200, 260
    light, dark, blue = (246, 246, 248), (28, 28, 30), BLUE
    rows = [
        [(light, wordmark(96, INK_LIGHT, BLUE)), (dark, wordmark(96, INK_DARK, BLUE_DARK))],
        [(light, wordmark(96, INK_LIGHT, None)), (blue, wordmark(96, (255, 255, 255), None))],
        [(light, lockup(72, INK_LIGHT, BLUE, BLUE)), (dark, lockup(72, INK_DARK, BLUE_DARK, BLUE_DARK))],
        [(light, mark(150, BLUE)), (dark, mark(150, INK_DARK)), (light, mark(150, INK_LIGHT))],
        [(light, app_icon(160, BLUE, (255, 255, 255))), (dark, app_icon(160, (255, 255, 255), BLUE)),
         (light, monogram(160, INK_LIGHT, (255, 255, 255), BLUE_DARK)),
         (dark, monogram(160, (255, 255, 255), INK_LIGHT, BLUE))],
    ]
    img = Image.new("RGB", (W, cell_h * len(rows)), (255, 255, 255))
    for r, row in enumerate(rows):
        cw = W // len(row)
        for i, (back, pic) in enumerate(row):
            box = Image.new("RGBA", (cw, cell_h), back + (255,))
            box.alpha_composite(pic, ((cw - pic.width) // 2, (cell_h - pic.height) // 2))
            img.paste(box.convert("RGB"), (i * cw, r * cell_h))
    img.save(out, optimize=True)


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "system":
        system(sys.argv[2])
    elif len(sys.argv) == 3 and sys.argv[1] == "sheet":
        sheet(sys.argv[2])
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
