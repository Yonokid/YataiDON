"""Fetch the pinned TLS and HTTP sources shared by the console builds."""
import hashlib
import subprocess
import tarfile
import urllib.request

# Python < 3.11.4 (devkitPro image) lacks extraction filters.
SAFE_EXTRACT = {"filter": "data"} if hasattr(tarfile, "data_filter") else {}
CPR_REVISION = "dd967cb48ea6bcbad9f1da5ada0db8ac0d532c06"
ARCHIVES = {
    "curl-8.21.0": (
        "https://github.com/curl/curl/releases/download/curl-8_21_0/curl-8.21.0.tar.xz",
        "aa1b66a70eace83dc624508745646c08ae561de512ab403adffb93ac87fc72e6"),
    "mbedtls-3.6.8": (
        "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.8/mbedtls-3.6.8.tar.bz2",
        "bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b"),
}


def fetch(vendor):
    cpr = vendor / "cpr"
    if not cpr.exists():
        subprocess.run(["git", "init", "-q", str(cpr)], check=True)
        subprocess.run(["git", "-C", str(cpr), "fetch", "-q", "--depth", "1", "https://github.com/libcpr/cpr.git", CPR_REVISION], check=True)
        subprocess.run(["git", "-C", str(cpr), "checkout", "-q", "--detach", CPR_REVISION], check=True)
    if subprocess.check_output(["git", "-C", str(cpr), "rev-parse", "HEAD"], text=True).strip() != CPR_REVISION:
        raise RuntimeError(f"Unexpected revision in {cpr}; existing sources were preserved")
    for name, (url, checksum) in ARCHIVES.items():
        if (vendor / name).exists():
            continue
        archive = vendor / url.rsplit("/", 1)[1]
        urllib.request.urlretrieve(url, archive)
        if hashlib.sha256(archive.read_bytes()).hexdigest() != checksum:
            raise RuntimeError(f"{name} checksum mismatch")
        with tarfile.open(archive) as source:
            source.extractall(vendor, **SAFE_EXTRACT)
