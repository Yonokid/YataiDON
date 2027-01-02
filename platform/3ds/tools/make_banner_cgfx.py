#!/usr/bin/env python3
"""glTF -> Home Menu banner CGFX through pycgfx (left unmodified), with what a real console needs set right.

    make_banner_cgfx.py <pycgfx folder> <in.gltf> <out.cgfx>

- Picture data starts on a multiple of 128 bytes. pycgfx aligns it to 16, and the Home Menu of a New 3DS froze on
  banners whose texture was at another remainder (skyfloogle/pycgfx issue 2).
- The IMAG block's size counts its own 8-byte header, as in the flat banner that works.
- No name longer than 64 characters (pycgfx names an unnamed picture after its whole data: address).
- Half ambient light, so the logo does not go black when it is edge-on.
- No highlight: pycgfx adds a white one that washes the picture out under the Home Menu's light. Without it, as in
  banners others run on real consoles, the third combiner stage only passes the lit picture on.
"""
import os
import sys

ALIGN = 128
LONGEST_NAME = 64


def main() -> None:
    folder, source, target = sys.argv[1:4]
    sys.path.insert(0, os.path.abspath(folder))
    import gltflib
    import main as pycgfx
    from cgfx.mtob import FragmentLightingFlags
    from cgfx.shared import ColorFloat, StringTable, Vector3

    def padded(data):
        return data.encode() + b"\0" if isinstance(data, str) else data + b"\0" * (-len(data) % ALIGN)

    StringTable.correct = staticmethod(padded)

    gltf = gltflib.GLTF.load(source, load_file_resources=True)
    cgfx = pycgfx.convert_gltf(gltf)
    model = cgfx.data.models["COMMON"]
    for name in model.materials:
        material = model.materials[name]
        material.material_color.ambient = ColorFloat(0.5, 0.5, 0.5, 1)
        material.material_color.constant[0] = ColorFloat(0, 0, 0, 1)
        stage = material.fragment_shader.texture_combiners[2]
        stage.src_rgb = 0xFFF  # the stage before, three times
        stage.combine_rgb = 0  # replace
        material.fragment_shader.fragment_lighting.flags = FragmentLightingFlags(0)
        material.fragment_shader.fragment_lighting_table.distribution_0_sampler = None

    low, high = (getattr(gltf.model.accessors[gltf.model.meshes[0].primitives[0].attributes.POSITION], k)
                 for k in ("min", "max"))
    for shape in model.shapes.data.contents:
        shape.oriented_bounding_box.center_pos = Vector3(*((a + b) / 2 for a, b in zip(low, high)))
        shape.oriented_bounding_box.bb_size = Vector3(*(b - a for a, b in zip(low, high)))

    # pycgfx's write(), with the alignment and the IMAG size put right.
    strings, pictures = StringTable(), StringTable()
    offset = cgfx.prepare(0, strings, pictures)
    longest = max(strings.table, key=len)
    if len(longest) > LONGEST_NAME + 1:
        # The paths into materials are longer by nature; anything else is a name taken from the glTF.
        named = [s for s in strings.table if len(s) > LONGEST_NAME + 1 and not s.startswith(b'Materials["')]
        if named:
            raise SystemExit(f"make_banner_cgfx.py: a name of {len(named[0]) - 1} characters: {named[0][:40]!r}...")
    strings.offset = offset
    strings.padding = -(offset + strings.total + 8) % ALIGN
    strings.total += strings.padding
    offset += strings.total
    cgfx.data.section_size = offset - cgfx.data.offset
    cgfx.header.nr_blocks = 2
    pictures.offset = offset + 8
    pictures.padding = 0
    cgfx.header.file_size = pictures.offset + pictures.total
    data = cgfx.write(strings, pictures) + strings.write()
    data += b"IMAG" + (pictures.total + 8).to_bytes(4, "little") + pictures.write()
    if len(data) != cgfx.header.file_size:
        raise SystemExit("make_banner_cgfx.py: the file's size is not what its header says")
    if len(data) > 0x80000:
        raise SystemExit(f"make_banner_cgfx.py: {len(data)} bytes, more than the Home Menu's 0x80000")
    with open(target, "wb") as out:
        out.write(data)
    print(f"make_banner_cgfx.py: {len(data)} bytes -> {target}")


if __name__ == "__main__":
    main()
