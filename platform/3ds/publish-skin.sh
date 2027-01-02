#!/usr/bin/env bash
# Converts PyTaikoGreen and YataiDONRed from Skins/ for the console and publishes them where the game downloads its
# skin. Does nothing if neither the skins nor the converter have changed since the last time.
#   platform/3ds/publish-skin.sh            git asks for the login, unless it knows it
#   platform/3ds/publish-skin.sh --check    converts and packs, publishes nothing
set -euo pipefail
shopt -s inherit_errexit

repo=$(cd "$(dirname "$0")/../.." && pwd)
here="$repo/platform/3ds"
ws="$here/build/publish"
skins=(PyTaikoGreen YataiDONRed)
check=0
case "${1:-}" in
  "") ;;
  --check) check=1 ;;
  *) echo "publish-skin.sh: unknown option $1; it knows [--check]" >&2; exit 2 ;;
esac
export PATH="$PATH:${DEVKITPRO:-/opt/devkitpro}/tools/bin"
export BUILD_JOBS=${BUILD_JOBS:-6}
for tool in tex3ds mkromfs3ds; do
  command -v "$tool" >/dev/null || { echo "publish-skin.sh: missing $tool: sudo dkp-pacman -S tex3ds 3dstools" >&2; exit 1; }
done
python3 -c 'import numpy, PIL' || { echo "publish-skin.sh: pip install -r platform/3ds/requirements.txt" >&2; exit 1; }
for skin in "${skins[@]}"; do
  [ -z "$(git -C "$repo/Skins/$skin" status --porcelain -- . ':!checksums.sha256')" ] ||
    { echo "publish-skin.sh: Skins/$skin has uncommitted changes" >&2; exit 1; }
done

url=$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["url"])' "$here/skin-package.json")
target="${url%/raw/branch/main/}.git"
mkdir -p "$ws"
published=$(git ls-remote --exit-code "$target" refs/heads/main | cut -f1)
curl -fsS --retry 3 -o "$ws/published.json" "${url}skin.json"

# What the package is made from: the skins' commits and everything that has a say in converting them.
source=$(
  for skin in "${skins[@]}"; do
    git -C "$repo/Skins/$skin" rev-parse HEAD
  done
  cd "$here"
  find tools gfx/model_gltf.cpp prepare-game.py skin-package.json -type f ! -name '*.pyc' -print0 |
    LC_ALL=C sort -z | xargs -0 sha1sum
)
source=$(sha1sum <<<"$source" | cut -d' ' -f1)
if python3 -c 'import json, sys; sys.exit(json.load(open(sys.argv[1])).get("source") != sys.argv[2])' \
  "$ws/published.json" "$source"; then
  echo "publish-skin.sh: the published skin is up to date"
  exit 0
fi

python3 "$here/prepare-game.py"
ln -sfn "$repo/Skins" "$ws/skins-src"
rm -rf "$ws/romfs" "$ws/package"
mkdir -p "$ws/romfs" "$ws/package"
python3 "$here/tools/stage_content.py" --workspace "$ws" --romfs "$ws/romfs" --content skin --skins YataiDONRed
revision=$(($(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["revision"])' "$ws/published.json") + 1))
python3 "$here/tools/pack_skin.py" --romfs "$ws/romfs" --out "$ws/skin.zip" --revision "$revision"

# In parts: the server reads a file from its start for every piece of it that the console asks for.
python3 - "$ws" "$source" <<'PYTHON'
import json, sys, zipfile
from pathlib import Path
ws, source = Path(sys.argv[1]), sys.argv[2]
with zipfile.ZipFile(ws / "skin.zip") as package:
    package.extractall(ws / "package", [name for name in package.namelist() if name.startswith(("skin.json", "image."))])
old, about = json.loads((ws / "published.json").read_text()), ws / "package" / "skin.json"
new = json.loads(about.read_text())
if (new["format"], new["image_sha256"]) == (old["format"], old["image_sha256"]):
    new["revision"] = old["revision"]  # nobody has to download the same skin again
about.write_text(json.dumps(new | {"source": source}, indent=2) + "\n")
print(f"publish-skin.sh: revision {old['revision']} -> {new['revision']}, skins {new['skins']}")
PYTHON
if [ "$check" = 1 ]; then
  echo "publish-skin.sh: checked, not published: $ws/package"
  exit 0
fi

# One commit without history: the repository would otherwise grow by the whole package every time.
cd "$ws/package"
git init -q -b main
git add .
git commit -q -m "Skin revision $(python3 -c 'import json; print(json.load(open("skin.json"))["revision"])')"
git push --force-with-lease="main:$published" "$target" main
