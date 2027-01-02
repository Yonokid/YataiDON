"""Fetch the additional pinned, public sources for the Switch game build."""
import hashlib
import sys
import tarfile
from pathlib import Path
import shutil
import subprocess
import urllib.request
import zipfile

# Python < 3.11.4 (devkitPro image) lacks extraction filters.
SAFE_EXTRACT = {"filter": "data"} if hasattr(tarfile, "data_filter") else {}
VENDOR = Path(__file__).resolve().parent / "vendor"
DEPS = {
    "SDL": ("devkitPro/SDL", "0738d3c9f6993875e2f3dd0e8cc0bb4ae4440b4e"),
    "raylib": ("raysan5/raylib", "02566453880e06bec97f5b8160fa6fe1e98397ca"),
    "libebur128": ("jiixyj/libebur128", "67b33abe1558160ed76ada1322329b0e9e058b02"),
    "rapidjson": ("Tencent/rapidjson", "24b5e7a8b27f42fa16b96fc70aade9106cf7102f"),
    "tomlplusplus": ("marzer/tomlplusplus", "30172438cee64926dc41fdd9c11fb3ba5b2ba9de"),
    "spdlog": ("gabime/spdlog", "f355b3d58f7067eee1706ff3c801c2361011f3d5"),
    "lua": ("marovira/lua", "4737fb98d04a3e2fd365e55d8cb95e4c961db3a5"),
    "sol2": ("ThePhD/sol2", "9190880c593dfb018ccf5cc9729ab87739709862"),
    "miniz": ("richgel999/miniz", "39f65158c7e5a830e390f3aece08de654c763981"),
    "libsamplerate": ("libsndfile/libsamplerate", "c96f5e3de9c4488f4e6c97f59f5245f22fda22f7"),
    "qrcodegen": ("nayuki/QR-Code-generator", "7ad95cedd8464a87f82221283612732ae4f3f305"),
    "cpr": ("libcpr/cpr", "dd967cb48ea6bcbad9f1da5ada0db8ac0d532c06"),
    "libsndfile": ("libsndfile/libsndfile", "72f6af15e8f85157bd622ed45b979025828b7001"),
}


ARCHIVES = {
    "curl-8.21.0": (
        "https://github.com/curl/curl/releases/download/curl-8_21_0/curl-8.21.0.tar.xz",
        "aa1b66a70eace83dc624508745646c08ae561de512ab403adffb93ac87fc72e6"),
    "mbedtls-3.6.8": (
        "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.8/mbedtls-3.6.8.tar.bz2",
        "bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b"),
}


def main():
    VENDOR.mkdir(parents=True, exist_ok=True)
    for name, (repo, revision) in DEPS.items():
        path = VENDOR / name
        if not path.exists():
            subprocess.run(["git", "clone", "--no-checkout", "--depth", "1", f"https://github.com/{repo}.git", str(path)], check=True)
            subprocess.run(["git", "-C", str(path), "fetch", "--depth", "1", "origin", revision], check=True)
            subprocess.run(["git", "-C", str(path), "checkout", "--detach", revision], check=True)
        actual = subprocess.check_output(["git", "-C", str(path), "rev-parse", "HEAD"], text=True).strip()
        expected = subprocess.check_output(["git", "-C", str(path), "rev-parse", f"{revision}^{{commit}}"], text=True).strip()
        if actual != expected:
            raise RuntimeError(f"Unexpected revision in {path}; existing sources were preserved")
    bgfx = VENDOR / "bgfx.cmake"
    if not bgfx.exists():
        archive = VENDOR / "bgfx.cmake.v1.167.9590-598.tar.gz"
        urllib.request.urlretrieve(
            "https://github.com/bkaradzic/bgfx.cmake/releases/download/v1.167.9590-598/bgfx.cmake.v1.167.9590-598.tar.gz",
            archive)
        if hashlib.sha256(archive.read_bytes()).hexdigest() != "a0cab59dc46776e0155ce8ad415e595fc6cc7d5b17fe66fd5c96f330540174df":
            raise RuntimeError("bgfx release checksum mismatch")
        with tarfile.open(archive) as source:
            source.extractall(VENDOR, **SAFE_EXTRACT)
    subprocess.run([sys.executable, str(VENDOR.parent / "tools/patch-bgfx.py"), str(bgfx)], check=True)
    subprocess.run([sys.executable, str(VENDOR.parent / "tools/patch-sdl.py"), str(VENDOR / "SDL")], check=True)
    for name, (url, checksum) in ARCHIVES.items():
        if (VENDOR / name).exists():
            continue
        archive = VENDOR / url.rsplit("/", 1)[1]
        urllib.request.urlretrieve(url, archive)
        if hashlib.sha256(archive.read_bytes()).hexdigest() != checksum:
            raise RuntimeError(f"{name} checksum mismatch")
        with tarfile.open(archive) as source:
            source.extractall(VENDOR, **SAFE_EXTRACT)
    sqlite = VENDOR / "sqlite"
    if not (sqlite / "sqlite3.c").exists():
        archive = VENDOR / "sqlite-amalgamation-3500400.zip"
        urllib.request.urlretrieve("https://www.sqlite.org/2025/sqlite-amalgamation-3500400.zip", archive)
        with archive.open("rb") as stream:
            checksum = hashlib.file_digest(stream, "sha256").hexdigest()
        if checksum != "1d3049dd0f830a025a53105fc79fd2ab9431aea99e137809d064d8ee8356b032":
            raise RuntimeError("SQLite archive checksum mismatch")
        sqlite.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(archive) as source:
            for name in ("sqlite3.c", "sqlite3.h"):
                with source.open(f"sqlite-amalgamation-3500400/{name}") as data, (sqlite / name).open("wb") as output:
                    shutil.copyfileobj(data, output)


if __name__ == "__main__":
    main()
