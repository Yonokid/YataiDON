#!/usr/bin/env python3
"""Turns the logo into a 3D one: a glTF for pycgfx, which makes the Home Menu's CGFX of it.

    make_banner_model.py <logo.png> <out.gltf> [--thickness 1.6]

The logo itself, extruded a little: its outline is traced once, from the full-size picture, as smooth closed lines. The
front, the back and the walls between them all use the same points along those lines, so they meet exactly. The back is
the front seen from behind, as with any solid thing: a logo that reads the right way round there does not fit the
shape. Nothing is cut out by transparency: the shape is the outline, and the picture's colours are carried on beyond it,
so no empty pixel can show at an edge.
The Home Menu turns every banner about its vertical axis by itself (faster when you blow into the microphone), so the
model itself stands still.

Units are the Home Menu camera's (pycgfx's banner-camera.gltf): it sits 44.8 in front of the origin at height
1 with a 30 degree field of view, so about 40 x 24 is visible at the origin. A banner CGFX may have 512 KB.
"""
import argparse
import base64
import io
import json
import struct

import numpy as np
from PIL import Image, ImageFilter

LOGO_WIDTH = 27.0  # of the 40 the camera sees: the Home Menu cut the edges off one of 34
TRACE_WIDTH = 1024  # pixels the logo is wide while its outline is traced
TEXTURE = (256, 128)  # the logo fills it, stretched
SMALLEST = 150  # pixels of area: specks and pinholes below this are no part of the shape
STRAIGHT = 0.7  # pixels an outline may be off when points along it are left out
WALL_ROWS = 8  # of the texture, at its bottom: the walls' colour
WALL_SHADE = 0.74  # of the logo's edge colour, so that the depth shows against its white border


def outlines(mask: np.ndarray) -> list[np.ndarray]:
    """Closed lines around `mask` (0..1) at one half, by marching squares; the shape lies to the left of each."""
    grid = np.pad(mask, 1)
    ahead: dict[tuple, tuple] = {}

    def cut(r0, c0, r1, c1):
        a, b = grid[r0, c0], grid[r1, c1]
        t = (0.5 - a) / (b - a)
        return (round(c0 + (c1 - c0) * t - 1, 4), round(r0 + (r1 - r0) * t - 1, 4))

    inside = grid > 0.5
    busy = np.argwhere((inside[:-1, :-1] != inside[1:, 1:]) | (inside[:-1, 1:] != inside[1:, :-1]) |
                       (inside[:-1, :-1] != inside[:-1, 1:]))
    for r, c in busy:
        corners = [(r, c), (r, c + 1), (r + 1, c + 1), (r + 1, c)]  # clockwise on the screen
        inner = [bool(inside[p]) for p in corners]
        leaving = [k for k in range(4) if inner[k] and not inner[(k + 1) % 4]]
        entering = [k for k in range(4) if not inner[k] and inner[(k + 1) % 4]]
        for k in leaving:  # joined to the next place the border comes back in, which keeps diagonal cells apart
            back = min(entering, key=lambda e: (k - e) % 4)
            start = cut(*corners[k], *corners[(k + 1) % 4])
            ahead[start] = cut(*corners[back], *corners[(back + 1) % 4])
    lines = []
    while ahead:
        start, point = ahead.popitem()
        line = [start]
        while point != start:
            line.append(point)
            point = ahead.pop(point)
        lines.append(np.array(line))
    return lines


def area(line: np.ndarray) -> float:
    x, y = line[:, 0], line[:, 1]
    return float(np.sum(x * np.roll(y, -1) - np.roll(x, -1) * y)) / 2


def simplified(line: np.ndarray, tolerance: float) -> np.ndarray:
    """Douglas-Peucker on a closed line."""
    def keep(points):
        if len(points) < 3:
            return points[:-1]
        d = points[-1] - points[0]
        length = np.hypot(*d) or 1.0
        off = np.abs(d[0] * (points[:, 1] - points[0, 1]) - d[1] * (points[:, 0] - points[0, 0])) / length
        k = int(off.argmax())
        if off[k] <= tolerance:
            return points[:1]
        return np.concatenate([keep(points[:k + 1]), keep(points[k:])])

    far = int(np.hypot(*(line - line[0]).T).argmax())
    return np.concatenate([keep(line[:far + 1]), keep(np.concatenate([line[far:], line[:1]]))])


def cross(a, b, c) -> float:
    return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0])


def triangles(outer: list[int], holes: list[list[int]], at: np.ndarray) -> list[tuple[int, int, int]]:
    """Ear clipping of a counter-clockwise outline with clockwise holes; indices into `at`."""
    def segments_cross(p, q, a, b) -> bool:
        return (cross(p, q, a) > 0) != (cross(p, q, b) > 0) and (cross(a, b, p) > 0) != (cross(a, b, q) > 0)

    ring = list(outer)
    for hole in sorted(holes, key=lambda h: -max(at[i][0] for i in h)):
        k = max(range(len(hole)), key=lambda i: at[hole[i]][0])
        p = at[hole[k]]
        edges = [(ring[i], ring[(i + 1) % len(ring)]) for i in range(len(ring))]
        edges += [(h[i], h[(i + 1) % len(h)]) for h in holes for i in range(len(h))]
        for i in sorted(range(len(ring)), key=lambda i: np.hypot(*(at[ring[i]] - p))):
            q = at[ring[i]]
            if not any(segments_cross(p, q, at[a], at[b]) for a, b in edges
                       if hole[k] not in (a, b) and ring[i] not in (a, b)):
                # The bridge has to leave the ring's corner towards the inside of the shape.
                before, after = at[ring[i - 1]], at[ring[(i + 1) % len(ring)]]
                left, right = cross(before, q, p) > 0, cross(q, after, p) > 0
                if (left and right) if cross(before, q, after) > 0 else (left or right):
                    ring = ring[:i + 1] + hole[k:] + hole[:k + 1] + ring[i:]
                    break
        else:
            raise SystemExit("make_banner_model.py: a hole cannot be joined to its outline")
    out = []
    while len(ring) > 3:
        best = None
        for i in range(len(ring)):
            a, b, c = ring[i - 1], ring[i], ring[(i + 1) % len(ring)]
            size = cross(at[a], at[b], at[c])
            if size <= 1e-9:
                continue
            others = [n for n in ring if n not in (a, b, c)]
            if any(cross(at[a], at[b], at[n]) >= 0 and cross(at[b], at[c], at[n]) >= 0 and
                   cross(at[c], at[a], at[n]) >= 0 for n in others):
                continue
            sides = [np.hypot(*(at[p] - at[q])) for p, q in ((a, b), (b, c), (c, a))]
            quality = size / max(sides) ** 2  # the least needle-like ear first
            if best is None or quality > best[0]:
                best = (quality, i, (a, b, c))
        if best is None:  # only corners without area are left
            flat = [i for i in range(len(ring))
                    if abs(cross(at[ring[i - 1]], at[ring[i]], at[ring[(i + 1) % len(ring)]])) <= 1e-9]
            if not flat:
                raise SystemExit("make_banner_model.py: the outline cannot be cut into triangles")
            ring.pop(flat[0])
            continue
        out.append(best[2])
        ring.pop(best[1])
    if len(ring) == 3 and cross(*(at[i] for i in ring)) > 1e-9:
        out.append(tuple(ring))
    return out


def carried_on(logo: Image.Image) -> Image.Image:
    """The picture without transparency: beyond its edge the edge's own colours go on."""
    pixels = np.asarray(logo).astype(np.float32)
    known = pixels[..., 3] >= 250
    colour = np.where(known[..., None], pixels[..., :3], 0)
    for _ in range(40):
        weight, total = np.zeros(known.shape, np.float32), np.zeros_like(colour)
        for dy, dx in ((0, 1), (1, 0), (0, -1), (-1, 0), (1, 1), (1, -1), (-1, 1), (-1, -1)):
            near = np.roll(known, (dy, dx), (0, 1)).astype(np.float32)
            weight += near
            total += np.roll(colour, (dy, dx), (0, 1)) * near[..., None]
        fresh = ~known & (weight > 0)
        colour[fresh] = total[fresh] / weight[fresh][:, None]
        known |= fresh
    return Image.fromarray(np.clip(colour, 0, 255).astype(np.uint8)).convert("RGBA")


def picture_of(big: Image.Image) -> Image.Image:
    """The texture: the logo over all but the last rows, those in the walls' colour. pycgfx stores 16 steps a channel
    (the format known to work in the Home Menu), so the steps are dithered here, or the logo's gradient shows bands."""
    solid = np.asarray(big)[..., 3] > 250
    ring = solid & ~np.asarray(Image.fromarray(solid).filter(ImageFilter.MinFilter(9)))
    edge = np.median(np.asarray(big)[ring][:, :3], axis=0) * WALL_SHADE
    out = np.zeros((TEXTURE[1], TEXTURE[0], 3), np.float32)
    rows = TEXTURE[1] - WALL_ROWS
    out[:rows] = np.asarray(carried_on(big).convert("RGB").resize((TEXTURE[0], rows), Image.Resampling.LANCZOS))
    for y in range(rows):  # Floyd and Steinberg's error diffusion
        for x in range(TEXTURE[0]):
            step = np.clip(np.round(out[y, x] / 17), 0, 15) * 17
            error = out[y, x] - step
            out[y, x] = step
            for dx, dy, share in ((1, 0, 7), (-1, 1, 3), (0, 1, 5), (1, 1, 1)):
                if 0 <= x + dx < TEXTURE[0] and y + dy < rows:
                    out[y + dy, x + dx] += error * share / 16
    out[rows:] = np.round(edge / 17) * 17
    return Image.fromarray(np.clip(out, 0, 255).astype(np.uint8)).convert("RGBA")


def build(logo: Image.Image, thickness: float):
    """Vertices (x y z, nx ny nz, u v), triangle indices and the picture of the extruded logo, centred on the origin."""
    box = logo.getchannel("A").point(lambda a: 255 if a >= 128 else 0).getbbox()
    if box is None:
        raise SystemExit("make_banner_model.py: the logo has no opaque pixels")
    logo = logo.crop(box)
    width, height = TRACE_WIDTH, round(TRACE_WIDTH * logo.height / logo.width)
    big = logo.convert("RGBa").resize((width, height), Image.Resampling.LANCZOS).convert("RGBA")
    mask = np.asarray(big.getchannel("A").filter(ImageFilter.GaussianBlur(2.0))).astype(np.float32) / 255
    # Pixel rows run down, the model's y up: turned over here, outlines come out counter-clockwise, holes clockwise.
    lines = [line[::-1] * (1, -1) for line in outlines(mask)]
    if sum(area(line) for line in lines) < 0:
        lines = [line[::-1] for line in lines]
    lines = [simplified(line, STRAIGHT) for line in lines if abs(area(line)) >= SMALLEST]
    shapes = [line for line in lines if area(line) > 0]
    holes = [line for line in lines if area(line) < 0]
    scale = LOGO_WIDTH / width
    front, back = thickness / 2, -thickness / 2

    def place(p):
        return (p[0] - width / 2) * scale, (p[1] + height / 2) * scale

    def uv(p):
        v = min(max((-p[1] + 0.5) / height, 0.0), 1.0) * (1 - WALL_ROWS / TEXTURE[1])
        return min(max((p[0] + 0.5) / width, 0.0), 1.0), v

    wall = (0.5, 1 - WALL_ROWS / 2 / TEXTURE[1])

    def contains(shape, point) -> bool:
        x, y = point
        a, b = shape, np.roll(shape, -1, axis=0)
        over = (a[:, 1] > y) != (b[:, 1] > y)
        with np.errstate(divide="ignore", invalid="ignore"):
            meets = (b[:, 0] - a[:, 0]) * (y - a[:, 1]) / (b[:, 1] - a[:, 1]) + a[:, 0]
        return bool((over & (x < meets)).sum() % 2)

    vertices: list[tuple] = []
    indices: list[int] = []
    for shape in shapes:
        inner = [hole for hole in holes if contains(shape, hole[0])]
        points = np.concatenate([shape, *inner])
        rings, first = [], 0
        for line in (shape, *inner):
            rings.append(list(range(first, first + len(line))))
            first += len(line)
        faces = triangles(rings[0], rings[1:], points)
        for z, normal, order in ((front, 1, (0, 1, 2)), (back, -1, (0, 2, 1))):
            base = len(vertices)
            vertices += [(*place(p), z, 0.0, 0.0, float(normal), *uv(p)) for p in points]
            indices += [base + face[k] for face in faces for k in order]
        for line in (shape, *inner):
            after = np.roll(line, -1, axis=0) - line
            along = after / np.hypot(*after.T)[:, None]
            outward = np.stack([along[:, 1], -along[:, 0]], axis=1)  # of the wall that starts at each point
            for i in range(len(line)):
                n = (i + 1) % len(line)
                base = len(vertices)
                for k, neighbour in ((i, i - 1), (n, n)):
                    # Round where the outline bends a little, sharp at its corners.
                    normal = outward[i]
                    if np.dot(outward[i], outward[neighbour]) > 0.6:
                        normal = outward[i] + outward[neighbour]
                        normal = normal / np.hypot(*normal)
                    for z in (front, back):
                        vertices.append((*place(line[k]), z, float(normal[0]), float(normal[1]), 0.0, *wall))
                indices += [base, base + 1, base + 3, base, base + 3, base + 2]
    return vertices, indices, picture_of(big)


def write_gltf(logo: Image.Image, vertices, indices, path: str) -> None:
    blob = bytearray()

    def add(data: bytes) -> tuple[int, int]:
        while len(blob) % 4:
            blob.append(0)
        offset = len(blob)
        blob.extend(data)
        return offset, len(data)

    positions = b"".join(struct.pack("<3f", *v[0:3]) for v in vertices)
    normals = b"".join(struct.pack("<3f", *v[3:6]) for v in vertices)
    uvs = b"".join(struct.pack("<2f", *v[6:8]) for v in vertices)
    index_bytes = b"".join(struct.pack("<H", i) for i in indices)

    views, accessors = [], []

    def accessor(data: bytes, component: int, count: int, kind: str, target=None, minmax=None):
        offset, length = add(data)
        view = {"buffer": 0, "byteOffset": offset, "byteLength": length}
        if target:
            view["target"] = target
        views.append(view)
        entry = {"bufferView": len(views) - 1, "componentType": component, "count": count, "type": kind}
        if minmax:
            entry["min"], entry["max"] = minmax
        accessors.append(entry)
        return len(accessors) - 1

    xs, ys, zs = zip(*[v[0:3] for v in vertices])
    position = accessor(positions, 5126, len(vertices), "VEC3", 34962,
                        ([min(xs), min(ys), min(zs)], [max(xs), max(ys), max(zs)]))
    normal = accessor(normals, 5126, len(vertices), "VEC3", 34962)
    texcoord = accessor(uvs, 5126, len(vertices), "VEC2", 34962)
    index = accessor(index_bytes, 5123, len(indices), "SCALAR", 34963)

    png = io.BytesIO()
    logo.save(png, format="PNG")
    gltf = {
        "asset": {"version": "2.0", "generator": "YataiDON make_banner_model.py"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"name": "logo", "mesh": 0, "translation": [0.0, 1.0, 0.0]}],
        "meshes": [{"name": "logo", "primitives": [{"attributes": {"POSITION": position, "NORMAL": normal, "TEXCOORD_0": texcoord},
                                    "indices": index, "material": 0}]}],
        "materials": [{"name": "logo", "alphaMode": "OPAQUE",
                       "pbrMetallicRoughness": {"baseColorTexture": {"index": 0}, "metallicFactor": 0.0,
                                                "roughnessFactor": 1.0}}],
        "textures": [{"source": 0, "sampler": 0}],
        "samplers": [{"magFilter": 9729, "minFilter": 9729, "wrapS": 33071, "wrapT": 33071}],
        "images": [{"name": "logo", "uri": "data:image/png;base64," + base64.b64encode(png.getvalue()).decode("ascii")}],
        "accessors": accessors,
        "bufferViews": views,
        "buffers": [{"byteLength": len(blob),
                     "uri": "data:application/octet-stream;base64," + base64.b64encode(bytes(blob)).decode("ascii")}],
    }
    with open(path, "w", encoding="ascii") as out:
        json.dump(gltf, out)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("logo")
    parser.add_argument("out")
    parser.add_argument("--thickness", type=float, default=1.6)
    args = parser.parse_args()
    with Image.open(args.logo) as source:
        logo = source.convert("RGBA")
    vertices, indices, picture = build(logo, args.thickness)
    if len(vertices) > 65535:
        raise SystemExit(f"make_banner_model.py: {len(vertices)} vertices, more than 16-bit indices can reach")
    write_gltf(picture, vertices, indices, args.out)
    print(f"make_banner_model.py: {len(vertices)} vertices, {len(indices) // 3} triangles -> {args.out}")


if __name__ == "__main__":
    main()
