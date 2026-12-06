#!/bin/bash

# YataiDON Debug Build Script
# Builds the project in Debug mode with sanitizers and copies the executable to root

set -e  # Exit on error

echo "Building YataiDON (Debug)..."
echo ""

# Clean and build
rm -rf build
find .cmake-deps -maxdepth 1 -name '*-subbuild' -type d -exec rm -rf {} + 2>/dev/null || true
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -G Ninja \
  $(command -v ccache &>/dev/null && echo "-DCMAKE_CXX_COMPILER_LAUNCHER=ccache")
cmake --build build -j"${JOBS:-$(( $(getconf _NPROCESSORS_ONLN) / 2 ))}"

# Copy executable to root directory
if [ -f build/bin/YataiDON ]; then
    echo ""
    echo "Copying executable to root directory..."
    cp build/bin/YataiDON ./YataiDON
    chmod +x ./YataiDON
    echo "Build complete! Executable is ready at ./YataiDON"
else
    echo "Error: Executable not found at build/bin/YataiDON"
    exit 1
fi
