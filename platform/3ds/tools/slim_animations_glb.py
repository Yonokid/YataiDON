#!/usr/bin/env python3
"""Writes a slim copy of a glTF animation file for the 3DS: the whole JSON (bone names, clips) but, of the binary
data, only what the 3D character reads itself (chara_3d.cpp read_glb_metadata: the EXTRA node's translation tracks,
the face expressions). The poses come from the .c3anim file bake_animations writes; this keeps 12 MB off the heap.

    slim_animations_glb.py <in.glb> <out.glb>"""
import json
import struct
import sys


def main() -> None:
    data = open(sys.argv[1], "rb").read()
    json_len = struct.unpack("<I", data[12:16])[0]
    doc = json.loads(data[20:20 + json_len])
    bin_start = 20 + json_len + 8
    blob = data[bin_start:bin_start + struct.unpack("<I", data[20 + json_len:24 + json_len])[0]]

    extra = [i for i, n in enumerate(doc.get("nodes", [])) if n.get("name") == "EXTRA"]
    sizes = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4}
    old_accessors, old_views = doc["accessors"], doc["bufferViews"]
    accessors, views, new_blob = [], [], bytearray()

    def keep(index: int) -> int:
        """Copies accessor `index` and exactly its bytes; returns its new index."""
        acc = dict(old_accessors[index])
        view = old_views[acc["bufferView"]]
        width = sizes[acc["type"]] * 4
        stride = view.get("byteStride", width)
        start = view.get("byteOffset", 0) + acc.get("byteOffset", 0)
        chunk = blob[start:start + stride * (acc["count"] - 1) + width]
        while len(new_blob) % 4:
            new_blob.append(0)
        new_view = {"buffer": 0, "byteOffset": len(new_blob), "byteLength": len(chunk)}
        if "byteStride" in view:
            new_view["byteStride"] = stride
        new_blob.extend(chunk)
        views.append(new_view)
        acc["bufferView"] = len(views) - 1
        acc["byteOffset"] = 0
        accessors.append(acc)
        return len(accessors) - 1

    # Every clip stays, in order (the character matches them by index), with only its EXTRA translation channel.
    for anim in doc.get("animations", []):
        channels, samplers = [], []
        for ch in anim["channels"]:
            if ch["target"].get("node") in extra and ch["target"].get("path") == "translation":
                sampler = anim["samplers"][ch["sampler"]]
                samplers.append({"input": keep(sampler["input"]), "output": keep(sampler["output"]),
                                 "interpolation": sampler.get("interpolation", "LINEAR")})
                channels.append({"sampler": len(samplers) - 1, "target": ch["target"]})
        anim["channels"], anim["samplers"] = channels, samplers
    doc["accessors"], doc["bufferViews"] = accessors, views
    for key in ("meshes", "materials", "textures", "images", "samplers"):
        doc.pop(key, None)
    for node in doc.get("nodes", []):
        node.pop("mesh", None)
    for skin in doc.get("skins", []):
        skin.pop("inverseBindMatrices", None)
    while len(new_blob) % 4:
        new_blob.append(0)
    doc["buffers"] = [{"byteLength": len(new_blob)}]
    keep_count = len(accessors)

    text = json.dumps(doc, separators=(",", ":")).encode()
    text += b" " * (-len(text) % 4)
    total = 12 + 8 + len(text) + 8 + len(new_blob)
    with open(sys.argv[2], "wb") as out:
        out.write(struct.pack("<III", 0x46546C67, 2, total))
        out.write(struct.pack("<I", len(text)) + b"JSON" + text)
        out.write(struct.pack("<I", len(new_blob)) + b"BIN\x00" + bytes(new_blob))
    print(f"slim_animations_glb.py: {keep_count} accessors kept, {total / 1048576:.2f} MB (was {len(data) / 1048576:.1f})")


if __name__ == "__main__":
    main()
