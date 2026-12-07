"""Draws the ChaosGate emblem and writes a multi-size .ico plus a preview PNG.

Usage: python make_icon.py <out.ico> [preview.png]
The launcher draws the same emblem in GateEmblem.cs; keep the proportions in step.
"""
import math
import sys

from PIL import Image, ImageDraw

BACK = (16, 16, 16, 255)
EDGE = (138, 84, 24, 255)
AMBER = (232, 160, 64, 255)
CREAM = (248, 232, 168, 255)
DEEP = (120, 64, 0, 255)

SIZES = [16, 24, 32, 48, 64, 128, 256]
SS = 4


def poly(cx, cy, r, n, rot):
    return [(cx + r * math.cos(rot + i * 2 * math.pi / n), cy + r * math.sin(rot + i * 2 * math.pi / n)) for i in range(n)]


def arc_band(d, cx, cy, r_out, r_in, a0, a1, fill, steps=48):
    pts = []
    for i in range(steps + 1):
        a = math.radians(a0 + (a1 - a0) * i / steps)
        pts.append((cx + r_out * math.cos(a), cy + r_out * math.sin(a)))
    for i in range(steps, -1, -1):
        a = math.radians(a0 + (a1 - a0) * i / steps)
        pts.append((cx + r_in * math.cos(a), cy + r_in * math.sin(a)))
    d.polygon(pts, fill=fill)


def blade(d, cx, cy, ang, r_tip, r_base, half_w, fill):
    a = math.radians(ang)
    ux, uy = math.cos(a), math.sin(a)
    px, py = -uy, ux
    tip = (cx + ux * r_tip, cy + uy * r_tip)
    mid = (r_tip + r_base) / 2
    left = (cx + ux * mid + px * half_w, cy + uy * mid + py * half_w)
    right = (cx + ux * mid - px * half_w, cy + uy * mid - py * half_w)
    base = (cx + ux * r_base, cy + uy * r_base)
    d.polygon([tip, left, base, right], fill=fill)


def emblem(px):
    s = px * SS
    img = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    c = s / 2
    small = px <= 24

    d.ellipse([c - s * 0.49, c - s * 0.49, c + s * 0.49, c + s * 0.49], fill=BACK)
    d.ellipse([c - s * 0.49, c - s * 0.49, c + s * 0.49, c + s * 0.49], outline=EDGE, width=max(SS, int(s * 0.02)))

    if small:
        arc_band(d, c, c, s * 0.42, s * 0.33, 0, 360, AMBER, 96)
    else:
        for k in range(3):
            a0 = -30 + k * 120 - 50
            arc_band(d, c, c, s * 0.43, s * 0.40, a0, a0 + 100, AMBER)
        for k in range(3):
            a0 = -90 + k * 120 + 13
            arc_band(d, c, c, s * 0.355, s * 0.305, a0, a0 + 94, CREAM)

    for k in range(3):
        ang = -90 + k * 120
        blade(d, c, c, ang, s * (0.12 if small else 0.17), s * (0.36 if small else 0.43),
              s * (0.09 if small else 0.045), AMBER)

    d.polygon(poly(c, c, s * (0.14 if small else 0.12), 6, 0), fill=CREAM)
    d.polygon(poly(c, c, s * (0.075 if small else 0.07), 6, 0), fill=BACK)
    if not small:
        d.polygon(poly(c, c, s * 0.035, 6, 0), fill=AMBER)

    return img.resize((px, px), Image.LANCZOS)


def main():
    out = sys.argv[1]
    images = [emblem(n) for n in SIZES]
    images[-1].save(out, format="ICO", sizes=[(n, n) for n in SIZES], append_images=images[:-1])
    if len(sys.argv) > 2:
        sheet = Image.new("RGBA", (sum(SIZES) + 10 * len(SIZES), 256), (40, 40, 40, 255))
        x = 0
        for im in images:
            sheet.paste(im, (x, 0), im)
            x += im.width + 10
        light = Image.new("RGBA", sheet.size, (235, 235, 235, 255))
        x = 0
        for im in images:
            light.paste(im, (x, 0), im)
            x += im.width + 10
        both = Image.new("RGBA", (sheet.width, 512))
        both.paste(sheet, (0, 0))
        both.paste(light, (0, 256))
        both.save(sys.argv[2])


if __name__ == "__main__":
    main()
