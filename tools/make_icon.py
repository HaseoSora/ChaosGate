"""Builds chaosgate.ico from the mark masks: python make_icon.py <out.ico> [preview.png] [--colour RRGGBB]"""
import os
import sys

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
ASSETS = os.path.join(HERE, "..", "launcher", "ChaosGate.Launcher", "assets")
COLOUR = (125, 105, 170)
SIZES = [16, 24, 32, 48, 64, 128, 256]


def emblem(px, colour):
    name = "mark-small.png" if px <= 64 else "mark.png"
    mask = Image.open(os.path.join(ASSETS, name)).convert("RGBA").getchannel("A")
    mask = mask.resize((px, px), Image.LANCZOS)
    img = Image.new("RGBA", (px, px), colour + (0,))
    img.putalpha(mask)
    return img


def main():
    args = sys.argv[1:]
    colour = COLOUR
    if "--colour" in args:
        i = args.index("--colour")
        colour = tuple(int(args[i + 1][k:k + 2], 16) for k in (0, 2, 4))
        del args[i:i + 2]
    out = args[0]
    images = [emblem(n, colour) for n in SIZES]
    images[-1].save(out, format="ICO", sizes=[(n, n) for n in SIZES], append_images=images[:-1])
    if len(args) > 1:
        width = sum(SIZES) + 10 * len(SIZES)
        both = Image.new("RGBA", (width, 512), (40, 40, 40, 255))
        both.paste(Image.new("RGBA", (width, 256), (235, 235, 235, 255)), (0, 256))
        x = 0
        for im in images:
            both.paste(im, (x, 0), im)
            both.paste(im, (x, 256), im)
            x += im.width + 10
        both.save(args[1])


if __name__ == "__main__":
    main()
