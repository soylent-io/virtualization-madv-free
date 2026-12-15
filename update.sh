#!/bin/bash
# Rebuilds and installs libvzunmap.dylib. VMs started afterwards load the new copy.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
[ "$(id -u)" = 0 ] || { echo "error: run with sudo" >&2; exit 1; }
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
"$HERE/interpose/build.sh" "$TMP/libvzunmap.dylib"
install -o root -g wheel -m 755 "$TMP/libvzunmap.dylib" "/Library/Application Support/virtualization-madv-free/libvzunmap.dylib"
echo "Installed. Restart the VM to load it."
