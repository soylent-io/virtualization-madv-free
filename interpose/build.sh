#!/bin/bash
# Builds libvzunmap.dylib (x86_64 and arm64e), ad-hoc signed. usage: build.sh OUT
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
xcrun clang -O2 -Wall -arch x86_64 -arch arm64e -dynamiclib -framework Hypervisor \
    -install_name "/Library/Application Support/virtualization-madv-free/libvzunmap.dylib" \
    -o "$1" "$HERE/vzunmap.c"
codesign -f -s - "$1"
