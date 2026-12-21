#!/bin/bash

# YataiDON Fast Rebuild Script
# Rebuilds without cleaning or reconfiguring and copies the executable to root.

set -e  # Exit on error

source "$(dirname "$0")/tools/build-common.sh"
yd_parse_args "" "$@"

echo "Building YataiDON (Rebuild)..."
echo ""

if [ ! -f build/build.ninja ]; then
    echo "Error: build/ is not configured; run ./build_release.sh or ./build_debug.sh first"
    exit 1
fi
yd_build
yd_copy_binary
yd_skin_checksums
