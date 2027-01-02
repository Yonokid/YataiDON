"""Fetch the pinned, public third-party sources for the 3DS game build into platform/3ds/vendor/."""
import hashlib
import shutil
import subprocess
import urllib.request
import zipfile
from pathlib import Path

VENDOR = Path(__file__).resolve().parent / "vendor"
# Same revisions as the Switch port where both use a library; SDL is the desktop build's SDL3 release.
DEPS = {
    "SDL": ("libsdl-org/SDL", "5848e584a1b606de26e3dbd1c7e4ecbc34f807a6"),  # release-3.4.4
    "raylib": ("raysan5/raylib", "02566453880e06bec97f5b8160fa6fe1e98397ca"),  # only src/external (stb)
    "libebur128": ("jiixyj/libebur128", "67b33abe1558160ed76ada1322329b0e9e058b02"),
    "rapidjson": ("Tencent/rapidjson", "24b5e7a8b27f42fa16b96fc70aade9106cf7102f"),
    "tomlplusplus": ("marzer/tomlplusplus", "30172438cee64926dc41fdd9c11fb3ba5b2ba9de"),
    "spdlog": ("gabime/spdlog", "f355b3d58f7067eee1706ff3c801c2361011f3d5"),
    "lua": ("marovira/lua", "4737fb98d04a3e2fd365e55d8cb95e4c961db3a5"),
    "sol2": ("ThePhD/sol2", "9190880c593dfb018ccf5cc9729ab87739709862"),
    "lz4": ("lz4/lz4", "aa4647fad575d01a874aaaadcdbe8e6a40e072f5"),  # v1.11.1; only lib/lz4.c, lib/lz4hc.c (BSD 2-clause)
    "miniz": ("richgel999/miniz", "39f65158c7e5a830e390f3aece08de654c763981"),
    "libsamplerate": ("libsndfile/libsamplerate", "c96f5e3de9c4488f4e6c97f59f5245f22fda22f7"),
    "qrcodegen": ("nayuki/QR-Code-generator", "7ad95cedd8464a87f82221283612732ae4f3f305"),
    "libsndfile": ("libsndfile/libsndfile", "72f6af15e8f85157bd622ed45b979025828b7001"),
}
SQLITE = ("https://www.sqlite.org/2025/sqlite-amalgamation-3500400.zip", "sqlite-amalgamation-3500400",
          "1d3049dd0f830a025a53105fc79fd2ab9431aea99e137809d064d8ee8356b032")


def git(*args, **kwargs):
    return subprocess.run(["git", *args], check=True, **kwargs)


def main():
    VENDOR.mkdir(parents=True, exist_ok=True)
    for name, (repo, revision) in DEPS.items():
        path = VENDOR / name
        if not path.exists():
            # A partial clone left behind by a failed fetch must not pass for a finished one.
            staging = VENDOR / f".{name}.partial"
            shutil.rmtree(staging, ignore_errors=True)
            git("clone", "--no-checkout", "--depth", "1", f"https://github.com/{repo}.git", str(staging))
            git("-C", str(staging), "fetch", "--depth", "1", "origin", revision)
            git("-C", str(staging), "-c", "advice.detachedHead=false", "checkout", "--detach", revision)
            staging.rename(path)
        actual = subprocess.check_output(["git", "-C", str(path), "rev-parse", "HEAD"], text=True).strip()
        # A pin may name an annotated tag; compare the commit it points at.
        expected = subprocess.check_output(["git", "-C", str(path), "rev-parse", f"{revision}^{{commit}}"],
                                           text=True).strip()
        if actual != expected:
            raise RuntimeError(f"Unexpected revision in {path}; existing sources were preserved")
    sqlite = VENDOR / "sqlite"
    if not (sqlite / "sqlite3.c").exists():
        url, folder, expected = SQLITE
        archive = VENDOR / "sqlite-amalgamation.zip"
        urllib.request.urlretrieve(url, archive)
        with archive.open("rb") as stream:
            checksum = hashlib.file_digest(stream, "sha256").hexdigest()
        if checksum != expected:
            raise RuntimeError("SQLite archive checksum mismatch")
        sqlite.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(archive) as source:
            for name in ("sqlite3.c", "sqlite3.h"):
                with source.open(f"{folder}/{name}") as data, (sqlite / name).open("wb") as output:
                    shutil.copyfileobj(data, output)
        archive.unlink()


if __name__ == "__main__":
    main()
