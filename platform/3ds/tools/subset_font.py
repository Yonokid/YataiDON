#!/usr/bin/env python3
"""The game's built-in font with only the characters this console can ask it for; the whole one is 4.4 MB of the heap.

    subset_font.py <in.ttf> <out.ttf> <source file>...

The built-in font writes in two places: ASCII where a skin's font cannot be used at all (get_font_default), and
everything on the first-run screen when the game starts without a skin (FontManager::font_bytes). So the characters are
ASCII, Latin-1 and whatever else stands in the source files named, which are that screen's: the languages' own names.
The rest shows as '?', as any character does that a font lacks.

The glyphs' outlines and metrics are copied as they are, and so is the name table, which holds the font's licence
(Droid Sans Fallback, Apache 2.0). Hinting programs and tables stb_truetype does not read are left out."""
import struct
import sys
from pathlib import Path


def tables_of(font: bytes) -> dict[str, bytes]:
    records = [struct.unpack_from(">4sIII", font, 12 + 16 * i) for i in range(struct.unpack_from(">H", font, 4)[0])]
    return {tag.decode(): font[offset:offset + length] for tag, _, offset, length in records}


def characters_of(cmap: bytes) -> dict[int, int]:
    """Character -> glyph, from the full Unicode table (platform 3, encoding 10, format 12)."""
    for i in range(struct.unpack_from(">H", cmap, 2)[0]):
        platform, encoding, at = struct.unpack_from(">HHI", cmap, 4 + 8 * i)
        if (platform, encoding) == (3, 10) and struct.unpack_from(">H", cmap, at)[0] == 12:
            groups = [struct.unpack_from(">III", cmap, at + 16 + 12 * g)
                      for g in range(struct.unpack_from(">I", cmap, at + 12)[0])]
            return {code: glyph + code - first for first, last, glyph in groups for code in range(first, last + 1)}
    sys.exit("subset_font.py: the font has no format 12 character table")


def components(glyph: bytes) -> list[tuple[int, int]]:
    """Where a glyph made of others names them, and which: (offset in the glyph, glyph number)."""
    found = []
    if not glyph or struct.unpack_from(">h", glyph)[0] >= 0:
        return found
    at, more = 10, True
    while more:
        flags, number = struct.unpack_from(">HH", glyph, at)
        found.append((at + 2, number))
        at += 4 + (4 if flags & 0x0001 else 2)                                    # its place, in words or bytes
        at += 2 if flags & 0x0008 else 4 if flags & 0x0040 else 8 if flags & 0x0080 else 0  # its scale
        more = bool(flags & 0x0020)
    return found


def subset(font: bytes, wanted: set[int]) -> tuple[bytes, list[int]]:
    old = tables_of(font)
    characters = characters_of(old["cmap"])
    long_offsets = struct.unpack_from(">h", old["head"], 50)[0]
    glyph_count = struct.unpack_from(">H", old["maxp"], 4)[0]
    offsets = struct.unpack_from(f">{glyph_count + 1}{'I' if long_offsets else 'H'}", old["loca"])
    scale = 1 if long_offsets else 2
    metric_count = struct.unpack_from(">H", old["hhea"], 34)[0]

    def outline(glyph: int) -> bytes:
        return old["glyf"][offsets[glyph] * scale:offsets[glyph + 1] * scale]

    def metrics(glyph: int) -> bytes:
        advance = struct.unpack_from(">H", old["hmtx"], 4 * min(glyph, metric_count - 1))[0]
        bearing = 4 * glyph + 2 if glyph < metric_count else 4 * metric_count + 2 * (glyph - metric_count)
        return struct.pack(">H", advance) + old["hmtx"][bearing:bearing + 2]

    kept_characters = sorted(code for code in wanted if characters.get(code))
    kept = [0]  # the glyph of missing characters is always the first
    for code in kept_characters:
        if characters[code] not in kept:
            kept.append(characters[code])
    for glyph in kept:  # grows as it goes
        kept += [number for number in dict.fromkeys(n for _, n in components(outline(glyph))) if number not in kept]
    number_of = {glyph: i for i, glyph in enumerate(kept)}

    glyf, loca = bytearray(), [0]
    for glyph in kept:
        data = bytearray(outline(glyph))
        for at, number in components(data):
            struct.pack_into(">H", data, at, number_of[number])
        glyf += data + b"\0" * (-len(data) % 4)
        loca.append(len(glyf))
    groups = []
    for code in kept_characters:
        glyph = number_of[characters[code]]
        if groups and code == groups[-1][1] + 1 and glyph == groups[-1][2] + code - groups[-1][0]:
            groups[-1][1] = code
        else:
            groups.append([code, code, glyph])
    head, hhea, maxp = (bytearray(old[name]) for name in ("head", "hhea", "maxp"))
    struct.pack_into(">I", head, 8, 0)  # the whole file's checksum, below
    struct.pack_into(">h", head, 50, 1)
    struct.pack_into(">H", hhea, 34, len(kept))
    struct.pack_into(">H", maxp, 4, len(kept))
    new = {
        "cmap": struct.pack(">HHHHI", 0, 1, 3, 10, 12) +
                struct.pack(">HHIII", 12, 0, 16 + 12 * len(groups), 0, len(groups)) +
                b"".join(struct.pack(">III", *group) for group in groups),
        "glyf": bytes(glyf), "head": bytes(head), "hhea": bytes(hhea), "hmtx": b"".join(map(metrics, kept)),
        "loca": struct.pack(f">{len(loca)}I", *loca), "maxp": bytes(maxp), "name": old["name"],
    }

    def checksum(data: bytes) -> int:
        data += b"\0" * (-len(data) % 4)
        return sum(struct.unpack(f">{len(data) // 4}I", data)) & 0xFFFFFFFF

    power = len(new).bit_length() - 1
    out = bytearray(font[:4] + struct.pack(">HHHH", len(new), 16 << power, power, 16 * len(new) - (16 << power)))
    at = len(out) + 16 * len(new)
    body = b""
    for name, data in new.items():
        out += struct.pack(">4sIII", name.encode(), checksum(data), at + len(body), len(data))
        body += data + b"\0" * (-len(data) % 4)
    head_at = struct.unpack_from(">I", out, 12 + 16 * list(new).index("head") + 8)[0]
    out += body
    struct.pack_into(">I", out, head_at + 8, (0xB1B0AFBA - checksum(bytes(out))) & 0xFFFFFFFF)
    return bytes(out), kept_characters


def main() -> None:
    source, target, *texts = map(Path, sys.argv[1:])
    wanted = {*range(0x20, 0x7F), *range(0xA0, 0x100)}
    named = {ord(c) for text in texts for c in text.read_text(encoding="utf-8") if ord(c) > 0xFF}
    font, kept = subset(source.read_bytes(), wanted | named)
    target.write_bytes(font)
    lacks = "".join(map(chr, sorted(named - set(kept))))
    print(f"{target.name}: {len(kept)} characters, {len(font)} bytes" + (f"; the whole font lacks {lacks}, too" if lacks else ""))


if __name__ == "__main__":
    main()
