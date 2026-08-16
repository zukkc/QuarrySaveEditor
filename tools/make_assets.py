#!/usr/bin/env python3
"""make_assets.py - build src/assets.qpk from the raw game art.

The pack holds pre-scaled BGRA bitmaps, each zlib-deflated. Storing raw pixels
rather than PNG means the app needs no image decoder: it already links mz for
the save format, so inflate is free and there is nothing else to add.

Layout (little-endian):
    char   magic[4]  "QPK1"
    u32    count
    entry[count] {
        char name[24]      NUL-padded
        u32  w, h
        u32  offset        from the start of the data block
        u32  compressed
        u32  raw           == w*h*4
    }
    u8     data[]          concatenated zlib streams

Banners: banners.png is 4096x4132, ten stripes of 413.2px.
    row 0      epilogue
    rows 1..9  chapters 1..9
There is no chapter 10 stripe and no prologue stripe; the app maps Act10 to
row 9 and the Prologue to chapter 5, as instructed.
"""
import os, struct, zlib
from PIL import Image

SRC = "imgs"
OUT = "src/assets.qpk"

BANNER_W, BANNER_H = 560, 114     # tiles are ~450x86 at 96 dpi; headroom for 125%
FACE_W,   FACE_H   = 150, 222     # also used, at native size, in the info panel

# file stem -> character id used by quarrysave.cpp
FACES = {
    "Laura Kearney":   "Laura",
    "Abigail Blyg":    "Abigail",
    "Emma Mountebank": "Emma",
    "Jacob Custos":    "Jacob",
    "Dylan Lenivy":    "Dylan",
    "Kaitlyn Ka":      "Kaitlyn",
    "Max Brinly":      "Max",
    "Ryan Erzahler":   "Ryan",
    "nick":            "Nicholas",
}

entries = []          # (name, w, h, compressed_bytes)


def add(name, img):
    if img.mode != "RGBA":
        img = img.convert("RGBA")
    raw = img.tobytes("raw", "BGRA")          # what CreateDIBSection wants
    comp = zlib.compress(raw, 9)
    entries.append((name, img.size[0], img.size[1], comp))
    print("  %-20s %4dx%-4d raw %6d -> %6d  (%.0f%%)"
          % (name, img.size[0], img.size[1], len(raw), len(comp),
             100.0 * len(comp) / len(raw)))


def feather(img):
    """Bake a soft edge into the portrait's alpha.

    The source art is opaque with a near-black backdrop, so drawing it straight
    onto chapter art reads as a hard black rectangle. Ramping alpha down towards
    the right and along the top/bottom lets it dissolve into the banner instead.
    """
    img = img.convert("RGBA")
    w, h = img.size
    a = img.getchannel("A").load()
    px = img.load()
    fade_r = int(w * 0.42)          # right edge: long, this is the seam
    fade_v = int(h * 0.10)          # top/bottom: short, just kills the hard cut
    for y in range(h):
        vy = 255
        if y < fade_v:
            vy = int(255 * y / fade_v)
        elif y > h - 1 - fade_v:
            vy = int(255 * (h - 1 - y) / fade_v)
        for x in range(w):
            vx = 255
            if x > w - 1 - fade_r:
                t = (w - 1 - x) / float(fade_r)
                vx = int(255 * t * t)     # quadratic: holds the face, drops fast
            v = min(vx, vy)
            r, g, b, al = px[x, y]
            px[x, y] = (r, g, b, al * v // 255)
    return img


def cover(img, w, h):
    """Scale to fill w x h, cropping the overflow, anchored centre."""
    sw, sh = img.size
    s = max(w / sw, h / sh)
    nw, nh = max(1, int(round(sw * s))), max(1, int(round(sh * s)))
    img = img.resize((nw, nh), Image.LANCZOS)
    x = (nw - w) // 2
    y = (nh - h) // 2
    return img.crop((x, y, x + w, y + h))


# The title logo, alpha-trimmed and scaled for the header. 2:1, not square.
print("logo:")
_lg = Image.open(os.path.join(SRC, "logo.png")).convert("RGBA")
_bb = _lg.getbbox()
if _bb:
    _lg = _lg.crop(_bb)
LOGO_H = 120
add("logo", _lg.resize((int(round(_lg.size[0] * LOGO_H / _lg.size[1])), LOGO_H),
                       Image.LANCZOS))

# Cast posters, one per theme, used as the info-panel watermark. Kept small:
# they are rendered at a few percent opacity, so detail is invisible and the
# pack would otherwise double in size for nothing.
print("posters:")
POSTER_W = 360
for _theme in ("light", "dark"):
    _pp = os.path.join(SRC, "poster_%s.jpg" % _theme)
    if os.path.exists(_pp):
        _po = Image.open(_pp).convert("RGBA")
        _ph = int(round(POSTER_W * _po.size[1] / _po.size[0]))
        add("poster_" + _theme, _po.resize((POSTER_W, _ph), Image.LANCZOS))
    else:
        print("  MISSING", _pp)

print("banners:")
b = Image.open(os.path.join(SRC, "banners.png")).convert("RGB")
rowh = b.size[1] / 10.0
for i in range(10):
    strip = b.crop((0, int(round(i * rowh)), b.size[0], int(round((i + 1) * rowh))))
    name = "banner_epilogue" if i == 0 else "banner_ch%d" % i
    add(name, cover(strip, BANNER_W, BANNER_H))

print("faces:")
target_ar = FACE_W / float(FACE_H)
for stem, cid in FACES.items():
    p = os.path.join(SRC, stem + ".png")
    if not os.path.exists(p):
        print("  MISSING", p)
        continue
    im = Image.open(p).convert("RGBA")
    sw, sh = im.size
    # Crop to the icon aspect around the face, which sits centred horizontally.
    cw = int(round(sh * target_ar))
    if cw <= sw:
        x = (sw - cw) // 2
        im = im.crop((x, 0, x + cw, sh))
    im = im.resize((FACE_W, FACE_H), Image.LANCZOS)
    add("face_" + cid, feather(im))

# ---- serialise -------------------------------------------------------------
hdr = b"QPK1" + struct.pack("<I", len(entries))
ENTSZ = 24 + 4 * 5
data = b""
table = b""
for name, w, h, comp in entries:
    nb = name.encode("ascii")
    assert len(nb) < 24, name
    table += nb + b"\0" * (24 - len(nb))
    table += struct.pack("<IIIII", w, h, len(data), len(comp), w * h * 4)
    data += comp

os.makedirs(os.path.dirname(OUT), exist_ok=True)
with open(OUT, "wb") as f:
    f.write(hdr); f.write(table); f.write(data)
print("\nwrote %s: %d entries, %d bytes (%.2f MB)"
      % (OUT, len(entries), len(hdr) + len(table) + len(data),
         (len(hdr) + len(table) + len(data)) / 1048576.0))
