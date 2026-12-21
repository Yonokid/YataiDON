#!/bin/bash

# YataiDON Debug Build Script
# Builds the project in Debug mode with sanitizers and copies the executable to root.
#
#   ./build_debug.sh [--clean] [--clean-deps]
#     --clean       delete build/ first and configure from scratch (downloads are kept)
#     --clean-deps  like --clean, and download every dependency again (.cmake-deps/)
#
# Reruns reuse build/ and .cmake-deps/ and rebuild only what changed.

set -e  # Exit on error

source "$(dirname "$0")/tools/build-common.sh"
yd_parse_args "--clean --clean-deps" "$@"

echo "Building YataiDON (Debug)..."
echo ""

yd_configure Debug
yd_build
yd_copy_binary
