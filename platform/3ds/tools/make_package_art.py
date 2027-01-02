#!/usr/bin/env python3
"""Generate the Home Menu art from the project's own logo and icon.

  banner.png   256x128, docs/logo.png fitted with a margin, transparent background
  icon.png     48x48, docs/icon.png
  silence.wav  banner audio where the build has no jingle: bannertool needs a file

Deterministic: same inputs give the same bytes, so the outputs are committed.
"""
import pathlib
import struct

from PIL import Image

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]
OUT = HERE.parent / "package"
BANNER = (256, 128)
MARGIN = 8


def scaled(img, size):
    # Resize in premultiplied alpha so transparent edges do not pick up dark fringes.
    return img.convert("RGBa").resize(size, Image.LANCZOS).convert("RGBA")


def main():
    logo = Image.open(REPO / "docs" / "logo.png").convert("RGBA")
    fit = min((BANNER[0] - 2 * MARGIN) / logo.width, (BANNER[1] - 2 * MARGIN) / logo.height)
    size = (round(logo.width * fit), round(logo.height * fit))
    banner = Image.new("RGBA", BANNER, (0, 0, 0, 0))
    banner.paste(scaled(logo, size), ((BANNER[0] - size[0]) // 2, (BANNER[1] - size[1]) // 2))
    banner.save(OUT / "banner.png", optimize=True)

    icon = Image.open(REPO / "docs" / "icon.png").convert("RGBA")
    scaled(icon, (48, 48)).save(OUT / "icon.png", optimize=True)

    rate, frames = 32728, 32728 // 4  # a quarter second of mono 16-bit silence
    data = b"\0\0" * frames
    header = b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVEfmt " + struct.pack(
        "<IHHIIHH", 16, 1, 1, rate, rate * 2, 2, 16) + b"data" + struct.pack("<I", len(data))
    (OUT / "silence.wav").write_bytes(header + data)


if __name__ == "__main__":
    main()
