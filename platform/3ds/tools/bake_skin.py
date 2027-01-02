#!/usr/bin/env python3
"""Converts a skin's pictures into what the console's GPU takes as it is.

    bake_skin.py --skin <skin dir> --out <dir> [--only title,entry,...] [--scale 0.3125]

Every PNG under <skin>/Graphics is scaled to the console's screen (400 of the skin's 1280 columns), cut down to the
part that is not fully transparent, and packed with its neighbours into pages of at most 1024x1024, which tex3ds
turns into the GPU's tiled layout. Pictures that are loaded together share pages: a group is everything below the
nearest folder that has a texture.json.

With --only, the other top-level folders are listed in the manifest by size alone: the game can lay their screens
out, and nothing of them is drawn. That is a build for testing a few screens.

Output:
    <out>/Baked/<screen>.pak    the pages of one top-level folder, one after another
    <out>/Baked/manifest.bin    picture path -> page, place and sizes (layout in write_manifest, read by baked.cpp)
    <out>/report.txt

A page is stored packed with LZ4 where that makes it at least an eighth smaller, which nearly every page is: reading
it is what takes the console long, unpacking it hardly anything (page_unpack.h).

Pages are RGBA8 with colour already multiplied by alpha, or, for the groups listed in compressed_groups.txt,
ETC1 (no transparency on the page) or ETC1A4, which hold the colour itself: block compression would otherwise
leave colour in transparent pixels, and the renderer multiplies by alpha for these pages. The skin itself is only
read.
"""
import argparse
import ctypes
import fnmatch
import hashlib
import json
import math
import shutil
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

import numpy as np
from PIL import Image

BAKER_VERSION = 4
MAX_PAGE = 1024
MIN_PAGE = 8
MARGIN = 1  # copied edge pixels around every picture in a page, against bleeding under bilinear filtering
MAX_STORED = MAX_PAGE - 2 * MARGIN
NO_PAGE = 0xFFFFFFFF
FORMAT_RGBA8 = 0   # premultiplied, 4 bytes a pixel
FORMAT_ETC1 = 1    # colour itself, no alpha, half a byte a pixel
FORMAT_ETC1A4 = 2  # colour itself and 4-bit alpha, one byte a pixel
ETC1_QUALITY = "medium"  # "high" is five times slower for well under 1 dB
# A compressed page that comes out worse than this is stored at full quality: by eye, 26.7 dB looks right and 20.6 dB
# breaks up.
MIN_ETC_DB = 26.0
# The GPU's time goes by pixels, empty ones too, so the pictures come with outlines (outline()).
OUTLINE_POINTS = 8
OUTLINE_CORNER = 40   # pixels a corner has to leave out to be worth its triangle
OUTLINE_SAVES = 300   # pixels a whole outline has to leave out to be worth the CPU's time (some 5 us of the GPU's), and
OUTLINE_SHARE = 0.08  # the least share of the rectangle
OUTLINE_PIECES = 4    # A part may have several outlines, each for a stretch of its rows or columns:
OUTLINE_PIECE = 500   # pixels another piece has to leave out, and
OUTLINE_CUTS = 16     # the stretches it may be cut into, before some are put together
PAGE_LAZY = 0x100  # flag in a page's format field: read at its first draw, not when its pictures load
PAGE_PACKED = 0x200  # flag there: LZ4 in the pack
# Packed pages: blocks of BLOCK bytes, each packed on its own and led by its packed size (page_unpack.h).
BLOCK = 128 * 1024
MAX_PACKED_BLOCK = 128 * 1024 - 4  # what the console's buffer takes
LZ4_LEVEL = 9  # level 12 takes 8 times as long for 0.6 %
LZ4_SOURCE = Path(__file__).resolve().parents[1] / "vendor" / "lz4" / "lib"


def fnv1a64(text: str) -> int:
    value = 0xCBF29CE484222325
    for byte in text.encode("utf-8"):
        value = ((value ^ byte) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return value


def power_of_two(value: int) -> int:
    size = MIN_PAGE
    while size < value:
        size *= 2
    return size


def scale_picture(path: Path, scale: float) -> dict:
    """One picture: logical size, alpha border, and the trimmed premultiplied pixels at console scale."""
    with Image.open(path) as source:
        image = source.convert("RGBA")
    width, height = image.size
    box = image.getchannel("A").getbbox()
    border = (box[0], box[1], box[2] - box[0], box[3] - box[1]) if box else (0, 0, 0, 0)
    full = (min(MAX_STORED, max(1, round(width * scale))), min(MAX_STORED, max(1, round(height * scale))))
    # Pillow filters in premultiplied space for this mode; the bytes that come out stay premultiplied.
    scaled = image.convert("RGBa").resize(full, Image.Resampling.LANCZOS)
    pixels = Image.frombuffer("RGBA", full, scaled.tobytes(), "raw", "RGBA", 0, 1)
    box = pixels.getchannel("A").getbbox()
    if not box:
        return {"logical": (width, height), "border": border, "full": full, "trim": (0, 0, 0, 0), "pixels": None}
    # One transparent pixel stays around the content where the picture has it, so its edge filters as before.
    left, top = max(0, box[0] - 1), max(0, box[1] - 1)
    right, bottom = min(full[0], box[2] + 1), min(full[1], box[3] + 1)
    return {
        "logical": (width, height),
        "border": border,
        "full": full,
        "trim": (left, top, right - left, bottom - top),
        "pixels": pixels.crop((left, top, right, bottom)),
    }


def frames_of(folder: Path) -> dict[str, list[tuple[int, int, int, int]]]:
    """The parts that a folder's texture.json cuts its pictures into: file name -> rectangles in the skin's pixels."""
    try:
        layout = json.loads((folder / "texture.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    frames: dict[str, list[tuple[int, int, int, int]]] = {}
    for name, places in layout.items() if isinstance(layout, dict) else ():
        first = places[0] if isinstance(places, list) and places else places
        if not isinstance(first, dict) or not isinstance(first.get("crop"), list):
            continue
        file = places.get("file") if isinstance(places, dict) else None
        rects = [tuple(int(value) for value in rect[:4]) for rect in first["crop"]
                 if isinstance(rect, list) and len(rect) >= 4 and all(value == int(value) >= 0 for value in rect[:4])]
        frames.setdefault(file if isinstance(file, str) else f"{name}.png", []).extend(rects)
    return frames


def turn(a: tuple[float, float], b: tuple[float, float], c: tuple[float, float]) -> float:
    return (b[0] - a[0]) * (c[1] - b[1]) - (b[1] - a[1]) * (c[0] - b[0])


def convex_hull(points: list[tuple[float, float]]) -> list[tuple[float, float]]:
    def half(ordered: list[tuple[float, float]]) -> list[tuple[float, float]]:
        chain: list[tuple[float, float]] = []
        for point in ordered:
            while len(chain) > 1 and turn(chain[-2], chain[-1], point) <= 0:
                chain.pop()
            chain.append(point)
        return chain[:-1]

    ordered = sorted(set(points))
    return half(ordered) + half(ordered[::-1])


def flat(points: list[tuple[float, float]]) -> bool:
    """A corner less than half a pixel off the line between its neighbours: it could turn inwards when it is drawn."""
    return any(turn(points[i - 2], points[i - 1], points[i]) < max(math.dist(points[i - 2], points[i]) * 0.5, 0.5)
               for i in range(len(points)))


def area_of(corners: list[tuple[float, float]]) -> float:
    return sum(a[0] * b[1] - b[0] * a[1] for a, b in zip(corners, corners[1:] + corners[:1])) / 2


def fewer_corners(corners: list[tuple[float, float]], kept: set[tuple[float, float]],
                  low: tuple[float, float], high: tuple[float, float]) -> list[tuple[float, float]]:
    """Takes an edge away where its neighbours, made longer, meet outside of it: the one that adds the least, again
    and again. The corners in `kept` stay, and nothing goes beyond `low` and `high`."""
    corners = list(corners)
    while len(corners) > 4:
        best = None
        for i in range(len(corners)):
            a, b, c, d = (corners[(i + step) % len(corners)] for step in range(4))
            across = (b[0] - a[0]) * (c[1] - d[1]) - (b[1] - a[1]) * (c[0] - d[0])
            if abs(across) < 1e-9 or b in kept or c in kept:
                continue
            along = ((d[0] - a[0]) * (c[1] - d[1]) - (d[1] - a[1]) * (c[0] - d[0])) / across
            meet = (a[0] + along * (b[0] - a[0]), a[1] + along * (b[1] - a[1]))
            beyond = (meet[0] - c[0]) * (c[0] - d[0]) + (meet[1] - c[1]) * (c[1] - d[1])
            if along < 1 or beyond < 0 or not all(
                    least - 1e-6 <= value <= most + 1e-6 for value, least, most in zip(meet, low, high)):
                continue
            more = abs(turn(b, meet, c)) / 2
            if best is None or more < best[0]:
                best = (more, i, meet)
        if best is None or (len(corners) <= OUTLINE_POINTS and best[0] > OUTLINE_CORNER and not flat(corners)):
            break
        _, i, meet = best
        corners[(i + 1) % len(corners)] = meet
        del corners[(i + 2) % len(corners)]
    return corners


class Spans:
    """What a drawn part of a picture shows, line by line: (line, first, end) in pixels of the part, which is `length`
    lines of `width`. `down`: the lines are rows; otherwise columns."""

    def __init__(self, lines: list[tuple[float, float, float]], width: float, length: float, down: bool):
        self.lines, self.width, self.length, self.down = lines, width, length, down

    def reach(self, margin: float, start: float, end: float) -> list[tuple[float, float]]:
        """The corners of the pixels that show something, each `margin` larger on every side, as far as they lie between
        two lines. (Filtered, a pixel shows up to half a pixel beyond itself.)"""
        points = []
        for line, first, last in self.lines:
            low, high = max(line - margin, start), min(line + 1 + margin, end)
            if low <= high:
                points += [(min(max(x, 0.0), self.width), y)
                           for x in (first - margin, last + margin) for y in (low, high)]
        return points

    def piece(self, start: int, end: int) -> list[tuple[int, int]] | None:
        """A convex shape around everything between two lines, all in 255ths of the part; None if it cannot be had, empty
        if there is nothing. On a line where one piece ends and the next begins, both have the same two corners: no
        pixel is drawn twice or left out there, however the picture is turned."""
        to_x, to_y = self.width / 255, self.length / 255
        kept: dict[tuple[float, float], tuple[int, int]] = {}
        for cut in {start, end} - {0, 255}:
            touching = [x for x, _ in self.reach(1.0, cut * to_y, cut * to_y)]
            if touching:
                left = max(math.floor(min(touching) / to_x + 1e-6), 0)
                right = min(math.ceil(max(touching) / to_x - 1e-6), 255)
                kept |= {(x * to_x, cut * to_y): (x, cut) for x in (left, right)}
        points = self.reach(1.0, start * to_y, end * to_y)
        if not points:
            return []
        corners = convex_hull(points + list(kept))
        corners = fewer_corners(corners, kept.keys(), (0.0, start * to_y), (self.width, end * to_y))
        if not 3 <= len(corners) <= OUTLINE_POINTS:
            return None
        middle = (sum(x for x, _ in corners) / len(corners), sum(y for _, y in corners) / len(corners))
        needed = convex_hull(self.reach(0.75, start * to_y, end * to_y))
        for wider in range(6):  # rounding to 255ths can cut something off: then a little larger
            stored: list[tuple[int, int]] = []
            for corner in corners:
                point = kept.get(corner) or (
                    min(max(round((corner[0] + (corner[0] - middle[0]) / self.width * wider * 2) / to_x), 0), 255),
                    min(max(round((corner[1] + (corner[1] - middle[1]) / self.length * wider * 2) / to_y), start), end))
                if point not in stored:
                    stored.append(point)
            placed = [(x * to_x, y * to_y) for x, y in stored]
            if len(placed) >= 3 and not flat(placed) and all(
                    turn(placed[i - 1], placed[i], point) >= -1e-6 for i in range(len(placed)) for point in needed):
                return stored
        return None

    def area(self, pieces: list[list[tuple[int, int]]]) -> float:
        return sum(area_of(piece) for piece in pieces if piece) * self.width * self.length / 255 ** 2

    def cuts(self) -> list[int]:
        """Where to cut the part into pieces so that they leave out the most, each worth its own drawing."""
        places = sorted({round(i * 255 / OUTLINE_CUTS) for i in range(OUTLINE_CUTS + 1)})
        costs = {}
        for i, start in enumerate(places):
            for end in places[i + 1:]:
                points = self.reach(1.0, start * self.length / 255, end * self.length / 255)
                costs[start, end] = area_of(convex_hull(points)) + OUTLINE_PIECE if points else 0.0
        best: dict[int, tuple[float, list[int]]] = {0: (0.0, [0])}
        for _ in range(OUTLINE_PIECES):
            further = dict(best)
            for start, (cost, way) in best.items():
                for end in places:
                    if end <= start:
                        continue
                    total = cost + costs[start, end]
                    if end not in further or total < further[end][0]:
                        further[end] = (total, way + [end])
            best = further
        return best[255][1]


def outline(shown: np.ndarray, box: tuple[float, float, float, float]) -> list[bytes]:
    """Convex shapes of at most OUTLINE_POINTS corners around everything a drawn part of a picture shows, or none if they
    leave out too little: one, or a few beside or above each other. `shown`: which pixels of the stored picture are not
    empty; `box`: the part, in the same pixels. The corners come as two bytes each, x and y, in 255ths of the box."""
    x0, y0, x1, y1 = box
    wide, high = x1 - x0, y1 - y0
    # A pixel more on every side: filtered, a neighbour's edge shows inside the box.
    left, top = max(0, math.floor(x0) - 1), max(0, math.floor(y0) - 1)
    part = shown[top:max(0, math.ceil(y1) + 1), left:max(0, math.ceil(x1) + 1)]
    if wide <= 0 or high <= 0 or not part.any():
        return []

    def lines(pixels: np.ndarray, line: float, across: float) -> list[tuple[float, float, float]]:
        return [(int(i) + line, int(np.argmax(pixels[i])) + across,
                 pixels.shape[1] - int(np.argmax(pixels[i][::-1])) + across) for i in np.nonzero(pixels.any(axis=1))[0]]

    rows = Spans(lines(part, top - y0, left - x0), wide, high, True)
    whole = rows.piece(0, 255)
    best, least = None, wide * high
    if whole:
        best, least = (rows, [whole]), rows.area([whole])
    if least - part.sum() > 2 * OUTLINE_PIECE:
        for spans in (rows, Spans(lines(part.T, left - x0, top - y0), high, wide, False)):
            cuts = spans.cuts()
            pieces = [spans.piece(start, end) for start, end in zip(cuts, cuts[1:])]
            if None in pieces:
                continue
            pieces = [piece for piece in pieces if piece]
            area = spans.area(pieces) + (len(pieces) - 1) * OUTLINE_PIECE
            if area < least:
                best, least = (spans, pieces), area
    if best is None or wide * high - least < max(OUTLINE_SAVES, wide * high * OUTLINE_SHARE):
        return []
    spans, pieces = best
    return [bytes(value for x, y in piece for value in ((x, y) if spans.down else (y, x))) for piece in pieces]


def outlines_of(picture: dict, frames: list[tuple[int, int, int, int]]) -> list[tuple]:
    """The outlines worth having, of the whole picture and of each of its frames: (x, y, w, h in the skin's pixels, the
    corners)."""
    if picture["pixels"] is None:
        return []
    shown = np.asarray(picture["pixels"]).any(axis=2)
    (width, height), (left, top, trim_w, trim_h) = picture["logical"], picture["trim"]
    scale_x, scale_y = picture["full"][0] / width, picture["full"][1] / height
    found = []
    for x, y, w, h in sorted(set(frames) | {(0, 0, width, height)}, key=lambda rect: (rect[1], rect[0], rect[2:])):
        box = (max(x * scale_x - left, 0), max(y * scale_y - top, 0),
               min((x + w) * scale_x - left, trim_w), min((y + h) * scale_y - top, trim_h))
        found += [(x, y, w, h, corners) for corners in outline(shown, box)]
    return found


def shelf_pack(sizes: list[tuple[int, int]], page_width: int, page_height: int) -> list[tuple[int, int]]:
    """Places rectangles (given tallest first) on shelves of one page for as long as they fit; returns their places."""
    places = []
    x = y = shelf = 0
    for width, height in sizes:
        if x + width > page_width:
            x, y, shelf = 0, y + shelf, 0
        if width > page_width or y + height > page_height:
            break
        places.append((x, y))
        x += width
        shelf = max(shelf, height)
    return places


def pack_pages(sizes: list[tuple[int, int]]) -> tuple[list[tuple[int, int, int]], list[tuple[int, int]]]:
    """Packs rectangles (tallest first) into as many pages as it takes. A page's sides are powers of two, so a
    page that is too large for what goes on it wastes memory on the console: each page gets the size that it
    fills best, and among sizes that fill about equally well the one that takes the most.
    Returns (page, x, y) per rectangle and the page sizes."""
    side = MIN_PAGE
    sides = []
    while side <= MAX_PAGE:
        sides.append(side)
        side *= 2
    placed: list[tuple[int, int, int]] = []
    pages: list[tuple[int, int]] = []
    start = 0
    while start < len(sizes):
        rest = sizes[start:]
        candidates = []
        for page_width in sides:
            for page_height in sides:
                places = shelf_pack(rest, page_width, page_height)
                if places:
                    packed = sum(w * h for w, h in rest[:len(places)])
                    candidates.append((packed / (page_width * page_height), packed, page_width, page_height, places))
        best_fill = max(candidate[0] for candidate in candidates)
        _, _, page_width, page_height, places = max(
            (c for c in candidates if c[0] >= best_fill - 0.08), key=lambda c: (c[1], c[0]))
        placed.extend((len(pages), x, y) for x, y in places)
        pages.append((page_width, page_height))
        start += len(places)
    return placed, pages


def straight_colour(canvas: Image.Image) -> Image.Image:
    """The premultiplied page with its colour divided by alpha again, and the colour of nearby visible pixels
    spread into transparent ones (up to 6 pixels): block compression then spends nothing on edges that cannot
    be seen, and linear filtering at a picture's edge does not pull in black."""
    pixels = np.asarray(canvas, dtype=np.float32)
    alpha = pixels[..., 3]
    colour = np.where(alpha[..., None] > 0, pixels[..., :3] * 255.0 / np.maximum(alpha, 1.0)[..., None], 0.0)
    known = alpha > 0
    height, width = known.shape
    for _ in range(6):
        if known.all() or not known.any():
            break
        padded_colour = np.pad(colour * known[..., None], ((1, 1), (1, 1), (0, 0)))
        padded_known = np.pad(known.astype(np.float32), 1)
        total = np.zeros_like(colour)
        count = np.zeros(known.shape, dtype=np.float32)
        for dy in (0, 1, 2):
            for dx in (0, 1, 2):
                if dy == 1 and dx == 1:
                    continue
                total += padded_colour[dy:dy + height, dx:dx + width]
                count += padded_known[dy:dy + height, dx:dx + width]
        grown = ~known & (count > 0)
        colour[grown] = total[grown] / count[grown][:, None]
        known = known | grown
    out = np.concatenate([np.clip(colour + 0.5, 0, 255), pixels[..., 3:4]], axis=2).astype(np.uint8)
    return Image.fromarray(out, "RGBA")


def tex3ds_page(tex3ds: str, canvas: Image.Image, fmt: str, out: Path, scratch: Path, preview: bool) -> bytes:
    """The page in the GPU's layout, without the compression header tex3ds puts in front even when it does not
    compress. With `preview`, also returns the decoded page as RGBA bytes (straight colour)."""
    png = scratch / "page.png"
    canvas.save(png, format="PNG", compress_level=1)
    command = [tex3ds, "-f", fmt, "-r", "-z", "none", "-o", str(out)]
    if fmt != "rgba8":
        command += ["-q", ETC1_QUALITY]
    if preview:
        command += ["-p", str(scratch / "preview.png")]
    subprocess.run(command + [str(png)], check=True, capture_output=True)
    data = out.read_bytes()
    bits = {"rgba8": 32, "etc1": 4, "etc1a4": 8}[fmt]
    expected = canvas.size[0] * canvas.size[1] * bits // 8
    if len(data) != expected + 4 or data[0] != 0 or int.from_bytes(data[1:4], "little") != expected & 0xFFFFFF:
        raise RuntimeError(f"unexpected tex3ds output for a {fmt} page ({len(data)} bytes)")
    out.write_bytes(data[4:])
    if not preview:
        return b""
    with Image.open(scratch / "preview.png") as decoded:
        return decoded.convert("RGBA").tobytes()


def build_lz4(folder: Path) -> Path:
    """The LZ4 that the game itself is built with, as a library for this machine. The computer's own could be another
    version and pack differently."""
    library = folder / "liblz4-baker.so"
    subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-o", str(library), str(LZ4_SOURCE / "lz4.c"),
                    str(LZ4_SOURCE / "lz4hc.c")], check=True)
    return library


def pack_page(library: ctypes.CDLL, pixels: bytes) -> bytes | None:
    """The page as the console unpacks it, or None if it is to stay plain."""
    out = ctypes.create_string_buffer(library.LZ4_compressBound(BLOCK))
    back = ctypes.create_string_buffer(BLOCK)
    packed = b""
    for at in range(0, len(pixels), BLOCK):
        block = pixels[at:at + BLOCK]
        size = library.LZ4_compress_HC(block, out, len(block), len(out), LZ4_LEVEL)
        if size <= 0:
            raise RuntimeError("LZ4 could not pack a page")
        if size > MAX_PACKED_BLOCK:
            return None
        if library.LZ4_decompress_safe(out, back, size, len(block)) != len(block) or back.raw[:len(block)] != block:
            raise RuntimeError("a packed page does not unpack to what it was")
        packed += struct.pack("<I", size) + out.raw[:size]
    return packed if len(packed) <= len(pixels) * 7 // 8 else None


def page_psnr(original: Image.Image, decoded: bytes, opaque: bool) -> float:
    """How close a compressed page comes to the premultiplied original, in dB over the pixels either shows."""
    want = np.asarray(original, dtype=np.float32)
    got = np.frombuffer(decoded, dtype=np.uint8).reshape(want.shape).astype(np.float32)
    if opaque:
        got[..., 3] = 255.0
    got[..., :3] *= got[..., 3:4] / 255.0
    seen = np.maximum(want[..., 3], got[..., 3]) > 0
    if not seen.any():
        return 99.0
    mse = float(((got - want)[seen] ** 2).mean())
    return 99.0 if mse == 0 else round(10 * float(np.log10(255.0 ** 2 / mse)), 1)


def bake_group(job: tuple) -> dict:
    """One group of pictures: scale, pack, write each page as tiled pixels. Runs in a worker process."""
    graphics, group, files, scale, pages_dir, tex3ds, compress, lz4 = job
    library = ctypes.CDLL(lz4)
    graphics = Path(graphics)
    pictures = [scale_picture(graphics / name, scale) for name in files]
    order = sorted((i for i, p in enumerate(pictures) if p["pixels"] is not None),
                   key=lambda i: (-pictures[i]["trim"][3], -pictures[i]["trim"][2], files[i]))
    sizes = [(pictures[i]["trim"][2] + 2 * MARGIN, pictures[i]["trim"][3] + 2 * MARGIN) for i in order]
    places, dims = pack_pages(sizes) if sizes else ([], [])
    canvases = [Image.new("RGBA", size, (0, 0, 0, 0)) for size in dims]
    placed = {}
    for index, (page, x, y) in zip(order, places):
        pixels = pictures[index]["pixels"]
        width, height = pixels.size
        canvas = canvases[page]
        left, top = x + MARGIN, y + MARGIN
        canvas.paste(pixels, (left, top))
        canvas.paste(pixels.crop((0, 0, width, 1)), (left, top - 1))
        canvas.paste(pixels.crop((0, height - 1, width, height)), (left, top + height))
        column = canvas.crop((left, top - 1, left + 1, top + height + 1))
        canvas.paste(column, (left - 1, top - 1))
        column = canvas.crop((left + width - 1, top - 1, left + width, top + height + 1))
        canvas.paste(column, (left + width, top - 1))
        placed[index] = (page, left, top)
    tag = hashlib.sha1(group.encode("utf-8")).hexdigest()[:16]
    page_files = []
    with tempfile.TemporaryDirectory() as scratch:
        for number, canvas in enumerate(canvases):
            out = Path(pages_dir) / f"{tag}_{number}.bin"
            try:
                if compress:
                    opaque = canvas.getchannel("A").getextrema() == (255, 255)
                    fmt, code = ("etc1", FORMAT_ETC1) if opaque else ("etc1a4", FORMAT_ETC1A4)
                    decoded = tex3ds_page(tex3ds, straight_colour(canvas), fmt, out, Path(scratch), True)
                    psnr = page_psnr(canvas, decoded, opaque)
                    if psnr < MIN_ETC_DB:
                        tex3ds_page(tex3ds, canvas, "rgba8", out, Path(scratch), False)
                        code, psnr = FORMAT_RGBA8, -psnr  # negative: tried, kept at full quality
                else:
                    tex3ds_page(tex3ds, canvas, "rgba8", out, Path(scratch), False)
                    code, psnr = FORMAT_RGBA8, None
            except RuntimeError as error:
                raise RuntimeError(f"{group} page {number}: {error}") from None
            size = out.stat().st_size
            packed = pack_page(library, out.read_bytes())
            if packed is not None:
                out.write_bytes(packed)
                code |= PAGE_PACKED
            page_files.append((str(out), canvas.size[0], canvas.size[1], code, psnr, size))
    entries = []
    frames: dict[Path, dict] = {}
    for index, name in enumerate(files):
        picture = pictures[index]
        page, x, y = placed.get(index, (None, 0, 0))
        # A picture's frames are in the texture.json beside it; a folder of numbered pictures is one name in the one above.
        path = graphics / name
        for folder in (path.parent, path.parent.parent):
            if folder not in frames:
                frames[folder] = frames_of(folder)
        cut = frames[path.parent].get(path.name, []) + frames[path.parent.parent].get(f"{path.parent.name}.png", [])
        entries.append({"name": name, "logical": picture["logical"], "border": picture["border"],
                        "full": picture["full"], "trim": picture["trim"], "page": page, "at": (x, y),
                        "outlines": outlines_of(picture, cut)})
    return {"group": group, "entries": entries, "pages": page_files,
            "logical_pixels": sum(p["logical"][0] * p["logical"][1] for p in pictures),
            "trimmed_pixels": sum(p["trim"][2] * p["trim"][3] for p in pictures)}


def find_groups(graphics: Path, only: set[str] | None) -> tuple[dict[str, list[str]], list[str]]:
    """Pictures to bake by group, and the pictures that are only listed."""
    groups: dict[str, list[str]] = {}
    listed: list[str] = []
    for path in sorted(graphics.rglob("*.png")):
        relative = path.relative_to(graphics)
        if only is not None and relative.parts[0] not in only:
            listed.append(relative.as_posix())
            continue
        folder = path.parent
        group = folder
        while folder != graphics:
            if (folder / "texture.json").is_file():
                group = folder
                break
            folder = folder.parent
        groups.setdefault(group.relative_to(graphics).as_posix(), []).append(relative.as_posix())
    return groups, listed


def write_manifest(path: Path, packs: list[str], pages: list[tuple], entries: list[tuple],
                   outlines: dict[int, list[tuple]]) -> None:
    """Little-endian.
    header   "YBM3", u32 entries, u32 packs, u32 pages, u32 outlines, u32 bytes of names
    packs    u32 offset of the pack's file name (zero-terminated) in the names
    pages    u16 pack, u16 width, u16 height, u16 format (low byte 0: RGBA8 premultiplied, 1: ETC1, 2: ETC1A4,
             both with the colour itself; flags 0x100: read at first draw, 0x200: packed),
             u32 offset in the pack, u32 bytes there, u32 bytes of pixels
    entries  sorted by hash: u64 FNV-1a of the picture's path, u16 logical w h, u16 scaled w h (before trimming),
             u16 trim x y w h (scaled pixels), u16 x y in the page, u32 page (0xFFFFFFFF: nothing to draw),
             u16 alpha border x y w h (logical pixels). A picture that is only listed has scaled size 0 0.
    outlines sorted by entry, y, x; up to 4 for the same part, all to be drawn: u16 entry, u16 x y w h of the part
             (logical pixels), u8 corners, u8 0,
             8 times u8 x, u8 y: the corners, in 255ths of what is stored of that part
    names    the pack file names
    """
    names = b""
    offsets = []
    for pack in packs:
        offsets.append(len(names))
        names += pack.encode("utf-8") + b"\0"
    if len(entries) > 0xFFFF:
        sys.exit("bake_skin.py: more pictures than an outline can name")
    blob = struct.pack("<4sIIIII", b"YBM3", len(entries), len(packs), len(pages),
                       sum(len(found) for found in outlines.values()), len(names))
    blob += b"".join(struct.pack("<I", offset) for offset in offsets)
    blob += b"".join(struct.pack("<HHHHIII", *page) for page in pages)
    seen = set()
    shapes = b""
    for number, entry in enumerate(sorted(entries)):
        if entry[0] in seen:
            sys.exit(f"bake_skin.py: two pictures share the path hash {entry[0]:016x}")
        seen.add(entry[0])
        blob += struct.pack("<Q4H4H2HI4H", *entry)
        for x, y, w, h, corners in outlines.get(entry[0], ()):
            shapes += struct.pack("<5HBB16s", number, x, y, w, h, len(corners) // 2, 0, corners)
    path.write_bytes(blob + shapes + names)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--skin", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--only", default="", help="comma-separated top-level folders of Graphics; default: all")
    parser.add_argument("--scale", type=float, default=400 / 1280)
    parser.add_argument("--tex3ds", default="/opt/devkitpro/tools/bin/tex3ds")
    parser.add_argument("--jobs", type=int, default=None)
    parser.add_argument("--lazy", type=Path, default=Path(__file__).with_name("lazy_groups.txt"),
                        help="file of group patterns whose pages are read at their first draw")
    parser.add_argument("--compressed", type=Path, default=Path(__file__).with_name("compressed_groups.txt"),
                        help="file of group patterns whose pages are stored as ETC1 / ETC1A4")
    args = parser.parse_args()

    def patterns(path: Path) -> list[str]:
        return [line.strip() for line in path.read_text().splitlines()
                if line.strip() and not line.startswith("#")] if path.is_file() else []

    lazy_patterns = patterns(args.lazy)
    compressed_patterns = patterns(args.compressed)

    graphics = args.skin / "Graphics"
    if not graphics.is_dir():
        sys.exit(f"bake_skin.py: no Graphics folder in {args.skin}")
    only = {name for name in args.only.split(",") if name} or None
    groups, listed = find_groups(graphics, only)
    if not groups:
        sys.exit("bake_skin.py: nothing to bake")
    shutil.rmtree(args.out, ignore_errors=True)
    pages_dir = args.out / "pages"
    baked_dir = args.out / "Baked"
    pages_dir.mkdir(parents=True)
    baked_dir.mkdir()

    lz4 = build_lz4(pages_dir)
    jobs = [(str(graphics), group, files, args.scale, str(pages_dir), args.tex3ds,
             any(fnmatch.fnmatchcase(group, pattern) for pattern in compressed_patterns), str(lz4))
            for group, files in groups.items()]
    print(f"bake_skin.py: {sum(len(f) for f in groups.values())} pictures in {len(jobs)} groups", flush=True)
    with ProcessPoolExecutor(max_workers=args.jobs) as pool:
        results = list(pool.map(bake_group, jobs, chunksize=1))

    prefix = f"Skins/{args.skin.name}/Graphics/"
    packs: list[str] = []
    pack_sizes: dict[str, int] = {}
    unpacked = 0  # bytes of all pages in the GPU's memory
    pages: list[tuple] = []
    entries: list[tuple] = []
    outlines: dict[int, list[tuple]] = {}  # by the hash of the picture's path
    report = []
    kept_full: list[tuple] = []  # compressed pages that fell below MIN_ETC_DB
    open_pack = None
    open_name = None
    for result in results:
        top = result["group"].split("/")[0]
        pack_name = f"{top}.pak"
        if pack_name != open_name:
            if open_pack:
                open_pack.close()
            packs.append(pack_name)
            pack_sizes[pack_name] = 0
            open_pack = open(baked_dir / pack_name, "wb")
            open_name = pack_name
        first_page = len(pages)
        pixels = stored = 0
        lazy = any(fnmatch.fnmatchcase(result["group"], pattern) for pattern in lazy_patterns)
        psnrs = []
        for file, width, height, code, psnr, size in result["pages"]:
            data = Path(file).read_bytes()
            pages.append((len(packs) - 1, width, height, code | (PAGE_LAZY if lazy else 0),
                          pack_sizes[pack_name], len(data), size))
            if psnr is not None and psnr >= 0:
                psnrs.append(psnr)
            elif psnr is not None:
                kept_full.append((result["group"], width, height, -psnr))
            open_pack.write(data)
            pack_sizes[pack_name] += len(data)
            stored += len(data)
            pixels += size
        unpacked += pixels
        for entry in result["entries"]:
            page = NO_PAGE if entry["page"] is None else first_page + entry["page"]
            entries.append((fnv1a64(prefix + entry["name"]), *entry["logical"], *entry["full"], *entry["trim"],
                            *entry["at"], page, *entry["border"]))
            if entry["outlines"]:
                outlines[entries[-1][0]] = entry["outlines"]
        report.append((result["group"], len(result["entries"]), len(result["pages"]), result["logical_pixels"] * 4,
                       result["trimmed_pixels"] * 4, pixels, stored, min(psnrs) if psnrs else None))
    if open_pack:
        open_pack.close()
    for name in listed:
        with Image.open(graphics / name) as picture:  # the header is enough for the size
            width, height = picture.size
        entries.append((fnv1a64(prefix + name), width, height, 0, 0, 0, 0, 0, 0, 0, 0, NO_PAGE, 0, 0, width, height))
    shutil.rmtree(pages_dir)
    write_manifest(baked_dir / "manifest.bin", packs, pages, entries, outlines)

    lines = [f"baker {BAKER_VERSION}, scale {args.scale:.4f}, {len(entries) - len(listed)} pictures baked, "
             f"{len(listed)} listed only, {sum(len(found) for found in outlines.values())} outlines, {len(pages)} pages, "
             f"{len(packs)} packs, "
             f"{unpacked / 1e6:.1f} MB of pages, {sum(pack_sizes.values()) / 1e6:.1f} MB as stored, "
             f"{sum(1 for p in pages if not p[3] & PAGE_PACKED)} of them plain, "
             f"{sum(1 for p in pages if p[3] & 0xFF)} compressed, {len(kept_full)} kept at full quality (under "
             f"{MIN_ETC_DB:.0f} dB)",
             f"{'group':40s} {'files':>5s} {'pages':>5s} {'source MB':>10s} {'trimmed MB':>10s} {'pages MB':>10s} "
             f"{'stored MB':>10s} "
             f"{'ETC dB':>6s}"]
    tops: dict[str, list[int]] = {}
    for group, files, page_count, logical, trimmed, pixels, stored, worst in report:
        lines.append(f"{group:40s} {files:5d} {page_count:5d} {logical / 1e6:10.1f} {trimmed / 1e6:10.2f} "
                     f"{pixels / 1e6:10.2f} {stored / 1e6:10.2f} {'' if worst is None else f'{worst:6.1f}'}")
        total = tops.setdefault(group.split("/")[0], [0] * 6)
        for slot, value in enumerate((files, page_count, logical, trimmed, pixels, stored)):
            total[slot] += value
    lines.append("")
    lines.append("compressed pages kept at full quality:")
    lines.extend(f"  {group} {width}x{height} {db:.1f} dB" for group, width, height, db in kept_full)
    lines.append("")
    lines.append("per pack:")
    for top, total in tops.items():
        lines.append(f"{top:40s} {total[0]:5d} {total[1]:5d} {total[2] / 1e6:10.1f} {total[3] / 1e6:10.2f} "
                     f"{total[4] / 1e6:10.2f} {total[5] / 1e6:10.2f}")
    (args.out / "report.txt").write_text("\n".join(lines) + "\n")
    print(lines[0], flush=True)
    for top, total in tops.items():
        print(f"  {top:20s} {total[0]:5d} pictures {total[1]:4d} pages {total[4] / 1e6:8.2f} MB, "
              f"{total[5] / 1e6:7.2f} stored", flush=True)


if __name__ == "__main__":
    main()
