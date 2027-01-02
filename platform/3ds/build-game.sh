#!/usr/bin/env bash
# The only way to build the 3DS port. No arguments needed.
#   platform/3ds/build-game.sh ["what changed"]
#   platform/3ds/build-game.sh --check     compile and package as build 0 into build/check/, leaving dist/ alone
# YATAIDON_BAKE="title,entry,..." carries only those picture folders of the skin; the other screens come up empty.
# YATAIDON_SKINS="YataiDONRed,..." says which child skins go in beside PyTaikoGreen, "none" leaves them all out. Without
# it: DEFAULT_CHILDREN in tools/stage_content.py, as far as they are in <workspace>/skins-src with their media.
# Produces <workspace>/dist/YataiDON.cia and BUILD.txt, and keeps the unstripped ELF for symbolising crashes.
# <workspace> is $YATAIDON_3DS_WORKSPACE, or the folder around this repo if builds were made there before
# (dist/.buildnum), or platform/3ds. Skins come from <workspace>/skins-src, or else from Skins/ as on other platforms.
set -euo pipefail

repo=$(cd "$(dirname "$0")/../.." && pwd)
here="$repo/platform/3ds"
ws=${YATAIDON_3DS_WORKSPACE:-}
if [ -z "$ws" ]; then
  ws=$here
  [ ! -f "$repo/../dist/.buildnum" ] || ws=$(cd "$repo/.." && pwd)
fi
check=0
note=""
for argument in "$@"; do
  case "$argument" in
    --check) check=1 ;;
    # Not taken for the note: a mistyped --check would replace dist/YataiDON.cia.
    -*) echo "build-game.sh: unknown option $argument; it knows [--check] [\"what changed\"]" >&2; exit 2 ;;
    *) note="${note:+$note }$argument" ;;
  esac
done

export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro}
export DEVKITARM=${DEVKITARM:-$DEVKITPRO/devkitARM}
export PATH="$ws/tools/bin:$ws/tools/venv/bin:$here/vendor/bin:$DEVKITPRO/tools/bin:$DEVKITARM/bin:$PATH"
for tool in cmake ninja makerom bannertool arm-none-eabi-g++; do
  command -v "$tool" >/dev/null || {
    echo "build-game.sh: missing tool: $tool (platform/3ds/build-host-tools.sh builds makerom and bannertool)" >&2
    exit 1
  }
done
[ -f "$DEVKITPRO/portlibs/3ds/lib/libcurl.a" ] && [ -f "$DEVKITPRO/portlibs/3ds/lib/libmbedtls.a" ] ||
  { echo "build-game.sh: missing libraries: dkp-pacman -S 3ds-curl 3ds-mbedtls 3ds-zlib" >&2; exit 1; }
[ -f "$DEVKITPRO/cmake/3DS.cmake" ] || { echo "build-game.sh: devkitPro 3ds-dev is not installed" >&2; exit 1; }

# The title's identity never changes after the first install. The workspace may record it in notes/, to catch a change.
footprint="$ws/notes/DEVICE_FOOTPRINT.md"
rsf="$here/package/app.rsf"
rsf_id=$(sed -n 's/^ *UniqueId *: *\(0x[0-9A-Fa-f]*\).*/\1/p' "$rsf")
recorded_id=$(sed -n 's/^\*\*Unique ID:\*\* *`\(0x[0-9A-Fa-f]*\)`.*/\1/p' "$footprint" 2>/dev/null || true)
if [ -z "$rsf_id" ] || { [ -f "$footprint" ] && [ "$rsf_id" != "$recorded_id" ]; }; then
  echo "build-game.sh: UniqueId in app.rsf ('$rsf_id') does not match $footprint ('$recorded_id')" >&2
  exit 1
fi

build="$ws/build/3ds-release"
if [ "$check" = 1 ]; then
  dist="$ws/build/check"
  number=0
  mkdir -p "$dist"
else
  dist="$ws/dist"
  mkdir -p "$dist" "$ws/build/elf"
  number=$(( $(cat "$dist/.buildnum" 2>/dev/null || echo 0) + 1 ))
  echo "$number" > "$dist/.buildnum"
fi
# A failed build must never leave an old CIA looking like a fresh one.
rm -f "$dist/YataiDON.cia" "$dist/YataiDON.cia.tmp" "$dist/BUILD.txt"

git_hash=$(git -C "$repo" rev-parse --short=8 HEAD)
dirty=""
[ -z "$(git -C "$repo" status --porcelain)" ] || { git_hash="$git_hash-dirty"; dirty=" (uncommitted changes)"; }
build_date=$(date +%Y-%m-%d)

python3 "$here/prepare-game.py"
# The game offers the skin that is published now to everyone who has an older one. Without a connection, or while the
# published one is of another format, skin-package.json stands as it is.
mkdir -p "$build"
skin_package="$build/skin-package.json"
python3 - "$here/skin-package.json" "$skin_package" <<'PYTHON'
import json, sys, urllib.request
package = json.load(open(sys.argv[1]))
try:
    with urllib.request.urlopen(package["url"] + "skin.json", timeout=20) as answer:
        published = json.load(answer)
    if published["format"] == package["format"]:
        package |= {"revision": int(published["revision"]), "megabytes": round(int(published["image_size"]) / 1e6)}
    else:
        print("build-game.sh: the published skin is of another format", file=sys.stderr)
except (OSError, ValueError, KeyError) as error:
    print(f"build-game.sh: could not ask for the published skin: {error}", file=sys.stderr)
json.dump(package, open(sys.argv[2], "w"), indent=2)
PYTHON
cmake -S "$here" -B "$build" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/cmake/3DS.cmake" -DCMAKE_BUILD_TYPE=Release \
  -DYATAIDON_SKIN_PACKAGE="$skin_package" \
  -DYATAIDON_BUILD_NUMBER="$number" -DYATAIDON_GIT_HASH="$git_hash" -DYATAIDON_BUILD_DATE="$build_date" \
  >"$build.configure.log" 2>&1 \
  || { cat "$build.configure.log" >&2; exit 1; }
# BUILD_KEEP_GOING=1 lists every compile error in one run instead of stopping at the first.
cmake --build "$build" --parallel "${BUILD_JOBS:-8}" ${BUILD_KEEP_GOING:+-- -k 0}
label=$(cat "$build/build-label.txt")
# The skins go in only with YATAIDON_CONTENT=skin. Without them the first start downloads them.
content=${YATAIDON_CONTENT:-none}
bake=${YATAIDON_BAKE:-all}
if [ "$content" != none ] && [ ! -e "$ws/skins-src" ] && [ -d "$repo/Skins" ]; then
  ln -s "$repo/Skins" "$ws/skins-src"
fi
python3 "$here/tools/stage_content.py" --workspace "$ws" --romfs "$build/romfs" --content "$content" --bake "$bake" \
  --skins "${YATAIDON_SKINS:-default}"
# No home network's address and no private folder may go into the program.
arm-none-eabi-strip -o "$build/shipped.elf" "$build/YataiDON.elf"
private='(^|[^0-9.])(192\.168|169\.254|10\.[0-9]{1,3}|172\.(1[6-9]|2[0-9]|3[01]))(\.[0-9]{1,3}){2}([^0-9.]|$)'
# Into a file first: with pipefail, a grep -q that finds something ends the pipe early and counts as nothing found.
arm-none-eabi-strings -a "$build/shipped.elf" >"$build/shipped.txt"
[ -s "$build/shipped.txt" ] || { echo "build-game.sh: no text found in the program: nothing was checked" >&2; exit 1; }
if grep -Eq -e "$private" "$build/shipped.txt" ||
  { [ "${HOME:-/}" != / ] && grep -Fq -e "${HOME%/}/" "$build/shipped.txt"; }; then
  echo "build-game.sh: the program carries a home network's address or a folder of this machine" >&2
  exit 1
fi

pkg="$build/package"
mkdir -p "$pkg"
pycgfx="$ws/tools/src/pycgfx"
[ -d "$pycgfx" ] || pycgfx="$here/vendor/host-tools/pycgfx"
banner_args=(-i "$here/package/banner.png")
jingle="$here/package/silence.wav"
# A banner whose texture starts 32 or 48 bytes past a multiple of 64 freezes the Home Menu when its icon is selected
# (skyfloogle/pycgfx issue 2); make_banner_cgfx.py puts it on a multiple of 128, and cgfx_check.py looks again.
# YATAIDON_3D_BANNER=0 builds the flat one, YATAIDON_JINGLE=0 leaves the jingle out.
if [ "${YATAIDON_3D_BANNER:-1}" != 1 ]; then
  :
elif [ -f "$pycgfx/main.py" ]; then
  python3 "$here/tools/make_banner_model.py" "$here/../../docs/logo.png" "$pkg/banner.gltf" >/dev/null &&
    python3 "$here/tools/make_banner_cgfx.py" "$pycgfx" "$pkg/banner.gltf" "$pkg/banner.cgfx" \
      >"$pkg/pycgfx.log" 2>&1 &&
    ! grep -q WARNING "$pkg/pycgfx.log" && python3 "$here/tools/cgfx_check.py" "$pkg/banner.cgfx" &&
    banner_args=(-ci "$pkg/banner.cgfx") ||
    echo "build-game.sh: the 3D banner could not be made (see $pkg/pycgfx.log); flat banner" >&2
else
  echo "build-game.sh: no pycgfx (build-host-tools.sh fetches it); flat banner" >&2
fi
oni_open="$ws/skins-src/PyTaikoGreen/Sounds/song_select/oni_open.ogg"
if [ "${YATAIDON_JINGLE:-1}" != 1 ]; then
  : # silence
elif [ -f "$oni_open" ] && command -v ffmpeg >/dev/null; then
  # The Home Menu plays at most 3 s of a banner's sound, stereo, 16-bit. Whole blocks of 800 frames, so that both
  # channels' samples start on a multiple of 32 bytes in the CWAV.
  ffmpeg -v error -y -i "$oni_open" -t 2.9 \
    -af aformat=sample_fmts=s16:sample_rates=32000:channel_layouts=stereo,asetnsamples=n=800:p=1 "$pkg/jingle.wav" && jingle="$pkg/jingle.wav"
else
  echo "build-game.sh: no oni_open.ogg or no ffmpeg; silent banner" >&2
fi
bannertool makebanner "${banner_args[@]}" -a "$jingle" -o "$pkg/banner.bnr" >/dev/null
python3 "$here/tools/cgfx_check.py" "$pkg/banner.bnr"
# The name has no version: the Activity Log and the friends list keep the one they saw first.
bannertool makesmdh -s "YataiDON" -l "YataiDON" -p "Yonokid" -i "$here/package/icon.png" \
  -o "$pkg/icon.icn" >/dev/null

makerom -f cia -o "$dist/YataiDON.cia.tmp" -rsf "$rsf" -target t -elf "$build/YataiDON.elf" \
  -icon "$pkg/icon.icn" -banner "$pkg/banner.bnr" -exefslogo -ver "$number" -DAPP_ROMFS="$build/romfs"
mv "$dist/YataiDON.cia.tmp" "$dist/YataiDON.cia"
[ "$check" = 1 ] || cp "$build/YataiDON.elf" "$ws/build/elf/YataiDON-b$(printf '%03d' "$number").elf"

size=$(($(wc -c <"$dist/YataiDON.cia")))
sha=$(python3 -c 'import hashlib, sys; print(hashlib.file_digest(open(sys.argv[1], "rb"), "sha256").hexdigest())' \
  "$dist/YataiDON.cia")
{
  echo "$label"
  echo "build:   $number"
  echo "commit:  $git_hash$dirty"
  echo "date:    $(date '+%Y-%m-%d %H:%M:%S')"
  echo "size:    $size bytes"
  echo "sha256:  $sha"
  echo "online:  $(sed -n 's/^-- Online client: //p' "$build.configure.log")"
  echo "content: $content"
  [ "$content" != none ] || echo "skin:    downloaded, $(tr -d ' \n{}"' <"$skin_package")"
  [ "$content" = none ] || { [ "$bake" = all ] && echo "skin:    full" || echo "skin:    lite ($bake)"; }
  [ "$content" = none ] || echo "skins:   $(cd "$build/romfs/Skins" && echo *)"
  echo "changed: ${note:-(not said)}"
} > "$dist/BUILD.txt"

echo
echo "$label"
echo "  $dist/YataiDON.cia"
echo "  $size bytes   sha256 $sha"
echo "  commit $git_hash$dirty"
