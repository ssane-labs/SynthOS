#!/usr/bin/env python3
"""Draws the SynthOS desktop icons and symbols and writes them as compressed C source.

Icons are 64x64 ARGB (squircle app icons, folders, documents); symbols are monochrome
alpha masks at 16 and 32 px that the desktop tints at run time.
usage: tools/mkicons.py > kernel/gui/icons.c (needs Pillow); the app icons themselves go to
rootfs/system/icons.pak, which the desktop reads at start, so they do not weigh on the kernel image
"""
import math
import os
import sys

from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lz4pack  # noqa: E402

S = 256
SIZE = 96
INTER_BOLD = "/usr/share/fonts/opentype/inter/Inter-Bold.otf"
MONO_BOLD = "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf"
SANS_BOLD = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"


def font(path, size):
    try:
        return ImageFont.truetype(path, size)
    except OSError:
        return ImageFont.truetype(SANS_BOLD, size)


def blank(size=S):
    return Image.new("RGBA", (size, size), (0, 0, 0, 0))


def squircle_mask(box, n=5.0):
    x0, y0, x1, y1 = box
    w, h = x1 - x0, y1 - y0
    k = 4
    big = Image.new("L", (w * k, h * k), 0)
    px = big.load()
    a, b = w * k / 2, h * k / 2
    for y in range(h * k):
        dy = abs((y + 0.5 - b) / b) ** n
        if dy >= 1:
            continue
        span = a * (1 - dy) ** (1 / n)
        for x in range(int(a - span), int(a + span) + 1):
            if 0 <= x < w * k:
                px[x, y] = 255
    small = big.resize((w, h), Image.LANCZOS)
    mask = Image.new("L", (S, S), 0)
    mask.paste(small, (x0, y0))
    return mask


def rounded_mask(box, radius):
    mask = Image.new("L", (S * 4, S * 4), 0)
    x0, y0, x1, y1 = box
    ImageDraw.Draw(mask).rounded_rectangle([x0 * 4, y0 * 4, x1 * 4, y1 * 4], radius=radius * 4, fill=255)
    return mask.resize((S, S), Image.LANCZOS)


BODY = (24, 24, 232, 232)
GLYPH_SCALE = 0.88


def gradient(size, top, bottom):
    """A vertical blend from top to bottom."""
    w, h = size
    ramp = Image.linear_gradient("L").resize((w, h))
    a = Image.new("RGBA", size, top)
    b = Image.new("RGBA", size, bottom)
    return Image.composite(b, a, ramp)


def lighter(c, k):
    return tuple(int(c[i] + (255 - c[i]) * k) for i in range(3)) + (c[3],)


def page_base(emblem=None):
    """A sheet with its top right corner folded over, on a soft shadow, the emblem in front."""
    def sheet(d):
        d.rounded_rectangle([52, 20, 204, 236], radius=16, fill=255)
        d.polygon([(158, 16), (210, 16), (210, 68)], fill=0)
    mask = mask_of(sheet)
    img = blank()
    img.alpha_composite(colored(mask, (0, 0, 0, 60)).filter(ImageFilter.GaussianBlur(6)), (0, 5))
    img.alpha_composite(paint_of((hexc("ffffff"), hexc("eceff4")), mask))
    edge = ImageChops.subtract(mask, mask.filter(ImageFilter.MinFilter(3)))
    img.alpha_composite(colored(edge, (0, 0, 0, 40)))
    fold = mask_of(lambda d: d.rounded_rectangle([156, 20, 206, 70], radius=6, fill=255,
                                                 corners=(True, False, False, False)))
    fold = ImageChops.multiply(fold, mask_of(poly4([(156, 20), (156, 70), (206, 70)])))
    img.alpha_composite(colored(fold, (0, 0, 0, 50)).filter(ImageFilter.GaussianBlur(4)), (-2, 3))
    img.alpha_composite(paint_of((hexc("f4f6f9"), hexc("cfd5de")), fold))
    if emblem:
        emblem(img, ImageDraw.Draw(img))
    return img

def rr(d, box, r, fill=None, outline=None, width=1):
    d.rounded_rectangle(box, radius=r, fill=fill, outline=outline, width=width)


# ---------------------------------------------------------------- drawing helpers

class Scaled:
    """Draws on a 4x canvas with 256-unit coordinates, for smooth (antialiased) masks."""

    def __init__(self, d):
        self.d = d

    def __getattr__(self, name):
        orig = getattr(self.d, name)

        def call(*args, **kw):
            if name in ("arc", "pieslice", "chord"):
                args = [_scale4(args[0])] + list(args[1:])
            else:
                args = [_scale4(a) for a in args]
            for key in ("width", "radius"):
                if key in kw:
                    kw[key] = kw[key] * 4
            if "width" in kw:
                kw["width"] = int(round(kw["width"]))
            return orig(*args, **kw)
        return call


def _scale4(a):
    if isinstance(a, (list, tuple)):
        return type(a)(_scale4(v) for v in a)
    if isinstance(a, (int, float)):
        return a * 4
    return a


def mask_of(draw):
    """The coverage of what draw(d) paints with fill=255 / outline=255."""
    big = Image.new("L", (S * 4, S * 4), 0)
    draw(Scaled(ImageDraw.Draw(big)))
    return big.resize((S, S), Image.LANCZOS)


def colored(mask, color):
    img = Image.new("RGBA", (S, S), color[:3] + (255,))
    a = color[3] if len(color) > 3 else 255
    img.putalpha(mask.point(lambda v: v * a // 255))
    return img


def tint_mask(mask, top, bottom):
    img = gradient((S, S), top, bottom)
    img.putalpha(ImageChops.multiply(img.getchannel("A"), mask))
    return img


def rr4(box, r, outline=False, width=0):
    def draw(d):
        if outline:
            d.rounded_rectangle(box, radius=r, outline=255, width=width)
        else:
            d.rounded_rectangle(box, radius=r, fill=255)
    return draw


def ellipse4(box, outline=False, width=0):
    def draw(d):
        if outline:
            d.ellipse(box, outline=255, width=width)
        else:
            d.ellipse(box, fill=255)
    return draw


def poly4(pts):
    return lambda d: d.polygon(pts, fill=255)


def line4(pts, width):
    return lambda d: d.line(pts, fill=255, width=width, joint="curve")


def text4(s, path, size, xy):
    def draw(d):
        f = font(path, size * 4)
        d.d.text((xy[0] * 4, xy[1] * 4), s, font=f, fill=255)
    return draw


def gear_mask(cx, cy, r_out, r_in, teeth, hole):
    def draw(d):
        pts = []
        for i in range(teeth * 4):
            a = i * math.pi * 2 / (teeth * 4)
            r = r_out if (i % 4) in (0, 1) else r_in
            pts.append((cx + r * math.cos(a), cy + r * math.sin(a)))
        d.polygon(pts, fill=255)
        d.ellipse([cx - hole, cy - hole, cx + hole, cy + hole], fill=0)
    return draw


def gear_shape(d, cx, cy, r_out, r_in, teeth, fill, hole_r=0, hole=None):
    pts = []
    for i in range(teeth * 4):
        a = i * math.pi * 2 / (teeth * 4)
        r = r_out if (i % 4) in (0, 1) else r_in
        pts.append((cx + r * math.cos(a), cy + r * math.sin(a)))
    d.polygon(pts, fill=fill)
    if hole_r:
        d.ellipse([cx - hole_r, cy - hole_r, cx + hole_r, cy + hole_r], fill=hole)


def mirage_mask(size, cx, cy, r):
    """The SynthOS mark: a sun whose lower half breaks into two dune waves that draw an S."""
    m = Image.new("L", size, 0)
    d = ImageDraw.Draw(m)
    d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=255)
    for base, amp, thick, phase in ((0.10, 0.20, 0.15, 0.0), (0.50, 0.15, 0.12, math.pi)):
        top, bottom = [], []
        for i in range(0, 101):
            x = cx - r * 1.2 + 2.4 * r * i / 100
            t = (x - cx) / r
            y = cy + r * (base + amp * math.sin(t * math.pi * 0.9 + phase))
            top.append((x, y - r * thick / 2))
            bottom.append((x, y + r * thick / 2))
        d.polygon(top + bottom[::-1], fill=0)
    return m


def a(c, alpha=255):
    return c + (alpha,)


def top_rounded(box, r):
    return lambda d: d.rounded_rectangle(box, radius=r, fill=255, corners=(True, True, False, False))


def folder_base(emblem=None):
    """A folder: the back with its tab, a sheet of paper in it, and the lighter front with the emblem pressed in."""
    img = blank()
    back = ImageChops.lighter(rounded_mask((24, 52, 232, 214), 20), rounded_mask((24, 38, 106, 80), 14))
    img.alpha_composite(colored(back, (0, 0, 0, 60)).filter(ImageFilter.GaussianBlur(5)), (0, 4))
    img.alpha_composite(paint_of((hexc("5aaaf0"), hexc("2f7fd4")), back))
    sheet = rounded_mask((38, 60, 218, 150), 8)
    img.alpha_composite(colored(sheet, (0, 0, 0, 40)).filter(ImageFilter.GaussianBlur(3)), (0, -1))
    img.alpha_composite(paint_of((hexc("ffffff"), hexc("e6edf6")), sheet))
    front = rounded_mask((24, 78, 232, 220), 20)
    img.alpha_composite(colored(front, (0, 0, 0, 50)).filter(ImageFilter.GaussianBlur(4)), (0, -3))
    img.alpha_composite(paint_of((hexc("a6d8ff"), hexc("62b2f6")), front))
    hi, lo = bands(front, 4)
    img.alpha_composite(colored(ImageChops.multiply(hi, front), (255, 255, 255, 170)))
    img.alpha_composite(colored(ImageChops.multiply(lo, front), (20, 70, 140, 70)))
    if emblem:
        e = blank()
        emblem(e, ImageDraw.Draw(e))
        m = e.getchannel("A")
        img.alpha_composite(colored(ImageChops.offset(m, 0, 2), (255, 255, 255, 110)))
        img.alpha_composite(colored(m, (40, 116, 200, 210)))
    return img


def circle_badge(c_top, c_bottom, draw):
    m = mask_of(ellipse4((30, 30, 226, 226)))
    img = blank()
    img.alpha_composite(colored(m, (0, 0, 0, 60)).filter(ImageFilter.GaussianBlur(5)), (0, 4))
    img.alpha_composite(paint_of((c_top, c_bottom), m))
    img.alpha_composite(paint_of(((255, 255, 255, 110), (255, 255, 255, 0)), mask_of(gloss((30, 30, 226, 226)))))
    g = blank()
    draw(g, ImageDraw.Draw(g))
    sh = Image.new("RGBA", (S, S), (0, 0, 0, 255))
    sh.putalpha(g.getchannel("A").point(lambda v: v * 70 // 255).filter(ImageFilter.GaussianBlur(5)))
    img.alpha_composite(Image.composite(sh, blank(), m), (0, 3))
    img.alpha_composite(g)
    hi, lo = bands(m, 4)
    img.alpha_composite(colored(ImageChops.multiply(hi, m), (255, 255, 255, 120)))
    img.alpha_composite(colored(ImageChops.multiply(lo, m), (0, 0, 0, 50)))
    return img


def folder_icon():
    return folder_base()


def home_folder_icon():
    def emblem(img, d):
        d.polygon([(128, 100), (178, 146), (166, 146), (166, 190), (90, 190), (90, 146), (78, 146)], fill=(0, 0, 0, 255))
    return folder_base(emblem)


def apps_folder_icon():
    def emblem(img, d):
        d.line([(100, 192), (128, 112), (156, 192)], fill=(0, 0, 0, 255), width=12)
        d.line([(108, 166), (148, 166)], fill=(0, 0, 0, 255), width=10)
    return folder_base(emblem)


def docs_folder_icon():
    def emblem(img, d):
        rr(d, (100, 108, 156, 192), 6, outline=(0, 0, 0, 255), width=8)
        for y in (130, 148, 166):
            d.line([(110, y), (146, y)], fill=(0, 0, 0, 255), width=6)
    return folder_base(emblem)


def desktop_folder_icon():
    def emblem(img, d):
        rr(d, (90, 112, 166, 168), 6, outline=(0, 0, 0, 255), width=8)
        d.line([(128, 168), (128, 186)], fill=(0, 0, 0, 255), width=8)
        d.line([(108, 190), (148, 190)], fill=(0, 0, 0, 255), width=8)
    return folder_base(emblem)


def downloads_folder_icon():
    def emblem(img, d):
        d.ellipse([92, 112, 164, 184], outline=(0, 0, 0, 255), width=8)
        d.line([(128, 124), (128, 170)], fill=(0, 0, 0, 255), width=8)
        d.line([(110, 152), (128, 172), (146, 152)], fill=(0, 0, 0, 255), width=8)
    return folder_base(emblem)


def text_doc():
    def emblem(img, d):
        for i, w in enumerate([90, 104, 80, 98, 60, 92, 70]):
            y = 92 + i * 18
            d.line([(76, y), (76 + w, y)], fill=(160, 166, 178, 255), width=6)
    return page_base(emblem)


def blank_doc():
    return page_base()


def image_doc():
    def emblem(img, d):
        rr(d, (72, 96, 184, 196), 14, fill=(170, 196, 228, 255))
        d.polygon([(72, 196), (112, 140), (146, 176), (162, 158), (184, 196)], fill=(122, 156, 136, 255))
        d.ellipse([146, 108, 170, 132], fill=(232, 196, 120, 255))
    return page_base(emblem)


def dll_doc():
    def emblem(img, d):
        gear_shape(d, 128, 148, 48, 38, 10, (130, 136, 150, 255), 16, (255, 255, 255, 255))
    return page_base(emblem)


def dos_doc():
    def emblem(img, d):
        rr(d, (70, 100, 186, 190), 16, fill=(44, 45, 50, 255))
        f = font(MONO_BOLD, 34)
        d.text((80, 126), "C:\\>", font=f, fill=(200, 200, 205, 255))
    return page_base(emblem)


def sx_doc():
    def emblem(img, d):
        rr(d, (78, 110, 178, 180), 18, fill=(126, 112, 178, 255))
        f = font(INTER_BOLD, 44)
        d.text((92, 118), "SX", font=f, fill=(255, 255, 255, 255))
    return page_base(emblem)


def script_doc():
    def emblem(img, d):
        rr(d, (74, 106, 182, 184), 16, fill=(44, 45, 50, 255))
        f = font(MONO_BOLD, 40)
        d.text((88, 118), ">_", font=f, fill=(170, 222, 184, 255))
    return page_base(emblem)


def warning_icon():
    img = blank()
    mask = Image.new("L", (S * 4, S * 4), 0)
    md = ImageDraw.Draw(mask)
    tri = [(128, 34), (230, 210), (26, 210)]
    md.polygon([(x * 4, y * 4) for x, y in tri], fill=255)
    md.line([(x * 4, y * 4) for x, y in tri + tri[:1]], fill=255, width=40, joint="curve")
    mask = mask.resize((S, S), Image.LANCZOS)
    img.alpha_composite(colored(mask, (0, 0, 0, 60)).filter(ImageFilter.GaussianBlur(5)), (0, 4))
    img.alpha_composite(paint_of((hexc("ffd65c"), hexc("f2a516")), mask))
    hi, lo = bands(mask, 4)
    img.alpha_composite(colored(ImageChops.multiply(hi, mask), (255, 255, 255, 140)))
    img.alpha_composite(colored(ImageChops.multiply(lo, mask), (120, 60, 0, 60)))
    d = ImageDraw.Draw(img)
    rr(d, (118, 92, 138, 166), 10, fill=(60, 54, 44, 255))
    d.ellipse([116, 176, 140, 200], fill=(60, 54, 44, 255))
    return img


def user_icon():
    def draw(img, d):
        d.ellipse([88, 62, 168, 142], fill=(255, 255, 255, 255))
        d.ellipse([52, 150, 204, 290], fill=(255, 255, 255, 255))
    img = blank()
    mask = Image.new("L", (S * 4, S * 4), 0)
    ImageDraw.Draw(mask).ellipse([16 * 4, 16 * 4, 240 * 4, 240 * 4], fill=255)
    mask = mask.resize((S, S), Image.LANCZOS)
    img.alpha_composite(colored(mask, (0, 0, 0, 50)).filter(ImageFilter.GaussianBlur(5)), (0, 4))
    img.alpha_composite(paint_of((hexc("c3c8d2"), hexc("838a97")), mask))
    g = blank()
    draw(g, ImageDraw.Draw(g))
    clip = blank()
    clip.paste(g, (0, 0), mask)
    img.alpha_composite(clip)
    return img


def trash_icon(full=False):
    """A tapered bin with a rounded foot: a thick oval rim over the dark opening, rounded slots pressed into
    the side, and a soft cylinder light; when full, crumpled paper shows over the rim."""
    img = blank()
    img.alpha_composite(colored(mask_of(ellipse4((70, 210, 186, 236))), (0, 0, 0, 70))
                        .filter(ImageFilter.GaussianBlur(6)))
    tl, tr, bl, br, ty, by = 60, 196, 80, 176, 78, 222

    def body_draw(d):
        d.polygon([(tl, ty), (tr, ty), (br + 1, by - 22), (bl - 1, by - 22)], fill=255)
        d.rounded_rectangle((bl - 1, by - 44, br + 1, by), radius=22, fill=255)
    body = mask_of(body_draw)
    profile = Image.new("L", (S, 1))
    for x in range(S):
        t = (x - 128) / 74.0
        v = 1 - min(1.0, abs(t)) ** 2.2
        hl = math.exp(-((t + 0.34) / 0.16) ** 2)
        profile.putpixel((x, 0), int(min(255, 178 + 66 * v + 22 * hl)))
    shade = profile.resize((S, S))
    grey = Image.merge("RGBA", (shade.point(lambda v: v - 4), shade.point(lambda v: v - 2), shade,
                                Image.new("L", (S, S), 255)))
    layer = Image.composite(grey, blank(), body)
    fall = gradient((S, S), (0, 0, 0, 0), (0, 0, 0, 40))
    layer.alpha_composite(Image.composite(fall, blank(), body))
    slots = Image.new("L", (S, S), 0)
    n = 7
    for i in range(n):
        f = (i + 0.5) / n
        x0, x1 = tl + 16 + (tr - tl - 32) * f, bl + 12 + (br - bl - 24) * f
        slots = ImageChops.lighter(slots, mask_of(line4([(x0, 104), (x1, 196)], 8)))
        slots = ImageChops.lighter(slots, mask_of(ellipse4((x0 - 4.5, 99.5, x0 + 4.5, 108.5))))
        slots = ImageChops.lighter(slots, mask_of(ellipse4((x1 - 4.5, 191.5, x1 + 4.5, 200.5))))
    lip = ImageChops.subtract(ImageChops.offset(slots, 2, 2), slots)
    layer.alpha_composite(colored(ImageChops.multiply(lip, body), (255, 255, 255, 200)))
    layer.alpha_composite(tint_mask(ImageChops.multiply(slots, body), (158, 162, 172, 255), (182, 186, 194, 255)))
    inner = ImageChops.subtract(slots, ImageChops.offset(slots, 0, 3))
    layer.alpha_composite(colored(ImageChops.multiply(inner, body), (80, 84, 94, 110)))
    edge = ImageChops.subtract(body, body.filter(ImageFilter.MinFilter(3)))
    layer.alpha_composite(colored(edge, (70, 74, 84, 110)))
    img.alpha_composite(layer)
    rim_box, hole_box = (50, 58, 206, 100), (64, 65, 192, 91)
    rim, hole = mask_of(ellipse4(rim_box)), mask_of(ellipse4(hole_box))
    img.alpha_composite(tint_mask(rim, (252, 252, 253, 255), (200, 202, 210, 255)))
    img.alpha_composite(tint_mask(hole, (52, 54, 62, 255), (104, 108, 118, 255)))
    if full:
        paper = blank()
        balls = [(90, 60, 33, 1), (168, 60, 31, 3), (128, 46, 36, 2)]
        for cx, cy, r, seed in balls:
            pts = []
            for i in range(18):
                ang = math.tau * i / 18
                jit = 0.84 + 0.16 * ((i * 7 + seed * 5) % 5) / 4
                pts.append((cx + math.cos(ang) * r * jit, cy + math.sin(ang) * r * jit * 0.92))
            m = mask_of(poly4(pts)).filter(ImageFilter.GaussianBlur(0.6))
            paper.alpha_composite(colored(m, (0, 0, 0, 60)).filter(ImageFilter.GaussianBlur(3)), (0, 3))
            paper.alpha_composite(paint_of(radial(cx - r * 0.35, cy - r * 0.4, r * 1.6, hexc("ffffff"), hexc("d8dce4")), m))
            creases = blank()
            for i in range(5):
                ang = math.tau * (i * 0.23 + seed * 0.11)
                x0, y0 = cx + math.cos(ang) * r * 0.75, cy + math.sin(ang) * r * 0.7
                x1, y1 = cx + math.cos(ang + 2.4) * r * 0.25, cy + math.sin(ang + 2.4) * r * 0.25
                creases.alpha_composite(colored(mask_of(line4([(x0, y0), (x1, y1)], 2.2)), (160, 166, 178, 80)))
                creases.alpha_composite(colored(mask_of(line4([(x0 + 1.5, y0 + 1.5), (x1 + 1.5, y1 + 1.5)], 1.5)),
                                                (255, 255, 255, 200)))
            paper.alpha_composite(Image.composite(creases, blank(), m))
        clip = ImageChops.lighter(mask_of(rr4((0, 0, 256, 78), 0)), hole)
        img.alpha_composite(Image.composite(paper, blank(), clip))
    front = ImageChops.multiply(ImageChops.subtract(rim, hole), mask_of(rr4((0, 77, 256, 256), 0)))
    img.alpha_composite(tint_mask(front, (250, 250, 252, 255), (212, 214, 222, 255)))
    hole_edge = ImageChops.subtract(hole.filter(ImageFilter.MaxFilter(3)), hole)
    img.alpha_composite(colored(ImageChops.multiply(hole_edge, mask_of(rr4((0, 0, 256, 79), 0))), (150, 154, 164, 200)))
    rim_edge = ImageChops.subtract(rim, rim.filter(ImageFilter.MinFilter(3)))
    img.alpha_composite(colored(rim_edge, (90, 94, 104, 130)))
    return img


def trash_full_icon():
    return trash_icon(True)


# ---------------------------------------------------------------- detailed app icons
#
# Drawn like real objects on a colored squircle: a rich vertical gradient lit from above, objects with their
# own gradients, a bevel (light along the top edge, shade along the bottom), soft contact shadows and small
# details. The designs are SynthOS's own.

def hexc(s, alpha=255):
    s = s.lstrip("#")
    return (int(s[0:2], 16), int(s[2:4], 16), int(s[4:6], 16), alpha)


def radial(cx, cy, r, inner, outer):
    """inner at (cx, cy) fading to outer at distance r."""
    k = 64
    small = Image.new("L", (k, k), 0)
    px = small.load()
    for y in range(k):
        for x in range(k):
            dx, dy = (x + 0.5) * S / k - cx, (y + 0.5) * S / k - cy
            px[x, y] = int(255 * min(1.0, math.hypot(dx, dy) / r))
    ramp = small.resize((S, S), Image.BICUBIC)
    return Image.composite(Image.new("RGBA", (S, S), outer), Image.new("RGBA", (S, S), inner), ramp)


def paint_of(p, m):
    """p is a color, a (top, bottom) pair or an image; returns it cut to the mask m."""
    if isinstance(p, Image.Image):
        img = p.copy()
    elif isinstance(p[0], tuple):
        img = gradient((S, S), p[0], p[1])
    else:
        img = Image.new("RGBA", (S, S), p)
    img.putalpha(ImageChops.multiply(img.getchannel("A"), m))
    return img


def bands(m, k):
    """Light along the top inside edge and shade along the bottom inside edge of a shape."""
    top = ImageChops.subtract(m, ImageChops.offset(m, 0, k))
    bottom = ImageChops.subtract(m, ImageChops.offset(m, 0, -k))
    return top.filter(ImageFilter.GaussianBlur(k / 2)), bottom.filter(ImageFilter.GaussianBlur(k / 2))


_DIAG = []


def diag_light():
    """Where light catches a glass edge: strong at the top left, weaker at the bottom right."""
    if not _DIAG:
        k = 64
        small = Image.new("L", (k, k), 0)
        px = small.load()
        for y in range(k):
            for x in range(k):
                v = (x + y + 1) / (2 * k)
                tl = max(0.0, 1 - 2.2 * v) ** 0.7
                br = max(0.0, 2.2 * v - 1.2) ** 0.7 * 0.6
                px[x, y] = int(255 * min(1.0, max(tl, br) + 0.12))
        _DIAG.append(small.resize((S, S), Image.BICUBIC))
    return _DIAG[0]


def specular(m, width=3):
    """A thin bright band just inside the edge of a shape, lit from the top left like the rim of thick glass."""
    edge = ImageChops.subtract(m, m.filter(ImageFilter.MinFilter(width * 2 + 1))).filter(ImageFilter.GaussianBlur(0.7))
    return ImageChops.multiply(edge, diag_light())


def deepen(c, base, k):
    return tuple(int(c[i] * (1 - k) + base[i] * k) for i in range(3)) + (c[3] if len(c) > 3 else 255,)


def rotated(draw, angle, cx=128, cy=128):
    m = mask_of(draw)
    return m.rotate(angle, resample=Image.BICUBIC, center=(cx, cy))


class Tile:
    """An app icon as the desktop stores it: the squircle's background colors (light and dark) and everything drawn
    over it as one transparent layer, so the kernel paints the background in either mode and lays the layer on top."""

    def __init__(self, fg, top, bottom, glow, box):
        self.fg, self.top, self.bottom, self.glow, self.box = fg, top, bottom, glow, box
        self.dtop, self.dbottom = deepen(top, (44, 44, 50), 0.80), deepen(bottom, (14, 14, 17), 0.88)
        self.dglow = glow // 4

    def background(self, dark=False):
        top, bottom, glow = (self.dtop, self.dbottom, self.dglow) if dark else (self.top, self.bottom, self.glow)
        img = gradient((S, S), top, bottom)
        if glow:
            x0, y0, x1, y1 = self.box
            img.alpha_composite(radial((x0 + x1) / 2, y0, (y1 - y0) * 0.9, (255, 255, 255, glow), (255, 255, 255, 0)))
        return img

    def flatten(self, dark=False):
        out = blank()
        out.alpha_composite(Image.composite(self.background(dark), blank(), squircle_mask(self.box)))
        out.alpha_composite(self.fg)
        return out


# The icons in one color each: the tile follows the theme (near white, or graphite in dark mode) and everything on
# it keeps its light and shade but takes the icon's one accent hue; greys and whites stay as they are.
MONO = True
# each icon's one color, after what it does
ACCENTS = {"notepad_art": "f5b800", "terminal_art": "30d158", "mines_art": "34c759", "logo_art": "ff9f0a",
           "files_art": "0a84ff", "launchpad_art": "5e5ce6", "photos_art": "ff375f", "music_art": "ff2d55",
           "video_art": "af52de", "viewer_art": "0a84ff", "store_art": "0a84ff", "code_art": "5e5ce6",
           "games_art": "ff453a", "clock_art": "ff9f0a", "weather_art": "0a84ff", "notes_art": "ffcc00",
           "console_art": "ffb000", "diskutil_art": "0a84ff", "timeline_art": "af52de", "reader_art": "ff3b30",
           "assistant_art": "bf5af2", "mail_art": "0a84ff", "calendar_art": "ff3b30", "netdrive_art": "64d2ff",
           "exe_art": "0a84ff", "settings_art": "8e8e93"}
LIGHT_TILE = ((251, 251, 253, 255), (226, 228, 234, 255))
DARK_TILE = ((62, 62, 68, 255), (30, 30, 34, 255))


def hue_of(c):
    import colorsys
    h, sat, v = colorsys.rgb_to_hsv(c[0] / 255, c[1] / 255, c[2] / 255)
    return h, sat


def mono_recolor(img, accent):
    import numpy as np
    import colorsys
    ah, asat, av = colorsys.rgb_to_hsv(accent[0] / 255, accent[1] / 255, accent[2] / 255)
    a = img.getchannel("A")
    hsv = np.array(img.convert("RGB").convert("HSV")).astype(np.int32)
    sat = hsv[..., 1]
    colored_px = sat > 46
    hsv[..., 0] = np.where(colored_px, int(ah * 255), hsv[..., 0])
    hsv[..., 1] = np.where(colored_px, np.maximum(sat, int(asat * 200)), sat)
    out = Image.fromarray(hsv.astype(np.uint8), "HSV").convert("RGB").convert("RGBA")
    out.putalpha(a)
    return out


class Art:
    def __init__(self, top, bottom, box=BODY, glow=70, accent=None):
        self.accent = accent
        self.box = box
        self.mask = squircle_mask(box)
        self.top, self.bottom, self.glow = top, bottom, glow
        self.img = blank()

    def m(self, shape):
        return shape if isinstance(shape, Image.Image) else mask_of(shape)

    def shadow(self, shape, alpha=70, blur=6, dy=5, dx=0):
        sh = colored(self.m(shape), (0, 0, 0, alpha)).filter(ImageFilter.GaussianBlur(blur))
        self.img.alpha_composite(sh, (dx, dy))
        return self

    def put(self, shape, paint, shadow=0, bevel=0, light=110, shade=60, stroke=None, blur=0):
        m = self.m(shape)
        if shadow:
            self.shadow(m, shadow, 4 + shadow // 20, 3 + shadow // 25)
        layer = paint_of(paint, m)
        if blur:
            layer = layer.filter(ImageFilter.GaussianBlur(blur))
        self.img.alpha_composite(layer)
        if bevel:
            hi, lo = bands(m, bevel)
            self.img.alpha_composite(colored(ImageChops.multiply(hi, m), (255, 255, 255, light * 2 // 3)))
            self.img.alpha_composite(colored(ImageChops.multiply(lo, m), (0, 0, 0, shade * 2 // 3)))
            self.img.alpha_composite(colored(specular(m, 2), (255, 255, 255, min(255, light + 90))))
        if stroke:
            edge = ImageChops.subtract(m, m.filter(ImageFilter.MinFilter(3)))
            self.img.alpha_composite(colored(edge, stroke))
        return self

    def clip(self, shape, paint, within):
        """paint the shape only where the mask within is."""
        m = ImageChops.multiply(self.m(shape), self.m(within))
        self.img.alpha_composite(paint_of(paint, m))
        return self

    def done(self, shadow=60):
        """The finished tile: a soft sheen over the top, the bright glass rim, a faint inner glow, the shadow below."""
        top = blank()
        x0, y0, x1, y1 = self.box
        # the picture sits a little inside the tile, with more room around it
        k = GLYPH_SCALE
        n = int(round(S * k))
        art = self.img.resize((n, n), Image.LANCZOS)
        cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
        top.alpha_composite(art, (int(round(cx - cx * k)), int(round(cy - cy * k))))
        top.alpha_composite(paint_of(((255, 255, 255, 42), (255, 255, 255, 0)), mask_of(rr4((0, 0, 256, y0 + (y1 - y0) * 0.5), 0))))
        inner = ImageChops.subtract(self.mask, self.mask.filter(ImageFilter.MinFilter(17))).filter(ImageFilter.GaussianBlur(4))
        top.alpha_composite(colored(inner, (255, 255, 255, 24)))
        top.alpha_composite(colored(bands(self.mask, 4)[1], (0, 0, 0, 34)))
        top.alpha_composite(colored(specular(self.mask, 3), (255, 255, 255, 215)))
        fg = blank()
        if shadow:
            sh = colored(self.mask, (0, 0, 0, shadow * 3 // 4)).filter(ImageFilter.GaussianBlur(5))
            out = blank()
            out.alpha_composite(sh, (0, 4))
            out.putalpha(ImageChops.multiply(out.getchannel("A"), ImageChops.invert(self.mask)))
            fg.alpha_composite(out)
        fg.alpha_composite(Image.composite(top, blank(), self.mask))
        if not MONO:
            return Tile(fg, self.top, self.bottom, self.glow, self.box)
        acc = self.accent
        if acc is None:
            import inspect
            acc = ACCENTS.get(inspect.stack()[1].function)
            acc = hexc(acc) if acc else None
        if acc is None:
            mid = tuple((self.top[i] + self.bottom[i]) // 2 for i in range(3))
            acc = mid if hue_of(mid)[1] > 0.2 else hexc("0a84ff")
        t = Tile(mono_recolor(fg, acc), LIGHT_TILE[0], LIGHT_TILE[1], 0, self.box)
        t.dtop, t.dbottom, t.dglow = DARK_TILE[0], DARK_TILE[1], 0
        return t


def gloss(box):
    """The soft reflection on the upper half of a round or glassy object."""
    x0, y0, x1, y1 = box
    return ellipse4((x0 + (x1 - x0) * 0.12, y0 + (y1 - y0) * 0.04, x1 - (x1 - x0) * 0.12, y0 + (y1 - y0) * 0.5))


def terminal_art():
    art = Art(hexc("eceef2"), hexc("a9adb6"))
    art.put(rr4((40, 48, 216, 208), 22), (hexc("50545c"), hexc("2a2c31")), 60, 3)
    art.put(rr4((46, 66, 210, 202), 16), (hexc("23262c"), hexc("0b0c0e")))
    for i, c in enumerate(("ff5f57", "febc2e", "28c840")):
        art.put(ellipse4((54 + i * 15, 53, 64 + i * 15, 63)), hexc(c))
    art.put(line4([(68, 98), (98, 122), (68, 146)], 13), (hexc("f4f5f7"), hexc("c9ccd2")))
    art.put(rr4((108, 140, 156, 153), 4), (hexc("f4f5f7"), hexc("c9ccd2")))
    art.put(rr4((68, 172, 188, 178), 3), (255, 255, 255, 40))
    art.put(rr4((50, 70, 206, 120), 14), ((255, 255, 255, 28), (255, 255, 255, 0)))
    return art.done()


def settings_art():
    art = Art(hexc("e6e8ec"), hexc("8d929c"))
    art.put(ellipse4((40, 40, 216, 216)), (hexc("7a7f89"), hexc("3f434a")), 50, 3, 70, 60)
    art.put(gear_mask(128, 128, 82, 68, 16, 0), radial(110, 96, 110, hexc("ffffff"), hexc("9ca1ab")), 70, 3)
    art.put(ellipse4((76, 76, 180, 180)), (hexc("5e636c"), hexc("2c2f35")), 0, 3, 60, 40)
    art.put(gear_mask(128, 128, 46, 38, 10, 0), radial(116, 108, 64, hexc("f4f5f7"), hexc("8a8f98")), 40, 2)
    art.put(ellipse4((110, 110, 146, 146)), (hexc("4a4e56"), hexc("6c717a")), 0, 2)
    art.put(ellipse4((120, 120, 136, 136)), (hexc("d8dbe0"), hexc("a4a9b2")))
    return art.done()


def notepad_art():
    art = Art(hexc("fffdf6"), hexc("efe9d8"), glow=0)
    art.put(top_rounded((24, 24, 232, 84), 44), (hexc("ffd95a"), hexc("f3b313")), 0, 3, 90, 40)
    art.put(rr4((24, 82, 232, 88), 0), (0, 0, 0, 40), blur=2)
    for i in range(6):
        art.put(ellipse4((52 + i * 28, 60, 62 + i * 28, 70)), (hexc("b88a10"), hexc("e0ae2a")))
    for i in range(6):
        y = 110 + i * 19
        art.put(rr4((44, y, 212, y + 2.4), 1.2), hexc("c9d6ea"))
    art.put(rr4((70, 92, 72.5, 224), 1), hexc("f1a3a3"))
    pencil = rotated(rr4((78, 120, 238, 142), 4), 38, 150, 140)
    art.shadow(pencil, 70, 5, 6)
    art.clip(rotated(rr4((78, 120, 238, 142), 4), 38, 150, 140), (hexc("ffcc33"), hexc("e99a00")), pencil)
    art.clip(rotated(rr4((206, 120, 238, 142), 4), 38, 150, 140), (hexc("f7a6b4"), hexc("e07a8c")), pencil)
    art.clip(rotated(rr4((196, 120, 208, 142), 0), 38, 150, 140), (hexc("d9dce2"), hexc("9aa0aa")), pencil)
    tip = rotated(poly4([(78, 120), (78, 142), (52, 131)]), 38, 150, 140)
    art.put(tip, (hexc("f3d3a1"), hexc("d9a868")))
    art.put(rotated(poly4([(62, 126), (62, 136), (52, 131)]), 38, 150, 140), hexc("3a3a3e"))
    art.clip(rotated(rr4((78, 120, 196, 126), 0), 38, 150, 140), (255, 255, 255, 90), pencil)
    return art.done()


def photos_art():
    """Two instant photos, the front one a sunny lake view."""
    art = Art(hexc("ffffff"), hexc("e3e6ec"))
    back = rotated(rr4((60, 52, 200, 204), 8), 12)
    art.put(back, (hexc("ffffff"), hexc("eceef2")), 60, 2)
    art.clip(rotated(rr4((72, 64, 188, 166), 3), 12), (hexc("ffb36b"), hexc("ff6f91")), back)
    front = rotated(rr4((52, 58, 192, 212), 8), -8)
    art.put(front, (hexc("ffffff"), hexc("f0f1f4")), 80, 2)
    pic = rotated(rr4((64, 70, 180, 172), 3), -8)
    art.clip(pic, (hexc("7fd1ff"), hexc("d9f2ff")), front)
    art.clip(rotated(ellipse4((136, 82, 162, 108)), -8), radial(146, 92, 18, hexc("fff6c2"), hexc("ffc531")), pic)
    art.clip(rotated(poly4([(60, 160), (98, 108), (124, 138), (146, 116), (186, 160)]), -8),
             (hexc("5ccf7b"), hexc("23894a")), pic)
    art.clip(rotated(rr4((60, 150, 186, 176), 0), -8), (hexc("4aa8e8"), hexc("2a74c8")), pic)
    art.clip(rotated(rr4((70, 156, 120, 159), 1), -8), (255, 255, 255, 140), pic)
    return art.done()


def viewer_art():
    """A picture under a magnifying glass."""
    art = Art(hexc("f4f7fb"), hexc("cfd7e2"))
    card = rr4((44, 56, 186, 186), 12)
    art.put(card, (hexc("ffffff"), hexc("eef1f5")), 60, 2)
    art.clip(rr4((56, 68, 174, 174), 6), (hexc("8fd6ff"), hexc("e6f6ff")), card)
    art.clip(poly4([(56, 174), (96, 116), (122, 144), (142, 124), (174, 174)]), (hexc("7bd88f"), hexc("2f9b57")), card)
    art.put(line4([(168, 168), (208, 208)], 22), (hexc("4b4f58"), hexc("1d1f24")), 60)
    lens = ellipse4((104, 104, 188, 188))
    art.put(lens, (hexc("e9f6ff", 120), hexc("bfe3ff", 90)), 50)
    art.put(ellipse4((104, 104, 188, 188), True, 10), (hexc("e3e6ea"), hexc("8d939d")), 0, 2)
    art.put(gloss((112, 112, 180, 180)), ((255, 255, 255, 150), (255, 255, 255, 0)))
    return art.done()


def code_art():
    """An editor window with colored code and a tag in front."""
    art = Art(hexc("3a3d52"), hexc("15161f"))
    art.put(rr4((40, 48, 216, 196), 16), (hexc("262838"), hexc("181925")), 60, 2, 40)
    for i, c in enumerate(("ff5f57", "febc2e", "28c840")):
        art.put(ellipse4((52 + i * 14, 58, 61 + i * 14, 67)), hexc(c))
    lines = [(56, 60, "ff7ab6"), (56, 110, "7cc4ff"), (72, 90, "ffd166"), (72, 130, "8ef0a5"), (56, 80, "b69cff"),
             (72, 104, "7cc4ff")]
    for i, (x, w, c) in enumerate(lines):
        y = 82 + i * 17
        art.put(rr4((x, y, x + w, y + 7), 3.5), hexc(c))
    art.put(rr4((118, 150, 226, 214), 18), (hexc("8b7bff"), hexc("5236e0")), 70, 3)
    art.put(line4([(150, 166), (136, 182), (150, 198)], 8), hexc("ffffff"))
    art.put(line4([(194, 166), (208, 182), (194, 198)], 8), hexc("ffffff"))
    art.put(line4([(178, 162), (166, 202)], 7), hexc("e5dcff"))
    return art.done()


def exe_art():
    art = Art(hexc("e6e9ee"), hexc("9ca3ae"))
    art.put(rr4((44, 58, 212, 200), 16), (hexc("ffffff"), hexc("eef1f5")), 70, 2)
    art.put(top_rounded((44, 58, 212, 88), 16), (hexc("e9ecf1"), hexc("d2d7de")))
    for i, c in enumerate(("ff5f57", "febc2e", "28c840")):
        art.put(ellipse4((56 + i * 16, 67, 67 + i * 16, 78)), hexc(c))
    art.put(rr4((60, 104, 120, 184), 8), (hexc("6cc0ff"), hexc("1a6fe0")))
    for i, w in enumerate((70, 56, 64, 44)):
        art.put(rr4((132, 108 + i * 20, 132 + w, 116 + i * 20), 4), hexc("c9ced6"))
    return art.done()


def computer_art():
    """An internal disk seen a little from above: a brushed aluminium block, its lit top, a green light in front."""
    img = blank()
    block = mask_of(rr4((26, 60, 230, 200), 26))
    img.alpha_composite(colored(block, (0, 0, 0, 80)).filter(ImageFilter.GaussianBlur(8)), (0, 8))
    img.alpha_composite(paint_of((hexc("d9dde3"), hexc("8e949e")), block))
    top = mask_of(rr4((26, 60, 230, 136), 26))
    img.alpha_composite(paint_of((hexc("fbfcfd"), hexc("d6dae0")), top))
    streaks = Image.new("L", (S, 1))
    for x in range(S):
        streaks.putpixel((x, 0), int(128 + 16 * math.sin(x * 1.3) + 10 * math.sin(x * 3.7 + 1)))
    streaks = streaks.resize((S, S))
    img.alpha_composite(paint_of(Image.merge("RGBA", (streaks, streaks, streaks, Image.new("L", (S, S), 30))), top))
    img.alpha_composite(paint_of((0, 0, 0, 70), mask_of(rr4((40, 134, 216, 137), 1))))
    img.alpha_composite(paint_of((255, 255, 255, 120), mask_of(rr4((40, 137, 216, 139), 1))))
    hi, lo = bands(block, 4)
    img.alpha_composite(colored(ImageChops.multiply(hi, block), (255, 255, 255, 190)))
    img.alpha_composite(colored(ImageChops.multiply(lo, block), (0, 0, 0, 80)))
    for i in range(5):
        img.alpha_composite(paint_of((0, 0, 0, 55), mask_of(rr4((52 + i * 14, 160, 60 + i * 14, 182), 4))))
    img.alpha_composite(colored(mask_of(ellipse4((186, 160, 210, 184))), (60, 230, 120, 120)).filter(ImageFilter.GaussianBlur(5)))
    img.alpha_composite(paint_of(radial(196, 170, 10, hexc("d8ffe2"), hexc("1fb455")), mask_of(ellipse4((190, 164, 206, 180)))))
    return img


def clock_art():
    """A white dial with black hands and an orange second hand."""
    art = Art(hexc("2c2d33"), hexc("0c0c0f"))
    art.put(ellipse4((30, 30, 226, 226)), (hexc("ffffff"), hexc("e4e6ea")), 50, 3)
    cx = cy = 128

    def ticks(d):
        for i in range(60):
            a = math.radians(i * 6)
            r0 = 80 if i % 5 else 72
            d.line([(cx + r0 * math.sin(a), cy - r0 * math.cos(a)), (cx + 88 * math.sin(a), cy - 88 * math.cos(a))],
                   fill=255, width=6 if i % 5 == 0 else 2)
    art.put(ticks, hexc("1c1c1e"))

    def numerals(d):
        f = font(INTER_BOLD, 22 * 4)
        for h in range(1, 13):
            a = math.radians(h * 30)
            x, y = cx + 58 * math.sin(a), cy - 58 * math.cos(a)
            d.text((x, y), str(h), font=f, fill=255, anchor="mm")
    art.put(numerals, hexc("1c1c1e"))
    art.put(line4([(cx, cy), (cx - 32, cy - 40)], 12), hexc("1c1c1e"))
    art.put(line4([(cx, cy), (cx + 52, cy - 50)], 9), hexc("1c1c1e"))
    art.put(line4([(cx - 18, cy + 26), (cx + 40, cy - 56)], 4), hexc("ff9f0a"))
    art.put(ellipse4((cx - 9, cy - 9, cx + 9, cy + 9)), hexc("ff9f0a"))
    return art.done()


def weather_art():
    """A sun half behind a cloud on a blue sky."""
    art = Art(hexc("4aa3ff"), hexc("1b5fd1"))
    art.put(ellipse4((52, 50, 148, 146)), (hexc("ffe36b"), hexc("ffb21e")), 60, 3)
    art.put(ellipse4((40, 38, 160, 158)), (255, 220, 90, 70), blur=10)

    def cloud(d):
        d.ellipse([66, 116, 146, 196], fill=255)
        d.ellipse([112, 92, 204, 184], fill=255)
        d.ellipse([168, 132, 224, 188], fill=255)
        d.rounded_rectangle([66, 150, 224, 198], radius=24, fill=255)
    art.put(cloud, (hexc("ffffff"), hexc("dbe7f5")), 40, 4)
    return art.done()


def notes_art():
    """A white page under a yellow band, a dotted tear line and ruled lines."""
    art = Art(hexc("ffffff"), hexc("eceef1"))
    art.put(rr4((30, 30, 226, 92), 0), (hexc("ffd83d"), hexc("f5b800")))

    def dots(d):
        for x in range(40, 222, 12):
            d.ellipse([x - 3, 98, x + 3, 104], fill=255)
    art.put(dots, hexc("c9ccd2"))
    for i in range(5):
        y = 128 + i * 20
        art.put(rr4((44, y, 212, y + 3), 1), hexc("d4d6db"))
    return art.done()

def console_art():
    """A log window: dark page with grey lines, one yellow warning and one red error line."""
    art = Art(hexc("eceef2"), hexc("a9adb6"))
    art.put(rr4((36, 44, 220, 212), 20), (hexc("3a3d44"), hexc("1d1f24")), 60, 3)
    art.put(rr4((44, 62, 212, 204), 12), (hexc("17191d"), hexc("0a0b0d")))
    rows = [("8a8f98", 150), ("8a8f98", 120), ("ffc845", 136), ("8a8f98", 96), ("ff6a5f", 128), ("8a8f98", 110)]
    for i, (c, w) in enumerate(rows):
        y = 76 + i * 20
        art.put(rr4((58, y, 58 + 22, y + 9), 4), (90, 94, 102, 255))
        art.put(rr4((88, y, 88 + w - 30, y + 9), 4), hexc(c))
    art.put(rr4((50, 66, 206, 110), 10), ((255, 255, 255, 22), (255, 255, 255, 0)))
    return art.done()


def reader_art():
    """A page of text with a red band across its corner and a lens over the lines: reading documents."""
    art = Art(hexc("f3f4f7"), hexc("c6cad3"))
    art.put(rr4((62, 30, 194, 214), 14), (hexc("ffffff"), hexc("eef0f4")), 50, 4)
    for i in range(6):
        y = 92 + i * 18
        art.put(rr4((84, y, 172 - (40 if i in (2, 5) else 0), y + 7), 3), (150, 156, 168, 255))
    art.put(rr4((84, 54, 150, 72), 6), (hexc("ff5a4f"), hexc("d92d22")))
    art.put(ellipse4((132, 132, 212, 212)), (hexc("3a7bff"), hexc("1f55d6")), 40, 3)
    art.put(ellipse4((144, 144, 200, 200)), (255, 255, 255, 210))
    art.put(poly4([(198, 192), (210, 180), (236, 206), (224, 218)]), (hexc("3a7bff"), hexc("1f55d6")))
    return art.done()


def mail_art():
    """A sky-blue tile with a white envelope, its flap folded down, and a small orange stamp."""
    art = Art(hexc("5fc4ff"), hexc("1d6fe0"))
    art.put(rr4((40, 70, 216, 190), 16), (hexc("ffffff"), hexc("dfe8f5")), 60, 3)

    def flap(d):
        d.line([(50, 80), (128, 140), (206, 80)], fill=255, width=9, joint="curve")
    art.put(flap, hexc("9db4d4"))

    def sides(d):
        d.line([(50, 180), (104, 128)], fill=255, width=6)
        d.line([(206, 180), (152, 128)], fill=255, width=6)
    art.put(sides, hexc("c3d2e6"))
    art.put(rr4((174, 88, 202, 116), 5), (hexc("ffb347"), hexc("f07a1a")))
    return art.done()


def calendar_art():
    """A coral tile with a spiral-bound page: two rings over a dark strip and a grid of days, one marked."""
    art = Art(hexc("ff8a6b"), hexc("e0444f"))
    art.put(rr4((44, 52, 212, 212), 18), (hexc("ffffff"), hexc("eceef2")), 60, 3)
    art.put(rr4((44, 52, 212, 92), 18), (hexc("3a3d46"), hexc("1f2127")))
    art.put(rr4((44, 76, 212, 92), 0), (hexc("3a3d46"), hexc("1f2127")))
    for x in (92, 164):
        art.put(rr4((x - 7, 38, x + 7, 72), 7), (hexc("d8dce3"), hexc("8d939e")))
    for row in range(4):
        for col in range(5):
            x, y = 60 + col * 29, 104 + row * 26
            today = (row, col) == (1, 3)
            art.put(rr4((x, y, x + 20, y + 18), 5), (hexc("ff6a4d"), hexc("e0444f")) if today else hexc("d3d7de"))
    return art.done()


# ---------------------------------------------------------------- the icons redone one by one (feedback 09.12)

INTER_LIGHT = "/usr/share/fonts/opentype/inter/Inter-Light.otf"
INTER_HEAVY = "/usr/share/fonts/opentype/inter/Inter-ExtraBold.otf"


def text_at(s, path, size, xy, anchor="mm"):
    def draw(d):
        d.d.text((xy[0] * 4, xy[1] * 4), s, font=font(path, size * 4), fill=255, anchor=anchor)
    return draw


def union(*shapes):
    m = Image.new("L", (S, S), 0)
    for sh in shapes:
        m = ImageChops.lighter(m, sh if isinstance(sh, Image.Image) else mask_of(sh))
    return m


def silver_drive(art, box, light=True):
    """A brushed aluminium drive seen a little from above: lit top face, darker front, a row of vents and a light."""
    x0, y0, x1, y1 = box
    mid = y0 + (y1 - y0) * 0.55
    block = mask_of(rr4(box, 22))
    art.shadow(block, 80, 7, 7)
    art.put(block, (hexc("dfe3e9"), hexc("8f96a2")))
    top = mask_of(rr4((x0, y0, x1, mid), 22))
    art.put(top, (hexc("fdfdfe"), hexc("d5dae1")))
    streaks = Image.new("L", (S, 1))
    for x in range(S):
        streaks.putpixel((x, 0), int(128 + 16 * math.sin(x * 1.3) + 10 * math.sin(x * 3.7 + 1)))
    streaks = streaks.resize((S, S))
    art.clip(top, Image.merge("RGBA", (streaks, streaks, streaks, Image.new("L", (S, S), 26))), top)
    art.put(rr4((x0 + 14, mid - 2, x1 - 14, mid + 1), 1), (0, 0, 0, 60))
    art.put(rr4((x0 + 14, mid + 1, x1 - 14, mid + 3), 1), (255, 255, 255, 130))
    hi, lo = bands(block, 4)
    art.img.alpha_composite(colored(ImageChops.multiply(hi, block), (255, 255, 255, 190)))
    art.img.alpha_composite(colored(ImageChops.multiply(lo, block), (0, 0, 0, 80)))
    vy = mid + (y1 - mid) * 0.5
    for i in range(5):
        art.put(rr4((x0 + 22 + i * 13, vy - 9, x0 + 29 + i * 13, vy + 9), 3.5), (0, 0, 0, 60))
    if light:
        art.put(ellipse4((x1 - 36, vy - 12, x1 - 12, vy + 12)), (60, 230, 120, 110), blur=5)
        art.put(ellipse4((x1 - 31, vy - 7, x1 - 17, vy + 7)), radial(x1 - 24, vy - 2, 9, hexc("e4ffea"), hexc("1fb455")))


def badge(art, cx, cy, r, top, bottom):
    m = mask_of(ellipse4((cx - r, cy - r, cx + r, cy + r)))
    art.put(m, (hexc(top), hexc(bottom)), 80, 3, 120, 50)
    art.put(gloss((cx - r, cy - r, cx + r, cy + r)), ((255, 255, 255, 110), (255, 255, 255, 0)))
    return m


def mines_art():
    """A glossy black mine with spikes and a red flag planted beside it on a field of raised tiles."""
    art = Art(hexc("8ee08f"), hexc("2f9a4c"))
    for i in range(3):
        for j in range(3):
            x, y = 36 + i * 64, 36 + j * 64
            if (i, j) in ((1, 1), (0, 1), (1, 2)):
                art.put(rr4((x + 2, y + 2, x + 58, y + 58), 12), (hexc("d8e9c8"), hexc("c3d9b0")))
            else:
                art.put(rr4((x, y, x + 60, y + 60), 14), (hexc("b4ef9a"), hexc("5fbf55")), 30, 3, 120, 50)
    art.put(text_at("1", INTER_HEAVY, 34, (68, 132)), hexc("2a6fe0"))
    art.put(text_at("2", INTER_HEAVY, 34, (132, 196)), hexc("d8352a"))
    cx, cy = 132, 128

    def mine(d):
        for ang in range(0, 360, 45):
            r = math.radians(ang + 22.5)
            d.line([(cx, cy), (cx + 38 * math.cos(r), cy + 38 * math.sin(r))], fill=255, width=10)
        d.ellipse([cx - 27, cy - 27, cx + 27, cy + 27], fill=255)
    art.put(mine, radial(118, 114, 52, hexc("62666f"), hexc("0b0c0e")), 90)
    art.put(ellipse4((cx - 17, cy - 18, cx - 3, cy - 6)), (255, 255, 255, 230), blur=1.5)
    art.put(rr4((188, 52, 195, 98), 3), (hexc("6a6e76"), hexc("2a2c31")), 40)
    art.put(poly4([(195, 50), (224, 62), (195, 76)]), (hexc("ff6a5e"), hexc("c8261b")), 40, 2)
    art.put(ellipse4((180, 94, 204, 104)), (0, 0, 0, 60), blur=2)
    return art.done()


def logo_art():
    """The SynthOS mark: a warm sun breaking into two dunes, glowing over a violet dusk."""
    art = Art(hexc("6a5cff"), hexc("24135e"))
    art.put(ellipse4((38, 34, 218, 214)), (255, 170, 110, 90), blur=18)
    m = mirage_mask((S, S), 128, 124, 70)
    art.put(m, (hexc("fff3c9"), hexc("ff8a3d")), 70, 3, 140, 40)
    return art.done()


def files_art():
    """A blue folder full of documents, their colored edges standing out of it, on a pale blue tile."""
    art = Art(hexc("eaf5ff"), hexc("b7d4f3"))
    back = union(rr4((34, 62, 222, 210), 18), rr4((34, 46, 112, 86), 14))
    art.put(back, (hexc("4ea3f2"), hexc("2a74d0")), 70)
    for i, (rot, c1, c2) in enumerate(((-8, "ffd45a", "f2a91c"), (1, "ffffff", "e9edf3"), (8, "7fd98c", "35a853"))):
        sheet = rotated(rr4((58 + i * 24, 58 - i * 2, 160 + i * 24, 170), 8), rot)
        art.put(sheet, (hexc(c1), hexc(c2)), 40, 2)
        if c1 == "ffffff":
            for j in range(3):
                art.clip(rotated(rr4((96, 76 + j * 12, 162, 81 + j * 12), 2.5), rot), hexc("c6cdd8"), sheet)
    front = rr4((34, 122, 222, 214), 18)
    art.put(front, (hexc("9fd6ff"), hexc("4ea6f4")), 80, 4, 150, 60)
    return art.done()


def launchpad_art():
    """A grid of nine glossy little app tiles on a deep blue dusk."""
    art = Art(hexc("5a6dff"), hexc("1d1f6b"))
    tones = [("ff6b5e", "d6372b"), ("ffd84a", "f0a500"), ("6fe08b", "26a64a"), ("6db8ff", "1f6fe0"),
             ("ffffff", "d9dde6"), ("ff9ec4", "e0568e"), ("7ae7e0", "1aa8a0"), ("ffb36b", "f07c00"),
             ("c09cff", "7a4be0")]
    for i, (c1, c2) in enumerate(tones):
        x, y = 44 + (i % 3) * 58, 44 + (i // 3) * 58
        art.put(squircle_mask((x, y, x + 52, y + 52)), (hexc(c1), hexc(c2)), 60, 3, 140, 50)
        art.put(gloss((x, y, x + 52, y + 52)), ((255, 255, 255, 90), (255, 255, 255, 0)))
    return art.done()


def music_art():
    """A white note in front of a glossy black record, on a warm orange to violet tile."""
    art = Art(hexc("ffb15c"), hexc("8e3bd8"))
    disc = ellipse4((30, 40, 190, 200))
    art.put(disc, radial(90, 90, 120, hexc("3a3b40"), hexc("0b0b0d")), 90)
    for r in (70, 60, 50):
        art.clip(ellipse4((110 - r, 120 - r, 110 + r, 120 + r), True, 1.2), (255, 255, 255, 30), disc)
    art.clip(lambda d: (d.pieslice([30, 40, 190, 200], 200, 240, fill=255), d.pieslice([30, 40, 190, 200], 20, 60, fill=255)),
             (255, 255, 255, 40), disc)
    art.put(ellipse4((84, 94, 136, 146)), (hexc("ffd36b"), hexc("ff7a32")), 0, 2)
    art.put(ellipse4((105, 115, 115, 125)), hexc("15151a"))

    def note(d):
        d.polygon([(150, 70), (214, 54), (214, 76), (150, 92)], fill=255)
        d.rounded_rectangle([146, 72, 158, 196], radius=6, fill=255)
        d.rounded_rectangle([202, 56, 214, 180], radius=6, fill=255)
        d.ellipse([112, 176, 158, 212], fill=255)
        d.ellipse([168, 160, 214, 196], fill=255)
    art.put(note, (hexc("ffffff"), hexc("f3e6ff")), 100, 3, 140, 40)
    return art.done()


def video_art():
    """A big clapperboard, its striped stick lifted, on a violet tile."""
    art = Art(hexc("8f7bff"), hexc("3b22c4"))
    body = rr4((40, 104, 216, 212), 16)
    art.put(body, (hexc("3a3c46"), hexc("121318")), 90, 3, 70, 40)
    art.put(rr4((40, 104, 216, 130), 0), (hexc("f4f5f7"), hexc("cfd3da")))
    for i in range(5):
        x = 48 + i * 36
        art.put(poly4([(x, 104), (x + 18, 104), (x + 6, 130), (x - 12, 130)]), hexc("1d1e24"))
    art.clip(rr4((40, 104, 216, 212), 16), hexc("1d1e24"), rr4((0, 0, 44, 256), 0))
    stick = rotated(rr4((40, 70, 216, 96), 6), -12, 44, 96)
    art.put(stick, (hexc("f4f5f7"), hexc("cfd3da")), 60, 2)
    for i in range(5):
        x = 54 + i * 36
        art.clip(rotated(poly4([(x, 70), (x + 18, 70), (x + 6, 96), (x - 12, 96)]), -12, 44, 96), hexc("1d1e24"), stick)
    art.put(ellipse4((34, 88, 54, 108)), (hexc("d9dce2"), hexc("8a909a")), 30, 2)
    art.put(poly4([(114, 146), (114, 194), (156, 170)]), (hexc("ffffff"), hexc("dcdfe6")), 50)
    return art.done()


def store_art():
    """A white shopping bag with three little app tiles standing in it, on a blue tile."""
    art = Art(hexc("6fd0ff"), hexc("1660e6"))
    for i, (c1, c2, rot) in enumerate((("ff6b5e", "d6372b", -14), ("ffd84a", "f0a500", 0), ("6fe08b", "26a64a", 14))):
        x, lift = 62 + i * 44, 14 if i == 1 else 0
        tile = rotated(lambda d, x=x, lift=lift: d.rounded_rectangle((x, 48 - lift, x + 46, 100 - lift), radius=13,
                                                                     fill=255), rot, x + 23, 100)
        art.put(tile, (hexc(c1), hexc(c2)), 50, 2, 140)
    art.put(lambda d: d.arc((90, 58, 166, 130), 180, 360, fill=255, width=10), (hexc("ffffff"), hexc("cfe3ff")), 30)
    bag = poly4([(56, 96), (200, 96), (212, 218), (44, 218)])
    art.put(bag, (hexc("ffffff"), hexc("dde7f5")), 90, 4, 140, 50)
    art.put(ellipse4((86, 110, 100, 124)), hexc("8da3c2"))
    art.put(ellipse4((156, 110, 170, 124)), hexc("8da3c2"))
    return art.done()


def games_art():
    """A dark glossy game controller with colored buttons on a blue-violet tile."""
    art = Art(hexc("7aa8ff"), hexc("5236e0"))

    def body(d):
        d.rounded_rectangle((34, 88, 222, 168), radius=40, fill=255)
        d.ellipse((34, 112, 110, 210), fill=255)
        d.ellipse((146, 112, 222, 210), fill=255)
    art.put(body, (hexc("4a4e58"), hexc("17181c")), 100, 4, 90, 50)
    art.put(rr4((62, 120, 110, 136), 5), (hexc("1a1b1f"), hexc("33363d")))
    art.put(rr4((78, 104, 94, 152), 5), (hexc("1a1b1f"), hexc("33363d")))
    for cx, cy, c1, c2 in ((174, 110, "ff6b5e", "d6372b"), (196, 132, "6db8ff", "1f6fe0"),
                           (152, 132, "ffd84a", "f0a500"), (174, 154, "6fe08b", "26a64a")):
        art.put(ellipse4((cx - 11, cy - 11, cx + 11, cy + 11)), (hexc(c1), hexc(c2)), 40, 2, 140)
    for cx in (106, 150):
        art.put(ellipse4((cx - 13, 142, cx + 13, 168)), (hexc("5a5e68"), hexc("1d1e23")), 30, 2)
    art.put(gloss((56, 90, 200, 150)), ((255, 255, 255, 70), (255, 255, 255, 0)))
    return art.done()


def diskutil_art():
    """A silver drive with a blue gauge in front of it: the disk being checked."""
    art = Art(hexc("6aa6ff"), hexc("1a47b8"))
    silver_drive(art, (34, 50, 222, 160))
    cx, cy, r = 150, 168, 50
    badge(art, cx, cy, r, "ffffff", "d6dde8")

    def ticks(d):
        for i in range(9):
            a = math.radians(150 + i * 30)
            d.line([(cx + 32 * math.cos(a), cy + 32 * math.sin(a)), (cx + 40 * math.cos(a), cy + 40 * math.sin(a))],
                   fill=255, width=4)
    art.put(ticks, hexc("5a6270"))
    art.put(lambda d: d.arc((cx - 40, cy - 40, cx + 40, cy + 40), 150, 270, fill=255, width=7), hexc("35c96a"))
    art.put(line4([(cx, cy), (cx + 26, cy - 22)], 7), hexc("e0402f"))
    art.put(ellipse4((cx - 8, cy - 8, cx + 8, cy + 8)), hexc("2a2d33"))
    return art.done()


def timeline_art():
    """Three cards of the desktop stacked back in time, the front one sharp, with a clock badge."""
    art = Art(hexc("a57bff"), hexc("4a1fb8"))
    for i, (inset, alpha) in enumerate(((44, 90), (30, 150))):
        y = 44 + i * 22
        art.put(rr4((36 + inset, y, 220 - inset, y + 120), 14), (255, 255, 255, alpha), 30)
    art.put(rr4((36, 92, 220, 212), 16), (hexc("ffffff"), hexc("e6ddff")), 80, 3)
    art.put(top_rounded((36, 92, 220, 118), 16), (hexc("efe9ff"), hexc("ddd2fb")))
    for j, w in enumerate((110, 80, 96)):
        art.put(rr4((54, 134 + j * 20, 54 + w, 142 + j * 20), 4), hexc("c9bcef"))
    badge(art, 184, 184, 34, "ffd36b", "f29a12")

    def hands(d):
        d.line([(184, 184), (184, 164)], fill=255, width=6)
        d.line([(184, 184), (198, 192)], fill=255, width=6)
    art.put(hands, hexc("ffffff"))
    return art.done()


def assistant_art():
    """A glass orb lit from inside by soft pink, violet and cyan light, on a near-black tile."""
    art = Art(hexc("2a2350"), hexc("07060f"))
    s = (44, 44, 212, 212)
    orb = mask_of(ellipse4(s))
    art.put(ellipse4((34, 34, 222, 222)), (150, 110, 255, 80), blur=16)
    art.put(orb, radial(128, 128, 96, hexc("2a1f6e"), hexc("0c0a24")), 80)
    for (x, y, r, c) in ((96, 100, 60, (255, 90, 190, 210)), (162, 112, 56, (80, 200, 255, 210)),
                         (124, 168, 58, (140, 90, 255, 220)), (128, 124, 30, (255, 255, 255, 200))):
        blob = colored(mask_of(ellipse4((x - r, y - r, x + r, y + r))), c).filter(ImageFilter.GaussianBlur(r / 2.4))
        blob.putalpha(ImageChops.multiply(blob.getchannel("A"), orb))
        art.img.alpha_composite(blob)
    art.img.alpha_composite(colored(specular(orb, 3), (255, 255, 255, 200)))
    art.put(gloss(s), ((255, 255, 255, 110), (255, 255, 255, 0)))
    return art.done()


def netdrive_art():
    """A silver drive with a blue globe badge: a disk that lives on the network."""
    art = Art(hexc("e9f2ff"), hexc("a8c3ea"))
    silver_drive(art, (34, 50, 222, 160))
    cx, cy, r = 150, 168, 48
    g = badge(art, cx, cy, r, "6cc0ff", "1a5fd8")
    for k in (0.45, 0.85):
        art.clip(ellipse4((cx - r * k, cy - r, cx + r * k, cy + r), True, 3), (255, 255, 255, 200), g)
    for dy in (-20, 0, 20):
        art.clip(rr4((cx - r, cy + dy - 1.5, cx + r, cy + dy + 1.5), 1), (255, 255, 255, 200), g)
    return art.done()


def share_art():
    """Local Share: rings spreading over the nearby network from a glossy disc with an arrow going up out of it."""
    art = Art(hexc("ffffff"), hexc("e6e6ea"), accent=hexc("0a84ff"))
    for r, alpha in ((92, 70), (72, 120), (52, 190)):
        art.put(ellipse4((128 - r, 128 - r, 128 + r, 128 + r), True, 7), (hexc("7cc0ff", alpha), hexc("2a86f0", alpha)))
    art.put(ellipse4((92, 92, 164, 164)), (hexc("5fb4ff"), hexc("0a5fd0")), 80, 3, 150, 60)
    art.put(gloss((92, 92, 164, 164)), ((255, 255, 255, 110), (255, 255, 255, 0)))
    art.put(lambda d: (d.polygon([(128, 104), (148, 126), (136, 126), (136, 148), (120, 148), (120, 126),
                                  (108, 126)], fill=255)), (hexc("ffffff"), hexc("dfe8f5")))
    return art.done()


def migrate_art():
    """Migration Assistant: a grey window and a blue one, a curved arrow carrying things from the first to the second."""
    art = Art(hexc("ffffff"), hexc("e6e6ea"), accent=hexc("0a84ff"))
    art.put(rr4((30, 92, 114, 168), 10), (hexc("f4f5f7"), hexc("c4c7ce")), 70, 3, 150, 50)
    art.put(top_rounded((30, 92, 114, 108), 10), hexc("b9bcc4"))
    art.put(rr4((142, 82, 226, 166), 10), (hexc("7cc0ff"), hexc("1f6fe0")), 80, 3, 150, 60)
    art.put(top_rounded((142, 82, 226, 98), 10), hexc("0a5fd0"))
    for i in range(3):
        art.put(rr4((42, 118 + i * 14, 102 - i * 12, 125 + i * 14), 3), hexc("c9ccd3"))
        art.put(rr4((154, 108 + i * 14, 214 - i * 12, 115 + i * 14), 3), (255, 255, 255, 200))

    def arrow(d):
        d.arc((72, 120, 184, 220), 20, 160, fill=255, width=12)
        d.polygon([(176, 154), (196, 176), (168, 182)], fill=255)
    art.put(lambda d: arrow(d), (hexc("5fb4ff"), hexc("0a5fd0")), 60, 2)
    return art.done()


# ---------------------------------------------------------------- twelve icons drawn from nothing (feedback 09.12, II)


def key_cap(art, box, r, paint, glyph=None, ink=None):
    art.put(rr4(box, r), paint, 70, 3, 150, 50)
    art.put(rr4((box[0] + 4, box[1] + 3, box[2] - 4, box[1] + (box[3] - box[1]) * 0.45), r - 3),
            ((255, 255, 255, 70), (255, 255, 255, 0)))
    if glyph:
        art.put(glyph, ink)


def calc_art():
    """Four big keys, the operators of arithmetic; the equals key orange."""
    art = Art(hexc("ffffff"), hexc("e6e6ea"), accent=hexc("ff9500"))
    grey = (hexc("ffffff"), hexc("dcdde2"))
    ink = hexc("3a3a3e")
    key_cap(art, (40, 40, 122, 122), 24, grey, line4([(62, 81), (100, 81)], 11), ink)
    art.put(line4([(81, 62), (81, 100)], 11), ink)
    key_cap(art, (134, 40, 216, 122), 24, grey, line4([(156, 81), (194, 81)], 11), ink)
    key_cap(art, (40, 134, 122, 216), 24, grey, line4([(64, 158), (98, 192)], 11), ink)
    art.put(line4([(98, 158), (64, 192)], 11), ink)
    key_cap(art, (134, 134, 216, 216), 24, (hexc("ffb340"), hexc("f57c00")),
            lambda d: (d.rounded_rectangle((155, 160, 195, 170), radius=5, fill=255),
                       d.rounded_rectangle((155, 180, 195, 190), radius=5, fill=255)), hexc("ffffff"))
    return art.done()


def paint_art():
    """A painter's palette with wells of paint in shades of one pink, a round brush lying across it."""
    art = Art(hexc("ffffff"), hexc("e8e8ec"), accent=hexc("ff2d78"))

    def palette(d):
        d.ellipse((34, 58, 222, 206), fill=255)
        d.ellipse((150, 150, 186, 186), fill=0)  # the thumb hole
        d.ellipse((168, 118, 236, 186), fill=0)  # the notch
    art.put(palette, (hexc("fbfbfc"), hexc("d8d9de")), 80, 3, 160, 50)
    for (x, y), (c1, c2) in zip(((72, 92), (110, 76), (150, 82), (62, 136), (100, 160)),
                                (("ffd0e0", "ff8fb5"), ("ff8fb5", "ff4d8c"), ("ff4d8c", "e0115f"),
                                 ("e0115f", "a00040"), ("ffe6ef", "ffb3cd"))):
        art.put(ellipse4((x - 17, y - 15, x + 17, y + 15)), (hexc(c1), hexc(c2)), 30, 2, 150, 40)
        art.put(gloss((x - 17, y - 15, x + 17, y + 15)), ((255, 255, 255, 110), (255, 255, 255, 0)))
    k = (-38, 128, 128)
    handle = rotated(rr4((96, 118, 236, 136), 9), *k)
    art.shadow(handle, 70, 5, 6)
    art.put(handle, (hexc("6a6a72"), hexc("2a2a2e")), 0, 2, 120, 40)
    art.put(rotated(rr4((70, 115, 100, 139), 3), *k), (hexc("f4f4f6"), hexc("9a9aa2")), 0, 2, 150, 50)
    art.put(rotated(lambda d: d.polygon([(72, 115), (46, 120), (26, 127), (46, 134), (72, 139)], fill=255), *k),
            (hexc("ff7aa8"), hexc("c8104f")), 0, 2, 120, 40)
    return art.done()


def monitor_art():
    """Five bars of load rising from a baseline, each lit along its top."""
    art = Art(hexc("ffffff"), hexc("e6e7eb"), accent=hexc("30d158"))
    art.put(rr4((44, 200, 212, 206), 3), hexc("c9cacf"))
    for i, h in enumerate((64, 112, 86, 140, 104)):
        x = 50 + i * 33
        art.put(rr4((x, 196 - h, x + 24, 196), 12), (hexc("7ef0a0"), hexc("1fa84b")), 50, 3, 150, 50)
    return art.done()


def power_icon():
    """Shut down: a switch turned off, the power sign on its knob."""
    art = Art(hexc("ffffff"), hexc("e6e6ea"), accent=hexc("ff3b30"))
    art.put(rr4((26, 70, 230, 186), 58), (hexc("cfd0d6"), hexc("eceef1")), 0, 3, 40, 70)
    art.put(rr4((34, 78, 222, 178), 50), (hexc("bfc1c8"), hexc("dfe1e5")))
    art.put(ellipse4((30, 66, 150, 190)), (hexc("ffffff"), hexc("e4e5ea")), 90, 3, 150, 40)
    ring = mask_of(lambda d: d.arc([62, 100, 118, 156], 300, 240, fill=255, width=10))
    art.put(ring, (hexc("ff6a5f"), hexc("e0241a")))
    art.put(rr4((85, 90, 95, 128), 5), (hexc("ff6a5f"), hexc("e0241a")))
    return art.done()


def info_icon():
    """About: a glossy blue disc with a white letter i, lit from above."""
    art = Art(hexc("ffffff"), hexc("e6e6ea"), accent=hexc("0a84ff"))
    disc = ellipse4((40, 40, 216, 216))
    art.put(disc, (hexc("5fb4ff"), hexc("0a5fd0")), 90, 4, 150, 70)
    art.put(gloss((40, 40, 216, 216)), ((255, 255, 255, 120), (255, 255, 255, 0)))
    art.put(ellipse4((112, 70, 144, 102)), (hexc("ffffff"), hexc("dfe8f5")), 40, 0)
    art.put(lambda d: d.rounded_rectangle((110, 116, 146, 188), radius=12, fill=255), (hexc("ffffff"), hexc("dfe8f5")),
            40, 0)
    return art.done()


def usb_art():
    """A USB flash drive: the coloured body with its loop, the silver plug with two square windows."""
    art = Art(hexc("ffffff"), hexc("e6e6ea"), accent=hexc("32ade6"))
    k = (40, 128, 128)
    art.put(rotated(rr4((126, 96, 220, 160), 10), *k), (hexc("f2f3f5"), hexc("a3a7b0")), 70, 3, 160, 60)
    for x in (150, 186):
        art.put(rotated(rr4((x, 112, x + 18, 126), 2), *k), hexc("3a3c42"))
    art.put(rotated(rr4((36, 84, 140, 172), 26), *k), (hexc("6fd0f5"), hexc("1d8fc4")), 90, 4, 150, 60)
    art.put(rotated(gloss((36, 84, 140, 172)), *k), ((255, 255, 255, 100), (255, 255, 255, 0)))
    art.put(rotated(ellipse4((50, 116, 74, 140), True, 6), *k), (hexc("e8f7ff"), hexc("bfe6f8")))
    return art.done()


def browser_art():
    """A browser window: tabs, the blue one open, an address field and a page."""
    art = Art(hexc("ffffff"), hexc("e6e6ea"), accent=hexc("0a84ff"))
    art.put(rr4((32, 50, 224, 206), 18), (hexc("ffffff"), hexc("eef0f3")), 90, 3, 120, 40)
    art.put(top_rounded((32, 50, 224, 96), 18), (hexc("e8e9ed"), hexc("d9dbe0")))
    art.put(top_rounded((96, 58, 156, 96), 10), (hexc("4aa3ff"), hexc("0a6fe0")))
    art.put(top_rounded((160, 62, 212, 96), 10), hexc("c9cbd1"))
    for i, c in enumerate(("c4c5ca", "c4c5ca", "c4c5ca")):
        art.put(ellipse4((44 + i * 14, 68, 54 + i * 14, 78)), hexc(c))
    art.put(rr4((46, 106, 210, 124), 9), hexc("e3e5ea"))
    art.put(rr4((46, 136, 210, 170), 8), (hexc("7cc0ff"), hexc("2a86f0")))
    art.put(rr4((46, 180, 170, 188), 4), hexc("d3d5da"))
    return art.done()


def installer_art():
    """A deep indigo arrow coming down into an open tray: something being put on this computer."""
    art = Art(hexc("ffffff"), hexc("e6e6ea"), accent=hexc("5e5ce6"))
    art.put(lambda d: d.rounded_rectangle((36, 150, 220, 214), radius=24, fill=255), (hexc("ffffff"), hexc("d9dbe0")),
            80, 3, 150, 50)
    art.put(rr4((60, 160, 196, 176), 8), (hexc("b7b9c0"), hexc("e1e3e7")))
    art.put(lambda d: (d.rounded_rectangle((108, 36, 148, 120), radius=12, fill=255),
                       d.polygon([(76, 104), (180, 104), (128, 168)], fill=255)),
            (hexc("8f8dff"), hexc("3d3bc4")), 70, 3, 150, 50)
    return art.done()


def screenshot_art():
    """A dashed frame being drawn over the screen, its corners held, the cross of the pointer at one."""
    art = Art(hexc("ffffff"), hexc("e6e6ea"), accent=hexc("5ac8fa"))

    def dashes(d):
        for x in range(60, 196, 20):
            d.rounded_rectangle((x, 54, x + 11, 59), radius=2, fill=255)
            d.rounded_rectangle((x, 189, x + 11, 194), radius=2, fill=255)
        for y in range(70, 186, 20):
            d.rounded_rectangle((44, y, 49, y + 11), radius=2, fill=255)
            d.rounded_rectangle((199, y, 204, y + 11), radius=2, fill=255)
    art.put(dashes, hexc("8e8e94"))
    for cx, cy in ((46, 56), (202, 56), (46, 192)):
        art.put(ellipse4((cx - 11, cy - 11, cx + 11, cy + 11)), (hexc("8ee0ff"), hexc("1aa3e0")), 50, 2, 150)
    cx, cy = 200, 190
    art.put(lambda d: (d.rounded_rectangle((cx - 34, cy - 4, cx + 34, cy + 4), radius=4, fill=255),
                       d.rounded_rectangle((cx - 4, cy - 34, cx + 4, cy + 34), radius=4, fill=255)),
            hexc("2c2c30"), 50)
    art.put(ellipse4((cx - 9, cy - 9, cx + 9, cy + 9)), (hexc("8ee0ff"), hexc("1aa3e0")))
    return art.done()


def sysinfo_art():
    """A graphite chip with violet traces running out to all four sides: what this machine is made of."""
    art = Art(hexc("ffffff"), hexc("e6e6ea"), accent=hexc("5856d6"))

    def traces(d):
        for i in range(3):
            p = 104 + i * 24
            d.line([(p, 76), (p, 52), (p + (i - 1) * 18, 40)], fill=255, width=5, joint="curve")
            d.line([(p, 180), (p, 204), (p - (i - 1) * 18, 216)], fill=255, width=5, joint="curve")
            d.line([(76, p), (52, p), (40, p + (i - 1) * 18)], fill=255, width=5, joint="curve")
            d.line([(180, p), (204, p), (216, p - (i - 1) * 18)], fill=255, width=5, joint="curve")
    art.put(traces, (hexc("8f8dff"), hexc("4a47c8")))
    for i in range(3):
        p = 104 + i * 24
        for x, y in ((p + (i - 1) * 18, 40), (p - (i - 1) * 18, 216), (40, p + (i - 1) * 18), (216, p - (i - 1) * 18)):
            art.put(ellipse4((x - 7, y - 7, x + 7, y + 7)), (hexc("a9a7ff"), hexc("4a47c8")))
    art.put(rr4((72, 72, 184, 184), 20), (hexc("4a4a52"), hexc("1c1c20")), 80, 3, 90, 40)
    art.put(rr4((92, 92, 164, 164), 10), (hexc("6a6a74"), hexc("3a3a42")), 0, 2, 60, 30)
    art.put(rr4((92, 92, 164, 118), 10), ((255, 255, 255, 40), (255, 255, 255, 0)))
    return art.done()


def netutil_art():
    """Five devices joined to one in the middle, rings of a ping spreading from it."""
    art = Art(hexc("ffffff"), hexc("e6e6ea"), accent=hexc("30b0c7"))
    nodes = [(60, 72), (196, 64), (210, 168), (128, 214), (46, 170)]

    def links(d):
        for x, y in nodes:
            d.line([(128, 128), (x, y)], fill=255, width=6)
    art.put(links, hexc("c4c6cc"))
    for r, al in ((58, 60), (44, 100)):
        art.put(ellipse4((128 - r, 128 - r, 128 + r, 128 + r), True, 4), (48, 176, 199, al))
    for x, y in nodes:
        art.put(ellipse4((x - 17, y - 17, x + 17, y + 17)), (hexc("ffffff"), hexc("dcdee3")), 60, 2, 150)
        art.put(ellipse4((x - 7, y - 7, x + 7, y + 7)), hexc("30b0c7"))
    art.put(ellipse4((100, 100, 156, 156)), (hexc("6fd6e8"), hexc("1a8aa0")), 80, 3, 150, 50)
    return art.done()


def backup_art():
    """Three platters stacked, a green arrow turning back round them: everything kept to go back to."""
    art = Art(hexc("ffffff"), hexc("e6e6ea"), accent=hexc("34c759"))

    def ring(d):
        d.arc((30, 30, 226, 226), 200, 520, fill=255, width=14)
    art.put(ring, (hexc("7ee89a"), hexc("1fa84b")), 50, 2)
    a = math.radians(200)
    tx, ty = 128 + 91 * math.cos(a), 128 + 91 * math.sin(a)
    art.put(poly4([(tx - 22, ty + 2), (tx + 22, ty - 10), (tx + 6, ty + 30)]), (hexc("7ee89a"), hexc("1fa84b")), 40)
    for i in range(3):
        y = 150 - i * 30
        art.put(ellipse4((70, y - 2, 186, y + 40)), (hexc("c9cbd1"), hexc("9a9ca4")), 50)
        art.put(ellipse4((70, y - 12, 186, y + 30)), (hexc("ffffff"), hexc("e1e3e8")), 0, 2, 120)
        art.put(ellipse4((118, y + 2, 138, y + 16)), hexc("b5b7be"))
    return art.done()


ICONS = [
    ("ICON_FOLDER", folder_icon), ("ICON_FILE", blank_doc), ("ICON_TEXT", text_doc), ("ICON_APP", exe_art),
    ("ICON_DLL", dll_doc), ("ICON_IMAGE", image_doc), ("ICON_TERMINAL", terminal_art),
    ("ICON_SETTINGS", settings_art), ("ICON_CALC", calc_art), ("ICON_NOTEPAD", notepad_art),
    ("ICON_PAINT", paint_art), ("ICON_COMPUTER", computer_art), ("ICON_HOME", home_folder_icon),
    ("ICON_MONITOR", monitor_art), ("ICON_MINES", mines_art), ("ICON_DOS", dos_doc), ("ICON_SX", sx_doc),
    ("ICON_SCRIPT", script_doc), ("ICON_POWER", power_icon), ("ICON_LOGO", logo_art), ("ICON_INFO", info_icon),
    ("ICON_FILES", files_art), ("ICON_LAUNCHPAD", launchpad_art), ("ICON_WARNING", warning_icon),
    ("ICON_USER", user_icon), ("ICON_TRASH", trash_icon), ("ICON_TRASH_FULL", trash_full_icon),
    ("ICON_USB", usb_art), ("ICON_FOLDER_APPS", apps_folder_icon), ("ICON_FOLDER_DOCS", docs_folder_icon),
    ("ICON_FOLDER_DESKTOP", desktop_folder_icon), ("ICON_FOLDER_DOWNLOADS", downloads_folder_icon),
    ("ICON_BROWSER", browser_art), ("ICON_PHOTOS", photos_art), ("ICON_MUSIC", music_art),
    ("ICON_VIDEO", video_art), ("ICON_VIEWER", viewer_art), ("ICON_INSTALLER", installer_art),
    ("ICON_SCREENSHOT", screenshot_art), ("ICON_STORE", store_art), ("ICON_CODE", code_art),
    ("ICON_GAMES", games_art), ("ICON_CLOCK", clock_art), ("ICON_WEATHER", weather_art), ("ICON_NOTES", notes_art),
    ("ICON_CONSOLE", console_art), ("ICON_SYSINFO", sysinfo_art), ("ICON_NETUTIL", netutil_art),
    ("ICON_DISKUTIL", diskutil_art), ("ICON_TIMELINE", timeline_art), ("ICON_READER", reader_art),
    ("ICON_ASSISTANT", assistant_art), ("ICON_MAIL", mail_art), ("ICON_CALENDAR", calendar_art),
    ("ICON_BACKUP", backup_art), ("ICON_NETDRIVE", netdrive_art), ("ICON_SHARE", share_art),
    ("ICON_MIGRATE", migrate_art),
]

# ---------------------------------------------------------------- symbols (drawn on a 128 grid)

W = 9


def sym_logo(d):
    d.ellipse([12, 12, 116, 116], fill=255)
    for base, amp, thick, phase in ((0.10, 0.20, 0.17, 0.0), (0.50, 0.15, 0.14, math.pi)):
        top, bottom = [], []
        for i in range(0, 41):
            x = -2 + 132 * i / 40
            t = (x - 64) / 52
            y = 64 + 52 * (base + amp * math.sin(t * math.pi * 0.9 + phase))
            top.append((x, y - 52 * thick / 2))
            bottom.append((x, y + 52 * thick / 2))
        d.polygon(top + bottom[::-1], fill=0)


def sym_search(d):
    d.ellipse([18, 18, 84, 84], outline=255, width=W + 2)
    d.line([(76, 76), (110, 110)], fill=255, width=W + 4)


def sym_control(d):
    for y, on in ((36, True), (90, False)):
        d.rounded_rectangle([14, y - 18, 114, y + 18], radius=18, outline=255, width=W)
        cx = 92 if on else 36
        d.ellipse([cx - 12, y - 12, cx + 12, y + 12], fill=255)


def sym_wifi(d):
    for r in (78, 52, 26):
        d.arc([64 - r, 100 - r, 64 + r, 100 + r], 225, 315, fill=255, width=W + 2)
    d.ellipse([56, 92, 72, 108], fill=255)


def sym_home(d):
    d.line([(14, 62), (64, 18), (114, 62)], fill=255, width=W + 2, joint="curve")
    d.line([(30, 52), (30, 110), (98, 110), (98, 52)], fill=255, width=W, joint="curve")
    d.rectangle([54, 74, 74, 110], fill=255)


def sym_desktop(d):
    d.rounded_rectangle([12, 18, 116, 88], radius=8, outline=255, width=W)
    d.line([(64, 88), (64, 108)], fill=255, width=W)
    d.line([(36, 110), (92, 110)], fill=255, width=W)


def sym_doc(d):
    d.line([(30, 12), (78, 12), (104, 38), (104, 116), (30, 116), (30, 12)], fill=255, width=W, joint="curve")
    d.line([(76, 12), (76, 40), (104, 40)], fill=255, width=W - 2)
    for y in (60, 78, 96):
        d.line([(46, y), (88, y)], fill=255, width=W - 3)


def sym_apps(d):
    for i in range(9):
        x, y = 16 + (i % 3) * 36, 16 + (i // 3) * 36
        d.rounded_rectangle([x, y, x + 26, y + 26], radius=7, fill=255)


def sym_download(d):
    d.ellipse([12, 12, 116, 116], outline=255, width=W)
    d.line([(64, 34), (64, 90)], fill=255, width=W)
    d.line([(40, 68), (64, 92), (88, 68)], fill=255, width=W, joint="curve")


def sym_disk(d):
    d.rounded_rectangle([10, 36, 118, 96], radius=14, outline=255, width=W)
    d.ellipse([88, 60, 100, 72], fill=255)


def sym_trash(d):
    d.line([(14, 30), (114, 30)], fill=255, width=W)
    d.line([(46, 30), (50, 14), (78, 14), (82, 30)], fill=255, width=W - 2)
    d.line([(26, 34), (34, 116), (94, 116), (102, 34)], fill=255, width=W, joint="curve")
    for x in (52, 76):
        d.line([(x, 50), (x, 98)], fill=255, width=W - 3)


def sym_folder(d):
    d.line([(12, 104), (12, 22), (50, 22), (60, 36), (116, 36), (116, 104), (12, 104)], fill=255, width=W, joint="curve")
    d.line([(12, 52), (116, 52)], fill=255, width=W - 2)


def sym_clock(d):
    d.ellipse([12, 12, 116, 116], outline=255, width=W)
    d.line([(64, 30), (64, 66), (88, 80)], fill=255, width=W, joint="curve")


def sym_gear(d):
    pts = []
    for i in range(32):
        a = i * math.pi * 2 / 32
        r = 58 if (i % 4) in (0, 1) else 44
        pts.append((64 + r * math.cos(a), 64 + r * math.sin(a)))
    d.polygon(pts, fill=255)
    d.ellipse([42, 42, 86, 86], fill=0)


def sym_user(d):
    d.ellipse([40, 12, 88, 60], fill=255)
    d.pieslice([16, 70, 112, 166], 180, 360, fill=255)


def sym_users(d):
    d.ellipse([22, 18, 62, 58], fill=255)
    d.pieslice([4, 66, 80, 142], 180, 360, fill=255)
    d.ellipse([74, 28, 106, 60], fill=255)
    d.pieslice([62, 70, 122, 130], 180, 360, fill=255)


def sym_lock(d):
    d.arc([36, 10, 92, 66], 180, 360, fill=255, width=W + 2)
    d.line([(36, 38), (36, 56)], fill=255, width=W + 2)
    d.line([(92, 38), (92, 56)], fill=255, width=W + 2)
    d.rounded_rectangle([20, 54, 108, 118], radius=12, fill=255)


def sym_power(d):
    d.arc([18, 22, 110, 114], 300, 240, fill=255, width=W + 2)
    d.line([(64, 10), (64, 62)], fill=255, width=W + 2)


def sym_restart(d):
    d.arc([16, 16, 112, 112], 20, 320, fill=255, width=W + 2)
    d.polygon([(96, 6), (118, 34), (84, 42)], fill=255)


def sym_moon(d):
    d.ellipse([14, 14, 114, 114], fill=255)
    d.ellipse([44, 2, 136, 94], fill=0)


def sym_sun(d):
    d.ellipse([36, 36, 92, 92], fill=255)
    for a in range(0, 360, 45):
        r = math.radians(a)
        d.line([(64 + 44 * math.cos(r), 64 + 44 * math.sin(r)), (64 + 60 * math.cos(r), 64 + 60 * math.sin(r))],
               fill=255, width=W)


def sym_display(d):
    d.rounded_rectangle([8, 16, 120, 92], radius=10, outline=255, width=W)
    d.line([(64, 92), (64, 110)], fill=255, width=W)
    d.line([(34, 112), (94, 112)], fill=255, width=W)
    d.ellipse([46, 36, 82, 72], fill=255)


def sym_dock(d):
    d.rounded_rectangle([8, 16, 120, 112], radius=12, outline=255, width=W)
    d.rounded_rectangle([24, 84, 104, 102], radius=6, fill=255)


def sym_photo(d):
    d.rounded_rectangle([8, 18, 120, 110], radius=12, outline=255, width=W)
    d.polygon([(20, 100), (54, 56), (78, 84), (92, 70), (110, 100)], fill=255)
    d.ellipse([80, 32, 100, 52], fill=255)


def sym_appearance(d):
    d.ellipse([12, 12, 116, 116], outline=255, width=W)
    d.pieslice([12, 12, 116, 116], 90, 270, fill=255)


def sym_keyboard(d):
    d.rounded_rectangle([6, 30, 122, 100], radius=10, outline=255, width=W)
    for row in range(2):
        for col in range(5):
            x, y = 22 + col * 18, 46 + row * 18
            d.rectangle([x, y, x + 10, y + 10], fill=255)
    d.rectangle([36, 82, 92, 90], fill=255)


def sym_mouse(d):
    d.rounded_rectangle([34, 8, 94, 120], radius=30, outline=255, width=W)
    d.line([(64, 20), (64, 48)], fill=255, width=W)


def sym_info(d):
    d.ellipse([10, 10, 118, 118], outline=255, width=W)
    d.ellipse([56, 30, 72, 46], fill=255)
    d.rounded_rectangle([56, 54, 72, 98], radius=6, fill=255)


def chevron(d, pts):
    d.line(pts, fill=255, width=W + 3, joint="curve")


def sym_left(d):
    chevron(d, [(82, 20), (40, 64), (82, 108)])


def sym_right(d):
    chevron(d, [(46, 20), (88, 64), (46, 108)])


def sym_down(d):
    chevron(d, [(20, 44), (64, 86), (108, 44)])


def sym_up(d):
    chevron(d, [(20, 86), (64, 44), (108, 86)])


def sym_grid(d):
    for i in range(4):
        x, y = 16 + (i % 2) * 52, 16 + (i // 2) * 52
        d.rounded_rectangle([x, y, x + 42, y + 42], radius=8, outline=255, width=W)


def sym_list(d):
    for y in (26, 64, 102):
        d.ellipse([10, y - 7, 24, y + 7], fill=255)
        d.line([(38, y), (118, y)], fill=255, width=W)


def sym_plus(d):
    d.line([(64, 14), (64, 114)], fill=255, width=W + 3)
    d.line([(14, 64), (114, 64)], fill=255, width=W + 3)


def sym_minus(d):
    d.line([(14, 64), (114, 64)], fill=255, width=W + 3)


def sym_check(d):
    d.line([(18, 66), (50, 98), (112, 30)], fill=255, width=W + 5, joint="curve")


def sym_close(d):
    d.line([(24, 24), (104, 104)], fill=255, width=W + 4)
    d.line([(104, 24), (24, 104)], fill=255, width=W + 4)


def sym_pencil(d):
    d.line([(26, 102), (100, 28)], fill=255, width=22)
    d.polygon([(10, 118), (16, 92), (36, 112)], fill=255)


def sym_brush(d):
    d.line([(60, 68), (114, 14)], fill=255, width=14)
    d.ellipse([12, 66, 62, 116], fill=255)


def sym_eraser(d):
    d.polygon([(14, 84), (70, 28), (114, 72), (58, 128 - 12)], outline=255, width=W)
    d.polygon([(14, 84), (42, 56), (86, 100), (58, 116)], fill=255)


def sym_line(d):
    d.line([(16, 112), (112, 16)], fill=255, width=W + 2)


def sym_rect(d):
    d.rounded_rectangle([12, 26, 116, 102], radius=6, outline=255, width=W + 1)


def sym_ellipse(d):
    d.ellipse([10, 24, 118, 104], outline=255, width=W + 1)


def sym_bucket(d):
    d.polygon([(20, 56), (64, 12), (108, 56), (64, 100)], outline=255, width=W)
    d.polygon([(20, 56), (108, 56), (64, 100)], fill=255)
    d.ellipse([96, 82, 120, 114], fill=255)


def sym_dropper(d):
    d.line([(20, 108), (78, 50)], fill=255, width=14)
    d.ellipse([72, 12, 116, 56], fill=255)


def sym_undo(d):
    d.arc([30, 30, 116, 116], 180, 90, fill=255, width=W + 2)
    d.polygon([(8, 72), (30, 40), (52, 72)], fill=255)


def sym_terminal(d):
    d.rounded_rectangle([6, 14, 122, 114], radius=12, outline=255, width=W)
    d.line([(26, 44), (50, 64), (26, 84)], fill=255, width=W, joint="curve")
    d.line([(60, 88), (96, 88)], fill=255, width=W)


def sym_chip(d):
    d.rounded_rectangle([26, 26, 102, 102], radius=10, outline=255, width=W)
    d.rectangle([48, 48, 80, 80], fill=255)
    for i in range(3):
        p = 42 + i * 22
        for a, b in (((p, 6), (p, 26)), ((p, 102), (p, 122)), ((6, p), (26, p)), ((102, p), (122, p))):
            d.line([a, b], fill=255, width=W - 2)


def sym_memory(d):
    d.rounded_rectangle([6, 34, 122, 88], radius=6, outline=255, width=W)
    for i in range(4):
        x = 20 + i * 26
        d.rectangle([x, 48, x + 14, 74], fill=255)
    for i in range(8):
        x = 14 + i * 14
        d.line([(x, 88), (x, 104)], fill=255, width=5)


def sym_network(d):
    d.ellipse([10, 10, 118, 118], outline=255, width=W)
    d.ellipse([40, 10, 88, 118], outline=255, width=W - 2)
    d.line([(10, 64), (118, 64)], fill=255, width=W - 2)
    d.line([(20, 36), (108, 36)], fill=255, width=W - 3)
    d.line([(20, 92), (108, 92)], fill=255, width=W - 3)


def sym_sidebar(d):
    d.rounded_rectangle([6, 16, 122, 112], radius=12, outline=255, width=W)
    d.line([(46, 16), (46, 112)], fill=255, width=W)


def sym_star(d):
    pts = []
    for i in range(10):
        a = -math.pi / 2 + i * math.pi / 5
        r = 58 if i % 2 == 0 else 24
        pts.append((64 + r * math.cos(a), 68 + r * math.sin(a)))
    d.polygon(pts, fill=255)


def sym_newfolder(d):
    sym_folder(d)
    d.line([(64, 62), (64, 96)], fill=255, width=W - 1)
    d.line([(47, 79), (81, 79)], fill=255, width=W - 1)


def sym_usb(d):
    d.line([(64, 14), (64, 100)], fill=255, width=W)
    d.polygon([(50, 28), (78, 28), (64, 6)], fill=255)
    d.line([(64, 64), (30, 44), (30, 30)], fill=255, width=W - 2)
    d.line([(64, 80), (98, 60), (98, 46)], fill=255, width=W - 2)
    d.ellipse([50, 96, 78, 124], fill=255)


def sym_battery(d):
    d.rounded_rectangle([6, 36, 110, 92], radius=12, outline=255, width=W)
    d.rounded_rectangle([20, 50, 82, 78], radius=6, fill=255)
    d.rectangle([112, 54, 122, 74], fill=255)


def sym_eject(d):
    d.polygon([(64, 14), (114, 72), (14, 72)], fill=255)
    d.rounded_rectangle([14, 90, 114, 110], radius=4, fill=255)


def sym_music(d):
    d.polygon([(44, 26), (104, 12), (104, 30), (44, 44)], fill=255)
    d.line([(48, 30), (48, 96)], fill=255, width=W)
    d.line([(100, 18), (100, 82)], fill=255, width=W)
    d.ellipse([18, 82, 52, 110], fill=255)
    d.ellipse([70, 68, 104, 96], fill=255)


def sym_video(d):
    d.rounded_rectangle([8, 30, 88, 98], radius=14, outline=255, width=W)
    d.polygon([(92, 56), (120, 36), (120, 92), (92, 72)], fill=255)


def sym_play(d):
    d.polygon([(34, 16), (110, 64), (34, 112)], fill=255)


def sym_pause(d):
    d.rounded_rectangle([28, 18, 54, 110], radius=6, fill=255)
    d.rounded_rectangle([74, 18, 100, 110], radius=6, fill=255)


def sym_prev(d):
    d.rounded_rectangle([16, 22, 32, 106], radius=4, fill=255)
    d.polygon([(110, 22), (110, 106), (38, 64)], fill=255)


def sym_next(d):
    d.rounded_rectangle([96, 22, 112, 106], radius=4, fill=255)
    d.polygon([(18, 22), (18, 106), (90, 64)], fill=255)


def sym_volume(d):
    d.polygon([(10, 46), (34, 46), (64, 18), (64, 110), (34, 82), (10, 82)], fill=255)
    for r in (22, 42):
        d.arc([64 - r, 64 - r, 64 + r, 64 + r], 300, 60, fill=255, width=W)


def sym_more(d):
    for x in (24, 64, 104):
        d.ellipse([x - 12, 52, x + 12, 76], fill=255)


def sym_weather(d):
    d.ellipse([20, 14, 76, 70], outline=255, width=W)
    d.ellipse([34, 54, 82, 102], fill=255)
    d.ellipse([62, 40, 116, 94], fill=255)
    d.rounded_rectangle([20, 74, 120, 112], radius=19, fill=255)


def sym_calendar(d):
    d.rounded_rectangle([12, 22, 116, 114], radius=14, outline=255, width=W)
    d.rectangle([12, 22, 116, 46], fill=255)
    for x in (38, 90):
        d.line([(x, 8), (x, 30)], fill=255, width=W)
    for i in range(6):
        x, y = 32 + (i % 3) * 32, 64 + (i // 3) * 26
        d.rounded_rectangle([x - 7, y - 7, x + 7, y + 7], radius=3, fill=255)


def sym_pin(d):
    d.polygon([(44, 14), (84, 14), (78, 24), (78, 56), (98, 76), (30, 76), (50, 56), (50, 24)], fill=255)
    d.line([(64, 76), (64, 118)], fill=255, width=W - 1)


def sym_globe(d):
    d.ellipse([12, 12, 116, 116], outline=255, width=W)
    d.ellipse([40, 12, 88, 116], outline=255, width=W - 2)
    d.line([(14, 64), (114, 64)], fill=255, width=W - 2)
    d.arc([22, -10, 106, 46], 30, 150, fill=255, width=W - 3)
    d.arc([22, 82, 106, 138], 210, 330, fill=255, width=W - 3)


def sym_bell(d):
    d.chord([26, 14, 102, 90], 180, 360, fill=255)
    d.polygon([(26, 52), (102, 52), (108, 92), (20, 92)], fill=255)
    d.rounded_rectangle([12, 86, 116, 100], radius=7, fill=255)
    d.ellipse([52, 98, 76, 122], fill=255)
    d.ellipse([56, 4, 72, 20], fill=255)


def sym_hand(d):
    for x, top in ((30, 34), (50, 16), (70, 14), (90, 26)):
        d.rounded_rectangle([x - 8, top, x + 8, 84], radius=8, fill=255)
    d.rounded_rectangle([22, 62, 98, 118], radius=26, fill=255)
    d.line([(26, 86), (8, 58)], fill=255, width=W + 7)


def sym_access(d):
    d.ellipse([52, 6, 76, 30], fill=255)
    d.line([(14, 42), (64, 52), (114, 42)], fill=255, width=W + 2, joint="curve")
    d.line([(64, 50), (64, 78)], fill=255, width=W + 4)
    d.line([(64, 76), (40, 120)], fill=255, width=W + 2)
    d.line([(64, 76), (88, 120)], fill=255, width=W + 2)


def sym_window(d):
    d.rounded_rectangle([10, 18, 118, 110], radius=12, outline=255, width=W)
    d.rectangle([10, 18, 118, 44], fill=255)
    d.rounded_rectangle([10, 18, 118, 50], radius=12, fill=255)
    d.rectangle([14, 44, 114, 48], fill=0)


def sym_text(d):
    d.polygon([(8, 108), (40, 18), (56, 18), (88, 108), (72, 108), (64, 84), (32, 84), (24, 108)], fill=255)
    d.polygon([(37, 70), (59, 70), (48, 36)], fill=0)
    d.ellipse([80, 58, 120, 110], outline=255, width=W)
    d.line([(116, 58), (116, 110)], fill=255, width=W)


def sym_mute(d):
    d.polygon([(10, 46), (34, 46), (64, 18), (64, 110), (34, 82), (10, 82)], fill=255)
    d.line([(80, 46), (116, 82)], fill=255, width=W)
    d.line([(116, 46), (80, 82)], fill=255, width=W)


def sym_screenshot(d):
    for x0, y0, dx, dy in ((10, 18, 1, 1), (118, 18, -1, 1), (10, 110, 1, -1), (118, 110, -1, -1)):
        d.line([(x0, y0 + dy * 26), (x0, y0), (x0 + dx * 26, y0)], fill=255, width=W, joint="curve")
    d.ellipse([46, 46, 82, 82], outline=255, width=W - 1)


def sym_crop(d):
    d.line([(34, 8), (34, 94), (120, 94)], fill=255, width=W + 1, joint="curve")
    d.line([(8, 34), (94, 34), (94, 120)], fill=255, width=W + 1, joint="curve")


def sym_mission(d):
    d.rounded_rectangle([8, 14, 58, 52], radius=7, fill=255)
    d.rounded_rectangle([70, 14, 120, 52], radius=7, fill=255)
    d.rounded_rectangle([26, 64, 102, 114], radius=8, outline=255, width=W - 1)


def sym_widgets(d):
    d.rounded_rectangle([8, 8, 60, 60], radius=12, fill=255)
    d.rounded_rectangle([68, 8, 120, 60], radius=12, outline=255, width=W - 1)
    d.rounded_rectangle([8, 68, 120, 120], radius=12, outline=255, width=W - 1)


def sym_snap(d):
    d.rounded_rectangle([8, 16, 120, 112], radius=12, outline=255, width=W)
    d.rounded_rectangle([18, 26, 58, 102], radius=5, fill=255)
    d.rounded_rectangle([68, 26, 110, 58], radius=5, fill=255)
    d.rounded_rectangle([68, 70, 110, 102], radius=5, fill=255)


def sym_wifi_off(d):
    sym_wifi(d)
    d.line([(18, 18), (110, 110)], fill=0, width=W + 8)
    d.line([(18, 18), (110, 110)], fill=255, width=W)


def sym_copy(d):
    d.rounded_rectangle([40, 10, 116, 86], radius=10, outline=255, width=W)
    d.rounded_rectangle([12, 42, 88, 118], radius=10, fill=0)
    d.rounded_rectangle([12, 42, 88, 118], radius=10, outline=255, width=W)


def sym_sparkle(d):
    """the assistant: a large four-pointed spark and a small one"""
    def spark(cx, cy, r, w):
        pts = []
        for i in range(8):
            a = -math.pi / 2 + i * math.pi / 4
            rr = r if i % 2 == 0 else w
            pts.append((cx + rr * math.cos(a), cy + rr * math.sin(a)))
        d.polygon(pts, fill=255)
    spark(56, 72, 52, 13)
    spark(102, 26, 22, 6)


def sym_mic(d):
    d.rounded_rectangle([42, 8, 86, 82], radius=22, fill=255)
    d.arc([22, 34, 106, 104], 0, 180, fill=255, width=W)
    d.line([(64, 104), (64, 122)], fill=255, width=W)
    d.line([(42, 122), (86, 122)], fill=255, width=W)

SYMBOLS = [
    ("SYM_LOGO", sym_logo), ("SYM_SEARCH", sym_search), ("SYM_CONTROL", sym_control), ("SYM_WIFI", sym_wifi),
    ("SYM_HOME", sym_home), ("SYM_DESKTOP", sym_desktop), ("SYM_DOC", sym_doc), ("SYM_APPS", sym_apps),
    ("SYM_DOWNLOAD", sym_download), ("SYM_DISK", sym_disk), ("SYM_TRASH", sym_trash), ("SYM_FOLDER", sym_folder),
    ("SYM_CLOCK", sym_clock), ("SYM_GEAR", sym_gear), ("SYM_USER", sym_user), ("SYM_USERS", sym_users),
    ("SYM_LOCK", sym_lock), ("SYM_POWER", sym_power), ("SYM_RESTART", sym_restart), ("SYM_MOON", sym_moon),
    ("SYM_SUN", sym_sun), ("SYM_DISPLAY", sym_display), ("SYM_DOCK", sym_dock), ("SYM_PHOTO", sym_photo),
    ("SYM_APPEARANCE", sym_appearance), ("SYM_KEYBOARD", sym_keyboard), ("SYM_MOUSE", sym_mouse),
    ("SYM_INFO", sym_info), ("SYM_LEFT", sym_left), ("SYM_RIGHT", sym_right), ("SYM_DOWN", sym_down),
    ("SYM_UP", sym_up), ("SYM_GRID", sym_grid), ("SYM_LIST", sym_list), ("SYM_PLUS", sym_plus),
    ("SYM_MINUS", sym_minus), ("SYM_CHECK", sym_check), ("SYM_CLOSE", sym_close), ("SYM_PENCIL", sym_pencil),
    ("SYM_BRUSH", sym_brush), ("SYM_ERASER", sym_eraser), ("SYM_LINE", sym_line), ("SYM_RECT", sym_rect),
    ("SYM_ELLIPSE", sym_ellipse), ("SYM_BUCKET", sym_bucket), ("SYM_DROPPER", sym_dropper), ("SYM_UNDO", sym_undo),
    ("SYM_TERMINAL", sym_terminal), ("SYM_CHIP", sym_chip), ("SYM_MEMORY", sym_memory),
    ("SYM_NETWORK", sym_network), ("SYM_SIDEBAR", sym_sidebar), ("SYM_STAR", sym_star),
    ("SYM_NEWFOLDER", sym_newfolder), ("SYM_USB", sym_usb), ("SYM_BATTERY", sym_battery), ("SYM_EJECT", sym_eject),
    ("SYM_MUSIC", sym_music), ("SYM_VIDEO", sym_video), ("SYM_PLAY", sym_play), ("SYM_PAUSE", sym_pause),
    ("SYM_PREV", sym_prev), ("SYM_NEXT", sym_next), ("SYM_VOLUME", sym_volume), ("SYM_MORE", sym_more),
    ("SYM_WEATHER", sym_weather), ("SYM_CALENDAR", sym_calendar), ("SYM_PIN", sym_pin), ("SYM_GLOBE", sym_globe),
    ("SYM_BELL", sym_bell), ("SYM_HAND", sym_hand), ("SYM_ACCESS", sym_access), ("SYM_WINDOW", sym_window),
    ("SYM_TEXT", sym_text), ("SYM_MUTE", sym_mute), ("SYM_SCREENSHOT", sym_screenshot), ("SYM_CROP", sym_crop),
    ("SYM_MISSION", sym_mission), ("SYM_WIDGETS", sym_widgets), ("SYM_SNAP", sym_snap), ("SYM_WIFI_OFF", sym_wifi_off),
    ("SYM_COPY", sym_copy), ("SYM_SPARKLE", sym_sparkle), ("SYM_MIC", sym_mic),
]


def render_symbol(fn, size):
    big = Image.new("L", (128 * 4, 128 * 4), 0)
    d = ImageDraw.Draw(big)

    class Scaled:
        def __getattr__(self, name):
            orig = getattr(d, name)

            def call(*args, **kw):
                if name in ("arc", "pieslice", "chord"):
                    args = [scale(args[0])] + list(args[1:])
                else:
                    args = [scale(a) for a in args]
                if "width" in kw:
                    kw["width"] = kw["width"] * 4
                if "radius" in kw:
                    kw["radius"] = kw["radius"] * 4
                return orig(*args, **kw)
            return call

    def scale(a):
        if isinstance(a, (list, tuple)):
            return type(a)(scale(v) for v in a)
        if isinstance(a, (int, float)):
            return a * 4
        return a

    fn(Scaled())
    pad = 8 * size // 128
    img = big.resize((size - 2 * pad, size - 2 * pad), Image.LANCZOS)
    out = Image.new("L", (size, size), 0)
    out.paste(img, (pad, pad))
    if size <= 16:
        out = out.point(lambda v: min(255, int(v * 1.25)))
    return list(out.tobytes())


def argb(img):
    raw = img.convert("RGBA").tobytes()
    out = []
    for i in range(0, len(raw), 4):
        r, g, b, a = raw[i:i + 4]
        out.append(a << 24 | r << 16 | g << 8 | b if a else 0)
    return out


def emit_bytes(name, data):
    print(f"static const uint8_t {name}[{len(data)}] = {{")
    for i in range(0, len(data), 24):
        print("    " + ", ".join(f"0x{b:02x}" for b in data[i:i + 24]) + ",")
    print("};\n")


def main():
    print("/* Generated by tools/mkicons.py. Do not edit. */")
    print("#include <synth/gui.h>\n")
    pack = bytearray()
    entries = []
    tiles = {}
    for name, fn in ICONS:
        art = fn()
        img = art.fg if isinstance(art, Tile) else art
        if isinstance(art, Tile):
            tiles[name] = art
        img = img.resize((SIZE, SIZE), Image.LANCZOS)
        packed = lz4pack.compress(lz4pack.planes(argb(img), SIZE))
        entries.append((name, len(pack), len(packed)))
        pack += packed
    pak = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "rootfs", "system", "icons.pak")
    with open(pak, "wb") as f:
        f.write(pack)
    print(f"const uint32_t icon_pack_size = {len(pack)};\n")
    def rgb(c):
        return f"0x{c[0]:02x}{c[1]:02x}{c[2]:02x}"
    print("const struct icon_entry icon_pack[ICON_COUNT] = {")
    for name, offset, n in entries:
        t = tiles.get(name)
        tile = (f", {{{rgb(t.top)}, {rgb(t.bottom)}, {t.glow}}}, {{{rgb(t.dtop)}, {rgb(t.dbottom)}, {t.dglow}}}"
                if t else "")
        print(f"    [{name}] = {{{SIZE}, {n}, {offset}{tile}}},")
    print("};\n")
    entries = []
    for name, fn in SYMBOLS:
        data = lz4pack.alpha_rows(render_symbol(fn, 16), 16) + lz4pack.alpha_rows(render_symbol(fn, 32), 32)
        packed = lz4pack.compress(data)
        var = name.lower() + "_lz"
        emit_bytes(var, packed)
        entries.append((name, var, len(packed)))
    print("const struct packed_image symbol_pack[SYM_COUNT] = {")
    for name, var, n in entries:
        print(f"    [{name}] = {{16, {n}, {var}}},")
    print("};")


main()
