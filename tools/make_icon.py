"""Builds chaosgate.ico from the mark masks: python make_icon.py <out.ico> [preview.png]"""
import os
import sys

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
ASSETS = os.path.join(HERE, "..", "launcher", "ChaosGate.Launcher", "assets")
COLOUR = (125, 105, 170)
SIZES = [16, 24, 32, 48, 64, 128, 256]


def emblem(px):
    name = "mark-small.png" if px <= 64 else "mark.png"
    mask = Image.open(os.path.join(ASSETS, name)).convert("RGBA").getchannel("A")
    mask = mask.resize((px, px), Image.LANCZOS)
    img = Image.new("RGBA", (px, px), COLOUR + (0,))
    img.putalpha(mask)
    return img


def main():
    out = sys.argv[1]
    images = [emblem(n) for n in SIZES]
    images[-1].save(out, format="ICO", sizes=[(n, n) for n in SIZES], append_images=images[:-1])
    if len(sys.argv) > 2:
        width = sum(SIZES) + 10 * len(SIZES)
        both = Image.new("RGBA", (width, 512), (40, 40, 40, 255))
        both.paste(Image.new("RGBA", (width, 256), (235, 235, 235, 255)), (0, 256))
        x = 0
        for im in images:
            both.paste(im, (x, 0), im)
            both.paste(im, (x, 256), im)
            x += im.width + 10
        both.save(sys.argv[2])


if __name__ == "__main__":
    main()
