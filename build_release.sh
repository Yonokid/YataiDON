#!/bin/bash

# YataiDON Release Build Script
# Builds the project in Release mode, copies the executable to root and regenerates
# Skins/*/checksums.sha256.
#
#   ./build_release.sh [--bgfx] [--clean] [--clean-deps]
#     --bgfx        use the bgfx graphics backend instead of raylib
#     --clean       delete build/ first and configure from scratch (downloads are kept)
#     --clean-deps  like --clean, and download every dependency again (.cmake-deps/)
#
# Reruns reuse build/ and .cmake-deps/ and rebuild only what changed. YATAIDON_STATIC_DEPS and
# YATAIDON_FFMPEG_PREFIX are passed on.

set -e  # Exit on error

source "$(dirname "$0")/tools/build-common.sh"
yd_parse_args "--bgfx --clean --clean-deps" "$@"

echo "Building YataiDON (Release, $yd_backend)..."
echo ""

yd_configure Release -DYATAIDON_GFX_BACKEND="$yd_backend" \
  -DYATAIDON_STATIC_DEPS="${YATAIDON_STATIC_DEPS:-OFF}" \
  ${YATAIDON_FFMPEG_PREFIX:+-DYATAIDON_FFMPEG_PREFIX="$YATAIDON_FFMPEG_PREFIX"}
yd_build
yd_copy_binary
yd_skin_checksums
