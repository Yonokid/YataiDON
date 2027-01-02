#!/usr/bin/env bash
# Builds what devkitPro does not carry, from pinned sources, into platform/3ds/vendor/bin: makerom (packs the CIA) and
# bannertool (Home Menu icon and banner). pycgfx (Python, makes the turning banner) is only fetched. All three are MIT.
# Needs git, make, CMake, Ninja and a C/C++ compiler for this computer.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src="$here/vendor/host-tools"
bin="$here/vendor/bin"
mkdir -p "$src" "$bin"

fetch() { # <name> <repository> <commit>
  if [ "$(git -C "$src/$1" rev-parse HEAD 2>/dev/null)" != "$3" ] || [ ! -d "$src/$1/.git" ]; then
    rm -rf "${src:?}/$1"
    git init -q "$src/$1"
    git -C "$src/$1" fetch -q --depth 1 "https://github.com/$2.git" "$3"
    git -C "$src/$1" checkout -q --detach FETCH_HEAD
  fi
}
fetch Project_CTR 3DSGuy/Project_CTR e8f5f529c54ff9b22a2491a480ffa69206bf7b19                 # makerom v0.19.0
fetch 3ds-bannertool carstene1ns/3ds-bannertool 734d33be79fd3f8c29c6296158f06ac7c5ca9dcb      # 1.2.3
fetch pycgfx skyfloogle/pycgfx 6c2e0cd53a5f4c3265b9aa9a1f30806f8291116e

make -C "$src/Project_CTR/makerom" deps
make -C "$src/Project_CTR/makerom"
cp "$src/Project_CTR/makerom/bin/makerom" "$bin/"

# clang rejects an initialised array of variable length; the length is 1 to 4.
sed -i.orig 's/u8 pad\[padLength\] = {0};/u8 pad[4] = {0};/' "$src/3ds-bannertool/source/3ds/lz11.cpp"
cmake -S "$src/3ds-bannertool" -B "$src/3ds-bannertool/build" -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build "$src/3ds-bannertool/build"
cp "$(find "$src/3ds-bannertool/build" -name bannertool -type f)" "$bin/"
echo "built: $bin/makerom $bin/bannertool"
