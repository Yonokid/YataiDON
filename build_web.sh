#!/usr/bin/env bash
set -e

EMSDK="${EMSDK:-$HOME/Documents/GitHub/emsdk}"
export PATH="$EMSDK:$EMSDK/upstream/emscripten:$PATH"

BUILD_DIR="build-em"

emcmake cmake -S . -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE="${BUILD_TYPE:-Release}"
cmake --build "$BUILD_DIR" -- -j"${JOBS:-$(( $(getconf _NPROCESSORS_ONLN) / 2 ))}"

cp "$BUILD_DIR/bin/YataiDON.html" "$BUILD_DIR/bin/YataiDON.js" \
   "$BUILD_DIR/bin/YataiDON.wasm" "$BUILD_DIR/bin/YataiDON.data" .

echo "Build complete: YataiDON.html"
