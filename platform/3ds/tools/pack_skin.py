#!/usr/bin/env python3
"""Packs the baked skins into the zip that the game downloads on its first start.

    pack_skin.py --romfs <dir> --out <zip> [--revision <number>]

<dir> is what stage_content.py has staged for the console: its Skins folder becomes one RomFS image, which the game
mounts from the SD card as it is. 12,000 single files would take the card many minutes to create.

In the zip, all at its root:
    skin.json          format, revision, size and SHA-256 of the image, the skins in it with their commits
    image.000, .001... the image in parts of PART bytes, each compressed by itself, so that a download that was
                       interrupted goes on with the part it was at
    README.txt         for whoever finds the file
It is an ordinary zip without zip64, and nothing but this order is asked of it: skin.json first, the parts by number.

format changes when the game can no longer read an older package, revision with each package that is published:
../publish-skin.sh counts it up. Without --revision it is the one in ../skin-package.json. At the end the zip is read back: the image has to hold every
file of <dir>/Skins, byte by byte. Only the two whose names start with a dot stay out (mkromfs3ds leaves them): one says
that a skin's zip is unpacked, and the game does without it where there is no zip; the commits are in skin.json."""
import argparse
import hashlib
import json
import struct
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

PART = 8 * 1024 * 1024
PACKAGE = Path(__file__).resolve().parents[1] / "skin-package.json"
README = """YataiDON for New Nintendo 3DS: the skins {names}

This file is downloaded by the game itself. Nothing needs to be unpacked.
Without Wi-Fi: put the zip on the SD card as /3ds/YataiDON/skin.zip and start the game.

It is made from the PC skins for the 3DS's screens (pictures, sounds and scripts converted) and works nowhere else.
Made by platform/3ds/tools/pack_skin.py. Format {format}, revision {revision}.
"""


def image_files(image: bytes) -> dict[str, bytes]:
    """Every file in a RomFS image (level 3, as libctru mounts it), by its path."""
    header = struct.unpack_from("<10I", image)
    directories, files, data = header[3], header[7], header[9]
    found = {}

    def name(at: int, length: int) -> str:
        return image[at:at + length].decode("utf-16-le")

    def walk(directory: int, path: str) -> None:
        _, _, child, first, _, length = struct.unpack_from("<6I", image, directories + directory)
        here = path + name(directories + directory + 24, length) + ("/" if length else "")
        while first != 0xFFFFFFFF:
            _, sibling, start, size, _, length = struct.unpack_from("<IIQQII", image, files + first)
            found[here + name(files + first + 32, length)] = image[data + start:data + start + size]
            first = sibling
        while child != 0xFFFFFFFF:
            walk(child, here)
            child = struct.unpack_from("<I", image, directories + child + 4)[0]

    walk(0, "")
    return found


def make_image(skins: Path) -> bytes:
    with tempfile.TemporaryDirectory() as scratch:
        root = Path(scratch) / "root"
        root.mkdir()
        (root / "Skins").symlink_to(skins.resolve())
        target = Path(scratch) / "skin.romfs"
        subprocess.run(["mkromfs3ds", str(root), str(target)], check=True, stdout=subprocess.DEVNULL)
        return target.read_bytes()


def check(path: Path, skins: Path) -> None:
    with zipfile.ZipFile(path) as package:
        names = package.namelist()
        about = json.loads(package.read("skin.json"))
        parts = [name for name in names if name.startswith("image.")]
        if names[0] != "skin.json" or parts != [f"image.{i:03}" for i in range(len(parts))]:
            sys.exit("pack_skin.py: the order in the zip is wrong")
        image = b"".join(package.read(part) for part in parts)
    if len(image) != about["image_size"] or hashlib.sha256(image).hexdigest() != about["image_sha256"]:
        sys.exit("pack_skin.py: the image in the zip is not what skin.json says")
    inside = image_files(image)
    outside = {f"Skins/{file.relative_to(skins).as_posix()}": file for file in skins.rglob("*")
               if file.is_file() and not file.name.startswith(".")}
    if inside.keys() != outside.keys():
        sys.exit(f"pack_skin.py: {len(inside.keys() ^ outside.keys())} files are missing or too many in the image")
    for name, file in outside.items():
        if inside[name] != file.read_bytes():
            sys.exit(f"pack_skin.py: {name} differs in the image")
    print(f"pack_skin.py: {len(inside)} files checked")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--romfs", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--revision", type=int)
    args = parser.parse_args()

    package = json.loads(PACKAGE.read_text())
    if args.revision is not None:
        package["revision"] = args.revision
    skins = args.romfs / "Skins"
    # "PyTaikoGreen 0be94c3a, baked ..." by stage_content.py
    commits = dict((file.parent.name, file.read_text().split(",")[0].split()[-1])
                   for file in sorted(skins.glob("*/.skin-revision")))
    if not commits:
        sys.exit(f"pack_skin.py: no skins in {skins}")
    image = make_image(skins)
    about = {
        "format": package["format"],
        "revision": package["revision"],
        "image_size": len(image),
        "part_size": PART,
        "image_sha256": hashlib.sha256(image).hexdigest(),
        "skins": commits,
    }
    readme = README.format(names=" and ".join(commits), **package)
    pieces = [image[at:at + PART] for at in range(0, len(image), PART)]
    entries = [("skin.json", (json.dumps(about, indent=2) + "\n").encode())]
    entries += [(f"image.{i:03}", piece) for i, piece in enumerate(pieces)]
    entries.append(("README.txt", readme.encode()))

    args.out.parent.mkdir(parents=True, exist_ok=True)
    unfinished = args.out.with_suffix(".tmp")
    with zipfile.ZipFile(unfinished, "w", allowZip64=False) as out:
        for name, content in entries:
            info = zipfile.ZipInfo(name, (2027, 1, 1, 0, 0, 0))  # the same content gives the same file
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            out.writestr(info, content, compresslevel=9)
    check(unfinished, skins)
    unfinished.replace(args.out)
    print(f"{args.out}\n  {args.out.stat().st_size} bytes   image {len(image)} bytes in {len(pieces)} parts\n"
          f"  sha256 {hashlib.sha256(args.out.read_bytes()).hexdigest()}")


if __name__ == "__main__":
    main()
