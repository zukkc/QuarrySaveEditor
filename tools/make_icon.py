#!/usr/bin/env python3
"""app.ico for QuarrySaveManager.

Motif: three stacked save-slot cards, top one active/highlighted. Reads as
"slots you can switch between", which is what the tool does. Deep charcoal ->
blood red gradient for the horror-game association without any literal imagery
that would turn to mush at 16px.
"""
from PIL import Image, ImageDraw

SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256]

BG_TOP  = (48, 46, 56)     # charcoal
BG_BOT  = (122, 26, 32)    # dark blood red
CARD_BK = (232, 228, 232)  # bone white
CARD_MD = (188, 182, 190)
CARD_LO = (150, 144, 154)
ACCENT  = (240, 78, 66)    # active-slot marker


def rounded_gradient(sz, radius):
    grad = Image.new("RGB", (1, sz))
    for y in range(sz):
        t = y / max(1, sz - 1)
        grad.putpixel((0, y), tuple(
            int(BG_TOP[i] + (BG_BOT[i] - BG_TOP[i]) * t) for i in range(3)))
    grad = grad.resize((sz, sz))
    mask = Image.new("L", (sz, sz), 0)
    ImageDraw.Draw(mask).rounded_rectangle([0, 0, sz - 1, sz - 1],
                                           radius=radius, fill=255)
    out = Image.new("RGBA", (sz, sz), (0, 0, 0, 0))
    out.paste(grad, (0, 0), mask)
    return out


def draw(sz):
    ss = 8 if sz <= 64 else 4
    S = sz * ss
    img = rounded_gradient(S, radius=int(S * 0.22))
    d = ImageDraw.Draw(img)

    cw, ch = S * 0.56, S * 0.135          # card width / height
    cx = S * 0.5
    rad = int(S * 0.035)

    if sz >= 32:
        # three cards, receding upward with decreasing width and value
        specs = [
            (0.700, cw * 0.78, CARD_LO),
            (0.545, cw * 0.89, CARD_MD),
            (0.375, cw * 1.00, CARD_BK),   # active, drawn last = on top
        ]
        for cy_f, w, col in specs:
            cy = S * cy_f
            d.rounded_rectangle([cx - w / 2, cy - ch / 2, cx + w / 2, cy + ch / 2],
                                radius=rad, fill=col)
        # accent bar on the active card
        ay = S * 0.375
        bw = cw * 0.13
        d.rounded_rectangle([cx - cw / 2 + S * 0.045, ay - ch * 0.28,
                             cx - cw / 2 + S * 0.045 + bw, ay + ch * 0.28],
                            radius=int(S * 0.015), fill=ACCENT)
    else:
        # tiny: two chunky cards only, thicker, higher contrast
        for cy_f, w, col in [(0.640, cw * 0.82, CARD_LO), (0.395, cw, CARD_BK)]:
            cy = S * cy_f
            h2 = ch * 1.18
            d.rounded_rectangle([cx - w / 2, cy - h2 / 2, cx + w / 2, cy + h2 / 2],
                                radius=rad, fill=col)
        ay = S * 0.395
        bw = cw * 0.17
        d.rectangle([cx - cw / 2 + S * 0.05, ay - ch * 0.42,
                     cx - cw / 2 + S * 0.05 + bw, ay + ch * 0.42], fill=ACCENT)

    return img.resize((sz, sz), Image.LANCZOS)


frames = [draw(s) for s in SIZES]
frames[-1].save("src/app.ico", format="ICO",
                sizes=[(s, s) for s in SIZES], append_images=frames[:-1])
print("wrote src/app.ico", SIZES)
