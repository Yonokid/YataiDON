#!/usr/bin/env python3
"""Stages what the CIA carries in its read-only file system besides the program.

    stage_content.py --workspace <dir> --romfs <dir> --content skin|none [--bake title,entry,...|all]
                     [--skins default|none|YataiDONRed,...]

"none", as the CIA is built: the song folders' boxes and nothing else; the game downloads the skins when it first starts
(pack_skin.py makes that package). "skin" adds the skins. The default one, PyTaikoGreen: its layout files, scripts,
sounds and fonts as they are; its pictures converted by bake_skin.py into GPU-ready pages under Skins/<skin>/Baked, with
every PNG left in place as an empty file so that the game finds the same names in the same folders; of the models only
what the 3D character's current stage needs (MODELS); no videos. --bake names the top-level picture folders that get pixels ("all", the default: every one); a lite
build lists the others by size only, draws nothing of them and carries a moment of silence in place of their sounds.

Child skins (--skins) go in beside it. The game itself finds what a child does not have in its parent, so a child
carries its own files only: baked pictures (at the scale its screen has on the console), layout files, scripts, sounds,
licences. Videos are never carried.
The names of its pictures go into one table (Baked/names.bin, read by picture_names.cpp) instead of an empty file each:
RomFS's list of files stays in memory for good, also while another skin is in use.

Skins are read from <workspace>/skins-src/<skin> and are never modified."""
import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import wave
from pathlib import Path

SKIN = "PyTaikoGreen"
# font_kr.ttf (29 MB, Korean only) stays out: the heap could not hold it next to a song.
FONTS = ["font.ttf", "FOT-Seurat_Pro_B.otf", "debug_code.ttf", "debug_ui.ttf"]
# The children that go in when nothing else is said, as far as they are in skins-src. YataiDON14, YataiDON8,
# YataiDON12Asia and YataiDONNijiiro need more heap or texture memory than the console has.
DEFAULT_CHILDREN = ["YataiDONRed"]
SCREEN = (400, 240)
LFS_POINTER = b"version https://git-lfs.github.com/spec/"


def bake(workspace: Path, source: Path, revision: str, folders: str, scale: float | None = None) -> Path:
    """The baked pictures for this skin revision, baker and folder list; made once and kept. `scale`: stored pixels per
    pixel of the skin, for a skin that is not 1280 wide."""
    baker = Path(__file__).with_name("bake_skin.py")
    lazy = baker.with_name("lazy_groups.txt")
    compressed = baker.with_name("compressed_groups.txt")
    lz4 = baker.parents[1] / "vendor" / "lz4" / "lib"
    key = hashlib.sha1(b"".join(path.read_bytes() for path in (baker, lazy, compressed, lz4 / "lz4.c", lz4 / "lz4hc.c")) +
                       folders.encode() + (f" at {scale:.6f}".encode() if scale else b"")).hexdigest()[:10]
    cache = workspace / "build" / "content-cache" / f"{source.name}-{revision}-baked-{key}"
    done = cache / ".complete"
    if not done.exists():
        command = [sys.executable, str(baker), "--skin", str(source), "--out", str(cache)]
        if folders != "all":
            command += ["--only", folders]
        if scale:
            command += ["--scale", repr(scale)]
        if os.environ.get("BUILD_JOBS"):
            command += ["--jobs", os.environ["BUILD_JOBS"]]
        subprocess.run(command, check=True)
        done.write_text(f"{folders}\n")
    return cache


def revision_of(source: Path) -> str:
    return subprocess.run(["git", "-C", str(source), "rev-parse", "--short=8", "HEAD"], capture_output=True, text=True,
                          check=True).stdout.strip()


def add_online_songs(template: dict) -> None:
    """Upstream offers the online songs on its first-run screen only, which this title does not show."""
    options = template.get("network", {}).get("options")
    if options is None or "online_play" not in options:
        return
    options["online_songs"] = {
        "path": "network/online_songs",
        "name": {"en": "Online Songs", "ja": "オンライン曲", "zh": "在线歌曲"},
        "description": {
            "en": "Show the song collection of the hiroba server. A song is downloaded when you first play it.",
            "ja": "広場サーバーの曲を表示します。曲は初めて遊ぶときにダウンロードします。",
            "zh": "显示广场（hiroba）服务器的歌曲。首次游玩时下载该歌曲。",
        },
        "type": "bool",
        "values": options["online_play"]["values"],
    }


def stage_settings_template(source: Path, target: Path) -> None:
    """The game reads it next to Graphics; skins made before that have it inside."""
    for folder in (source, source / "Graphics"):
        if (folder / "settings_template.json").is_file():
            template = json.loads((folder / "settings_template.json").read_text(encoding="utf-8"))
            add_online_songs(template)
            (target / "settings_template.json").write_text(json.dumps(template, ensure_ascii=False), encoding="utf-8")
            return


def stage_skin(workspace: Path, romfs: Path, folders: str) -> None:
    source = workspace / "skins-src" / SKIN
    if not source.is_dir():
        sys.exit(f"stage_content.py: skin not found at {source}")
    revision = revision_of(source)
    baked = bake(workspace, source, revision, folders)

    target = romfs / "Skins" / SKIN
    for path in (source / "Graphics").rglob("*"):
        out = target / "Graphics" / path.relative_to(source / "Graphics")
        if path.suffix == ".json":
            out.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(path, out)
        elif path.suffix == ".png":
            out.parent.mkdir(parents=True, exist_ok=True)
            out.touch()
    shutil.copytree(baked / "Baked", target / "Baked")
    shutil.copytree(source / "Scripts", target / "Scripts")
    compile_scripts(workspace, romfs, target)
    shutil.copy2(source / "text_config.json", target / "text_config.json")
    stage_settings_template(source, target)
    (target / "Fonts").mkdir()
    for name in FONTS:
        shutil.copy2(source / "Fonts" / name, target / "Fonts" / name)
    # Sounds: the real files for the screens whose pictures are baked (plus the hit sounds and the two at the
    # top), a moment of silence under the same name for the rest, so that every screen still finds its names.
    real = None if folders == "all" else set(folders.split(",")) | {"hit_sounds"}
    silence = b"\x00\x00" * 2205  # 0.05 s at the engine's rate
    carried = 0
    for path in sorted((source / "Sounds").rglob("*")):
        relative = path.relative_to(source / "Sounds")
        out = target / "Sounds" / relative
        wanted = real is None or len(relative.parts) == 1 or relative.parts[0] in real
        if path.suffix in (".wav", ".txt") or (path.suffix == ".ogg" and wanted):
            out.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(path, out)
            carried += path.suffix == ".ogg"
        elif path.suffix == ".ogg":
            out.parent.mkdir(parents=True, exist_ok=True)
            # Hit sounds are opened by their full name, and the decoder goes by content; the rest by stem.
            silent = out if "hit_sounds" in path.parts else out.with_suffix(".wav")
            with wave.open(str(silent), "wb") as sound:
                sound.setnchannels(1)
                sound.setsampwidth(2)
                sound.setframerate(44100)
                sound.writeframes(silence)
    index_sounds(target)
    stage_models(workspace, source, target, revision)
    (target / ".skin-revision").write_text(f"{SKIN} {revision}, baked pictures and sounds ({folders}), {carried} Ogg sounds\n")
    # A .zip of the same name on the card would be unpacked over the skin, unless this says that it has been.
    (target / ".extracted").touch()
    print((baked / "report.txt").read_text().splitlines()[0])


def screen_of(source: Path) -> dict:
    return json.loads((source / "Graphics" / "skin_config.json").read_text(encoding="utf-8-sig")).get("screen", {})


def what_is_missing(source: Path) -> str | None:
    """Why a child cannot go in: it is not there, or its media are still git-lfs pointers."""
    if not (source / "Graphics" / "skin_config.json").is_file():
        return f"{source} is not there"
    for path in (*source.glob("Graphics/**/*.png"), *source.glob("Sounds/**/*.ogg"), *source.glob("Sounds/**/*.wav")):
        if path.stat().st_size < 300 and path.read_bytes().startswith(LFS_POINTER):
            return f"{path} is a git-lfs pointer: fetch the skin's media first"
    return None


def children(workspace: Path, wanted: str) -> list[str]:
    """The child skins to stage, each after its parent, with the parents they need. Of the default ones those that
    cannot go in are left out; one that was asked for by name ends the build."""
    if wanted == "none":
        return []
    names = DEFAULT_CHILDREN if wanted == "default" else [name for name in wanted.split(",") if name and name != SKIN]
    staged: list[str] = []
    for name in names:
        chain: list[str] = []
        problem = None
        while name != SKIN and name not in staged and problem is None:
            source = workspace / "skins-src" / name
            problem = f"{name} is its own ancestor" if name in chain else what_is_missing(source)
            if problem is None:
                chain.insert(0, name)
                name = screen_of(source).get("parent", "")
                problem = None if name else f"{chain[0]} names no parent; only children of {SKIN} are supported"
        if problem is None:
            staged += chain
        elif wanted == "default":
            print(f"stage_content.py: left out {', '.join(reversed(chain)) or name}: {problem}")
        else:
            sys.exit(f"stage_content.py: {problem}")
    return staged


def stage_child(workspace: Path, romfs: Path, name: str, folders: str) -> None:
    source = workspace / "skins-src" / name
    target = romfs / "Skins" / name
    revision = revision_of(source)
    screen = screen_of(source)
    width, height = screen.get("width", 1280), screen.get("height", 720)
    scale = min(SCREEN[0] / width, SCREEN[1] / height)  # the game shows the whole of a skin's screen
    baked = bake(workspace, source, revision, folders, None if (width, height) == (1280, 720) else scale)

    for path in (source / "Graphics").rglob("*.json"):
        out = target / path.relative_to(source)
        out.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(path, out)
    shutil.copytree(baked / "Baked", target / "Baked")
    if (source / "Scripts").is_dir():
        shutil.copytree(source / "Scripts", target / "Scripts")
        compile_scripts(workspace, romfs, target)
    if (source / "text_config.json").is_file():
        shutil.copy2(source / "text_config.json", target / "text_config.json")
    stage_settings_template(source, target)
    for path in sorted((source / "Sounds").rglob("*")):
        if path.suffix in (".wav", ".txt", ".ogg"):
            out = target / path.relative_to(source)
            out.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(path, out)
    if (target / "Sounds").is_dir():
        index_sounds(target)
    name_pictures(source, target)
    for pattern in ("LICENSE*", "NOTICE*", "COPYING*"):
        for path in source.glob(pattern):
            shutil.copy2(path, target / path.name)
    left_out = [folder for folder in ("Fonts", "Models") if (source / folder).is_dir()]
    if left_out:
        print(f"{name}: its {' and '.join(left_out)} are not carried, the parent's are used")
    (target / ".skin-revision").write_text(f"{name} {revision}, baked pictures ({folders}) and sounds\n")
    (target / ".extracted").touch()  # see stage_skin
    print(f"{name}: {(baked / 'report.txt').read_text().splitlines()[0]}")
    print(f"{name}: {sum(p.stat().st_size for p in target.rglob('*') if p.is_file()) / 1e6:.1f} MB")


def compile_scripts(workspace: Path, romfs: Path, target: Path) -> None:
    """The skin's scripts as Lua's own compiler leaves them, line numbers included: compiling them on the console held
    up the first song of a start by most of a second, all backgrounds' scripts being loaded for any of them. The
    compiler is built from the Lua sources the game is linked with, as it only reads files of its own version."""
    lua = Path(__file__).resolve().parents[1] / "vendor" / "lua" / "src"
    sources = [path for path in sorted(lua.glob("*.[ch]")) if path.name != "lua.c"]
    key = hashlib.sha1(b"".join(path.read_bytes() for path in sources)).hexdigest()[:10]
    luac = workspace / "build" / "content-cache" / f"luac-{key}"
    if not luac.exists():
        luac.parent.mkdir(parents=True, exist_ok=True)
        fresh = luac.with_suffix(".new")
        subprocess.run(["cc", "-O2", "-o", str(fresh), *(str(path) for path in sources if path.suffix == ".c"), "-lm"],
                       check=True)
        fresh.replace(luac)
    scripts = sorted((target / "Scripts").rglob("*.lua"))
    for path in scripts:
        # Named as the game names them, from its data folder on: the name ends up in error messages.
        compiled = path.with_suffix(".luac")
        subprocess.run([str(luac), "-o", str(compiled), path.relative_to(romfs).as_posix()], cwd=romfs, check=True)
        compiled.replace(path)
    print(f"{target.name}: {len(scripts)} scripts compiled")


def name_pictures(source: Path, target: Path) -> None:
    """Baked/names.bin: the pictures in each folder below Graphics, and the folders that hold nothing but pictures, for
    the game's listings and "does this exist". Little-endian: magic YPN1, u32 folders, u32 entries, u32 bytes of names;
    folders sorted by hash: u64 FNV-1a of the path from "Skins/" on, u32 first entry, u32 entries; entries, a folder's
    sorted by name: u32 offset of the name, with bit 31 for a folder; names, zero-terminated."""
    folders: dict[Path, dict[str, bool]] = {}
    for path in (source / "Graphics").rglob("*.png"):
        relative = path.relative_to(source)
        folders.setdefault(relative.parent, {})[relative.name] = False
        folder = relative.parent
        while folder.parts and not (target / folder).is_dir():
            folders.setdefault(folder.parent, {})[folder.name] = True
            folder = folder.parent
    names = b""
    places: dict[str, int] = {}
    entries: list[int] = []
    table = []
    for folder, inside in folders.items():
        table.append((fnv1a64((Path("Skins") / source.name / folder).as_posix()), len(entries), len(inside)))
        for name in sorted(inside, key=lambda n: n.encode()):
            if name not in places:
                places[name] = len(names)
                names += name.encode() + b"\0"
            entries.append(places[name] | (0x80000000 if inside[name] else 0))
    table.sort()
    if len({row[0] for row in table}) != len(table):
        sys.exit(f"stage_content.py: two folders of {source.name} share a hash")
    (target / "Baked" / "names.bin").write_bytes(
        struct.pack("<4sIII", b"YPN1", len(table), len(entries), len(names)) +
        b"".join(struct.pack("<QII", *row) for row in table) + struct.pack(f"<{len(entries)}I", *entries) + names)


def probe_vorbis(data: bytes) -> tuple[int, int, int] | None:
    """Channels, rate and frames of an Ogg Vorbis file, by the rule of sound_files.cpp's probe_vorbis_quickly."""
    if len(data) < 64 or data[:4] != b"OggS":
        return None
    packet = 27 + data[26]
    if packet + 16 > 64 or data[packet] != 1 or data[packet + 1:packet + 7] != b"vorbis":
        return None
    channels, rate = data[packet + 11], int.from_bytes(data[packet + 12:packet + 16], "little")
    for want in (8192, 70000):
        length = min(len(data), want)
        tail = data[-length:]
        at = tail.rfind(b"OggS")
        while at >= 0:
            if at + 27 <= length and tail[at + 4] == 0 and at + 27 + tail[at + 26] <= length:
                segments = tail[at + 26]
                if at + 27 + segments + sum(tail[at + 27:at + 27 + segments]) == length:
                    low, high = (int.from_bytes(tail[at + i:at + i + 4], "little") for i in (6, 10))
                    return None if high != 0 or low == 0xFFFFFFFF or low == 0 else (channels, rate, low)
            at = tail.rfind(b"OggS", 0, at)
        if length == len(data):
            break
    return None


def fnv1a64(text: str) -> int:
    value = 0xCBF29CE484222325
    for byte in text.encode():
        value = (value ^ byte) * 0x100000001B3 % (1 << 64)
    return value


def index_sounds(target: Path) -> None:
    """Sounds/index.bin: what the console would have to read two places of every sound for. A header (magic YSI1, u32
    count), then by path hash: u64 FNV-1a of the path from "Skins/" on, u32 frames, bytes, rate, channels. Files the
    quick rule cannot read are left out; the console then looks for itself."""
    entries = []
    for path in sorted((target / "Sounds").rglob("*.ogg")):
        data = path.read_bytes()
        found = probe_vorbis(data)
        if found is None or found[0] not in (1, 2) or found[1] <= 0:
            continue
        entries.append((fnv1a64(path.relative_to(target.parent.parent).as_posix()), found[2], len(data), found[1], found[0]))
    entries.sort()
    (target / "Sounds" / "index.bin").write_bytes(
        struct.pack("<4sI", b"YSI1", len(entries)) + b"".join(struct.pack("<QIIII", *entry) for entry in entries))
    print(f"{len(entries)} sounds indexed")


# What the 3D character needs besides its models and pictures (slim_models.py): the names, and two bows of upstream's.
MODELS = ["costume_names.json", "4.png", "65.png"]


def bake_animations(workspace: Path, source: Path) -> Path:
    """animations.c3anim (every clip's poses, see bake_animations.cpp) and a slim animations.glb, made once per
    input and tools and kept."""
    tools = Path(__file__).parent
    game = tools.parents[2]
    baker_sources = [tools / "bake_animations.cpp", tools.parent / "gfx" / "model_gltf.cpp", tools / "slim_animations_glb.py"]
    glb = source / "Models" / "animations.glb"
    key = hashlib.sha1(b"".join(p.read_bytes() for p in baker_sources + [glb])).hexdigest()[:10]
    cache = workspace / "build" / "content-cache" / f"animations-{key}"
    if not (cache / ".complete").exists():
        cache.mkdir(parents=True, exist_ok=True)
        vendor = game / "platform" / "3ds" / "vendor"
        baker = cache / "bake_animations"
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++23", "-O2", "-I", str(game / "src"), "-I", str(vendor / "spdlog" / "include"),
                        "-I", str(vendor / "raylib" / "src" / "external"), "-I", str(vendor / "rapidjson" / "include"),
                        "-o", str(baker), str(tools / "bake_animations.cpp")], check=True)
        subprocess.run([str(baker), str(glb), str(cache / "animations.c3anim")], check=True)
        subprocess.run([sys.executable, str(tools / "slim_animations_glb.py"), str(glb), str(cache / "animations.glb")],
                       check=True)
        (cache / ".complete").write_text("done\n")
    return cache


def slim_models(workspace: Path, source: Path, revision: str) -> Path:
    """Every costume, head, body, accessory and face at this screen's size, made once per skin revision and tool."""
    tool = Path(__file__).with_name("slim_models.py")
    key = hashlib.sha1(tool.read_bytes() + revision.encode()).hexdigest()[:10]
    cache = workspace / "build" / "content-cache" / f"models-{key}"
    if not (cache / ".complete").exists():
        shutil.rmtree(cache, ignore_errors=True)
        subprocess.run([sys.executable, str(tool), str(source / "Models"), str(cache / "Models")], check=True)
        (cache / ".complete").write_text("done\n")
    return cache / "Models"


def stage_models(workspace: Path, source: Path, target: Path, revision: str) -> None:
    baked = bake_animations(workspace, source)
    shutil.copytree(slim_models(workspace, source, revision), target / "Models", dirs_exist_ok=True)
    (target / "Models").mkdir(parents=True, exist_ok=True)
    for name in ("animations.c3anim", "animations.glb"):
        shutil.copy2(baked / name, target / "Models" / name)
    for name in MODELS:
        path = source / "Models" / name
        out = target / "Models" / name
        if path.is_dir():
            shutil.copytree(path, out)
        elif path.is_file():
            out.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(path, out)


def stage_songs(repo: Path, romfs: Path) -> None:
    """The game's own Songs folder, as tracked in git: the folder boxes, without its one song (TRIPLE HELIX)."""
    tracked = subprocess.run(["git", "-C", str(repo), "ls-files", "-z", "Songs"], capture_output=True, check=True).stdout
    for name in filter(None, tracked.decode("utf-8").split("\0")):
        if name.startswith("Songs/TRIPLE HELIX/"):
            continue
        out = romfs / name
        out.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(repo / name, out)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--workspace", type=Path, required=True)
    parser.add_argument("--romfs", type=Path, required=True)
    parser.add_argument("--content", choices=["skin", "none"], required=True)
    parser.add_argument("--bake", default="all")
    parser.add_argument("--skins", default="default", help="child skins: default, none, or names with commas between")
    arguments = parser.parse_args()
    for name in ("Skins", "Songs"):
        shutil.rmtree(arguments.romfs / name, ignore_errors=True)
    if arguments.content == "skin":
        # A lite build is for a few screens of the parent; a child goes into one only by name.
        wanted = "none" if arguments.skins == "default" and arguments.bake != "all" else arguments.skins
        child_skins = children(arguments.workspace, wanted)
        stage_skin(arguments.workspace, arguments.romfs, arguments.bake)
        for name in child_skins:
            stage_child(arguments.workspace, arguments.romfs, name, arguments.bake)
    stage_songs(Path(__file__).resolve().parents[3], arguments.romfs)
    files = [p for p in arguments.romfs.rglob("*") if p.is_file()]
    print(f"stage_content.py: {len(files)} files, {sum(p.stat().st_size for p in files) / 1048576:.1f} MB")


if __name__ == "__main__":
    main()
