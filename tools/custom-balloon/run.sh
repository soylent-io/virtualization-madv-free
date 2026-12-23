#!/bin/bash
# Builds and runs the custom balloon test. Needs `container` (for the Alpine guest files) and AMFI off.
# usage: run.sh KERNEL none|reusable|free|builtin [PRESSURE_MIB]
set -euo pipefail
[ $# -ge 2 ] || { echo "usage: $0 KERNEL none|reusable|free|builtin [PRESSURE_MIB]" >&2; exit 2; }
kernel=$1 mode=$2 mib=${3:-512}
src=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
clang -fobjc-arc -framework Foundation -framework Virtualization "$src/cball.m" -o "$tmp/cball"
codesign -f -s - --entitlements "$src/entitlements.plist" "$tmp/cball"
clang -O1 "$src/squeeze.c" -o "$tmp/squeeze"
mkdir "$tmp/rootfs"
container run --rm alpine:3.21 tar c -C / bin lib | tar x -C "$tmp/rootfs"
install -m 755 "$src/init" "$tmp/rootfs/init"
(cd "$tmp/rootfs" && find . | cpio -o -H newc 2>/dev/null | gzip -1 > "$tmp/initrd.gz")
cd "$tmp"
./cball "$kernel" initrd.gz "$mode" "$mib"
