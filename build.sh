#!/usr/bin/env bash
set -eu
if (set -o pipefail) 2>/dev/null; then
    set -o pipefail
fi

# Build OmegaThreads with built-in C++17 omega_ltl engine and pure-pFaces OpenCL driver

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"

# Configurations
BUILD_TYPE=Release
KERNEL_NAME=omega
CLEAN_BUILD=true

if [ -z "${PFACES_SDK_ROOT:-}" ]; then
    echo "Error: PFACES_SDK_ROOT is not set." >&2
    exit 1
fi

# Remove old build binaries
if [ "$CLEAN_BUILD" = "true" ]; then
    rm -rf "$SCRIPT_DIR/kernel-pack/$KERNEL_NAME.driver"
    rm -rf "$SCRIPT_DIR/build"
fi

# Build C++ driver (clean-room omega_ltl + pure-pFaces OpenCL driver)
cmake -S "$SCRIPT_DIR" -B "$SCRIPT_DIR/build" -DCMAKE_BUILD_TYPE="$BUILD_TYPE"
cmake --build "$SCRIPT_DIR/build" --config "$BUILD_TYPE" --parallel

if [ ! -f "$SCRIPT_DIR/kernel-pack/$KERNEL_NAME.driver" ]; then
    echo "Error: kernel-pack/$KERNEL_NAME.driver was not built." >&2
    exit 1
fi

echo "Build complete: kernel-pack/$KERNEL_NAME.driver"
