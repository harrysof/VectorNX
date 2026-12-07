#!/usr/bin/env python3
"""Turn the source artwork into an NRO icon hbmenu can actually display.

hbmenu's icon path uses libjpeg-turbo and requires exactly 256x256; elf2nro
embeds the file byte-for-byte, it does not convert it. A raw PNG (or any other
size) therefore leaves the app with the default "invalid icon" tile.

Usage: prepare_icon.py <source image> <output.jpg>
"""

import sys

try:
    from PIL import Image
except ImportError:
    sys.exit(
        "prepare_icon.py needs Pillow: python -m pip install Pillow\n"
        "Alternatively supply a 256x256 JPEG as icon.png yourself."
    )


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__.strip(), file=sys.stderr)
        return 2

    src_path, out_path = sys.argv[1], sys.argv[2]
    img = Image.open(src_path).convert("RGBA")

    # Icon slots are square: centre-crop rather than stretching the artwork.
    w, h = img.size
    side = min(w, h)
    left = (w - side) // 2
    top = (h - side) // 2
    img = img.crop((left, top, left + side, top + side))
    resample = getattr(Image, "Resampling", Image).LANCZOS
    img = img.resize((256, 256), resample)

    # hbmenu reads icons as RGB. Composite transparency onto black (the same
    # background hbmenu uses for transparent theme PNGs) instead of letting the
    # alpha channel turn into undefined colour.
    background = Image.new("RGB", (256, 256), (0, 0, 0))
    background.paste(img, mask=img.getchannel("A"))
    background.save(out_path, "JPEG", quality=95, subsampling=0, optimize=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
