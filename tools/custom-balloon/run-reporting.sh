#!/bin/bash
# Builds and runs the free page reporting test. Needs `container` (for busybox) and AMFI off; `lib` needs
# libvzunmap.dylib installed. usage: run-reporting.sh KERNEL lib|control [PRESSURE_MIB|frag [ORDER [GUEST_MIB]]]
set -euo pipefail
[ $# -ge 2 ] || { echo "usage: $0 KERNEL lib|control [PRESSURE_MIB|frag [ORDER [GUEST_MIB]]]" >&2; exit 2; }
kernel=$1 mode=$2 mib=${3:-0}
src=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
clang -fobjc-arc -Wall -framework Foundation -framework Virtualization "$src/reporting.m" -o "$tmp/reporting"
codesign -f -s - --entitlements "$src/entitlements.plist" "$tmp/reporting"
clang -O1 "$src/squeeze.c" -o "$tmp/squeeze"
mkdir "$tmp/rootfs"
container run --rm alpine:3.21 tar c -C / bin lib | tar x -C "$tmp/rootfs"
install -m 755 "$src/init-reporting" "$tmp/rootfs/init"
(cd "$tmp/rootfs" && find . | cpio -o -H newc 2>/dev/null | gzip -1 > "$tmp/initrd.gz")
cd "$tmp"
./reporting "$kernel" initrd.gz "$mode" "$mib" "${@:4}"
