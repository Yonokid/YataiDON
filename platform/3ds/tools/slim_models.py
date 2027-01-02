#!/usr/bin/env python3
"""The 3D character's models and pictures at the 3DS's size.

    slim_models.py <skin's Models folder> <out folder>

Models (cos, head, body) stay glTF binaries, so the engine reads them as it reads the skin's: the same meshes, in the
same order, with the same names, but
- normals, weights, joints and outline colours as bytes, texture coordinates as 16-bit fractions where they lie in 0..1;
- textures at most TEXTURE_MAX pixels a side (the character is about 100 pixels tall on this screen, drawn at 200).
  The small ones the engine recolours by hue keep their size: their cells are a few pixels wide;
- joints the animations do not know stand last. Three costumes have some in the middle, and the engine then gave them a
  copy of all poses (12 MB of heap) in place of the animations' own.
Pictures (icons, accessories, face sheets) are scaled down likewise; all of them are drawn to a given size, whatever
their own is."""
import io
import json
import struct
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

import numpy as np
from PIL import Image

TEXTURE_MAX = 128
ICON = 64          # costume icons, from 96
ACCESSORY = 64     # wide, from 256; two frames, one above the other
FACE = 64          # a face sheet's width, from 128; 12 square frames, one above the other
KINDS = {5120: "i1", 5121: "u1", 5122: "<i2", 5123: "<u2", 5125: "<u4", 5126: "<f4"}
WIDTHS = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT4": 16}


def shrunk(image: Image.Image, width: int, height: int) -> Image.Image:
    """Scaled with the colour weighted by its alpha, so that transparent pixels lend none of theirs."""
    if image.size == (width, height):
        return image
    return image.convert("RGBa").resize((width, height), Image.Resampling.LANCZOS).convert("RGBA")


def with_rim_line(image: Image.Image) -> Image.Image:
    """The drum's front: a disc of flat colours on black. Its edge shows a sliver of the black as a thin line, less than
    a pixel wide on this screen, where it came out as dashes. The black grows by three pixels, which makes a pixel."""
    pixels = np.asarray(image).copy()
    lit = pixels[..., :3].max(axis=2) > 40
    for _ in range(3):
        padded = np.pad(lit, 1, mode="edge")
        lit = padded[1:-1, 1:-1] & padded[:-2, 1:-1] & padded[2:, 1:-1] & padded[1:-1, :-2] & padded[1:-1, 2:]
    pixels[~lit, :3] = 0
    return Image.fromarray(pixels)


def png(image: Image.Image) -> bytes:
    out = io.BytesIO()
    image.save(out, "PNG", optimize=True)
    return out.getvalue()


def animated_joints(path: Path) -> list[str]:
    """The names of the joints an animation file poses, in its order."""
    with path.open("rb") as file:
        json_len = struct.unpack("<12xI4x", file.read(20))[0]
        doc = json.loads(file.read(json_len))
    return [doc["nodes"][joint].get("name") for joint in doc["skins"][0]["joints"]]


def extras_last(doc: dict, read, animated: list[str]) -> list[int] | None:
    """The order of the model's joints that has those the animations do not know at the end, where that is all it takes
    to give the others the animations' order; None if nothing is to be done. An extra joint that moves something (a
    vertex with weight on it, a mesh below it) must stay posed, so a model with one is left as it is."""
    if len(doc.get("skins", [])) != 1:
        return None
    nodes, joints = doc["nodes"], doc["skins"][0]["joints"]
    names = [nodes[joint].get("name") for joint in joints]
    extras = [i for i, name in enumerate(names) if name not in animated]
    if not extras or [name for name in names if name in animated] != animated or names[:len(animated)] == animated:
        return None
    if any("mesh" in nodes[child] for i in extras for child in nodes[joints[i]].get("children", [])):
        return None
    for mesh in doc["meshes"]:
        for primitive in mesh["primitives"]:
            attributes = primitive["attributes"]
            if "JOINTS_0" in attributes:
                used = np.isin(read(doc["accessors"][attributes["JOINTS_0"]]), extras)
                if (read(doc["accessors"][attributes["WEIGHTS_0"]])[used] != 0).any():
                    return None
    return [i for i in range(len(names)) if i not in extras] + extras


def slim_model(source: Path, target: Path, animated: list[str]) -> tuple[int, int]:
    data = source.read_bytes()
    json_len = struct.unpack("<I", data[12:16])[0]
    doc = json.loads(data[20:20 + json_len])
    blob = data[20 + json_len + 8:]
    accessors, views = doc["accessors"], doc["bufferViews"]
    new_blob, new_views = bytearray(), []

    def put(chunk: bytes, **extra) -> int:
        while len(new_blob) % 4:
            new_blob.append(0)
        new_views.append({"buffer": 0, "byteOffset": len(new_blob), "byteLength": len(chunk), **extra})
        new_blob.extend(chunk)
        return len(new_views) - 1

    def read(accessor: dict) -> np.ndarray:
        view, width, kind = views[accessor["bufferView"]], WIDTHS[accessor["type"]], np.dtype(KINDS[accessor["componentType"]])
        start = view.get("byteOffset", 0) + accessor.get("byteOffset", 0)
        stride = view.get("byteStride", width * kind.itemsize)
        rows = np.lib.stride_tricks.as_strided(
            np.frombuffer(blob, np.uint8, offset=start), (accessor["count"], width * kind.itemsize), (stride, 1))
        return np.ascontiguousarray(rows).view(kind).reshape(-1, width)

    # What each accessor holds, by who asks for it.
    role = {}
    for mesh in doc.get("meshes", []):
        for primitive in mesh["primitives"]:
            for name, index in primitive["attributes"].items():
                role[index] = name
    order = extras_last(doc, read, animated)
    if order:
        skin = doc["skins"][0]
        skin["joints"] = [skin["joints"][i] for i in order]
        role[skin["inverseBindMatrices"]] = "inverseBindMatrices"
        print(f"{source.parent.name}/{source.name}: {len(order) - len(animated)} joints moved to the end")
    written = {}
    for index, accessor in enumerate(accessors):
        values, name = read(accessor), role.get(index, "")
        if order and name == "inverseBindMatrices":
            values = values[order]
        elif order and name == "JOINTS_0":
            values = np.argsort(order).astype(values.dtype)[values]
        normalized = accessor.pop("normalized", False)
        if values.dtype == np.dtype("<f4") and name == "NORMAL":
            length = np.maximum(np.linalg.norm(values, axis=1, keepdims=True), 1e-9)
            out = np.zeros((len(values), 4), np.int8)  # three used: elements start on multiples of four
            out[:, :3] = np.round(values / length * 127)
            accessor.update(componentType=5120)
            normalized, stride = True, 4
        elif values.dtype == np.dtype("<f4") and name in ("WEIGHTS_0", "COLOR_0") and accessor["type"] == "VEC4":
            out = np.round(np.clip(values, 0, 1) * 255).astype(np.int32)
            if name == "WEIGHTS_0":  # still one in sum, or a vertex shrinks towards the origin
                total = values.sum(axis=1)
                out[np.arange(len(out)), out.argmax(axis=1)] += np.where(np.abs(total - 1) < 0.02, 255 - out.sum(axis=1), 0)
            out = out.astype(np.uint8)
            accessor.update(componentType=5121)
            normalized, stride = True, 4
        elif name == "JOINTS_0" and values.max(initial=0) < 256:
            out, stride = values.astype(np.uint8), 4
            accessor.update(componentType=5121)
        elif values.dtype == np.dtype("<f4") and name.startswith("TEXCOORD") and values.min() >= 0 and values.max() <= 1:
            out, stride = np.round(values * 65535).astype("<u2"), 4
            accessor.update(componentType=5123)
            normalized = True
        else:
            out, stride = values, 0
        if normalized:
            accessor["normalized"] = True
        if name != "POSITION":
            accessor.pop("min", None), accessor.pop("max", None)
        chunk = out.tobytes()
        key = (chunk, stride)
        if key not in written:
            written[key] = put(chunk, **({"byteStride": stride} if stride else {}))
        accessor["bufferView"], accessor["byteOffset"] = written[key], 0

    for image in doc.get("images", []):
        view = views[image["bufferView"]]
        start = view.get("byteOffset", 0)
        picture = Image.open(io.BytesIO(blob[start:start + view["byteLength"]])).convert("RGBA")
        largest = max(picture.size)
        if largest > TEXTURE_MAX:
            picture = shrunk(picture, max(1, picture.width * TEXTURE_MAX // largest),
                             max(1, picture.height * TEXTURE_MAX // largest))
        if "FACEHIP" in image.get("name", ""):
            picture = with_rim_line(picture)
        image["bufferView"], image["mimeType"] = put(png(picture)), "image/png"
    doc["bufferViews"] = new_views
    while len(new_blob) % 4:
        new_blob.append(0)
    doc["buffers"] = [{"byteLength": len(new_blob)}]
    for key in ("extensionsUsed", "extensionsRequired"):
        doc[key] = sorted({*doc.get(key, []), "KHR_mesh_quantization"})
    text = json.dumps(doc, separators=(",", ":")).encode()
    text += b" " * (-len(text) % 4)
    target.write_bytes(struct.pack("<4sII", b"glTF", 2, 28 + len(text) + len(new_blob)) +
                       struct.pack("<I4s", len(text), b"JSON") + text +
                       struct.pack("<I4s", len(new_blob), b"BIN\0") + new_blob)
    return len(data), target.stat().st_size


def slim_picture(source: Path, target: Path, width: int) -> tuple[int, int]:
    picture = Image.open(source).convert("RGBA")
    if picture.width > width:
        picture = shrunk(picture, width, picture.height * width // picture.width)
    target.write_bytes(png(picture))
    return source.stat().st_size, target.stat().st_size


def one(job: tuple) -> tuple[int, int]:
    source, target, width, animated = job
    return slim_picture(source, target, width) if width else slim_model(source, target, animated)


def main() -> None:
    source, target = Path(sys.argv[1]), Path(sys.argv[2])
    folders = {"cos": 0, "head": 0, "body": 0, "costume_icon": ICON, "costume_head_icon": ICON,
               "costume_body_icon": ICON, "acce": ACCESSORY, "face": FACE, "paint": FACE}
    animated = animated_joints(source / "animations.glb")
    jobs = []
    for folder, width in folders.items():
        (target / folder).mkdir(parents=True, exist_ok=True)
        jobs += [(path, target / folder / path.name, width, animated)
                 for path in sorted((source / folder).glob("*.png" if width else "*.glb"))]
    with ProcessPoolExecutor() as pool:
        sizes = list(pool.map(one, jobs, chunksize=4))
    print(f"{len(jobs)} models and pictures: {sum(a for a, _ in sizes) >> 20} MB to {sum(b for _, b in sizes) >> 20} MB")


if __name__ == "__main__":
    main()
