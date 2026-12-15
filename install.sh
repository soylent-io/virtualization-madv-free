#!/bin/bash
# Patches the Virtualization.framework VM service on the system volume and blesses a new
# boot snapshot. Requires SIP, authenticated root and AMFI to be disabled (see README).
set -euo pipefail

REL=System/Library/Frameworks/Virtualization.framework/Versions/A/XPCServices/com.apple.Virtualization.VirtualMachine.xpc/Contents/MacOS/com.apple.Virtualization.VirtualMachine
HERE=$(cd "$(dirname "$0")" && pwd)
MNT=/private/var/tmp/vz-madv-free-mnt
BUILD=$(sw_vers -buildVersion)
BACKUP="/Library/Application Support/virtualization-madv-free/$BUILD"
ARCH=$(uname -m)

die() { echo "error: $*" >&2; exit 1; }

[ "$(id -u)" = 0 ] || die "run with sudo"
csrutil status | grep -qi "status: disabled" || die "SIP is enabled (csrutil disable in Recovery)"
csrutil authenticated-root status | grep -qi "status: disabled" ||
    die "authenticated root is enabled (csrutil authenticated-root disable in Recovery)"
ARGS=$(nvram boot-args 2>/dev/null | cut -f2- || true)
[[ "$ARGS" == *amfi_get_out_of_my_way=1* ]] || die "boot-args lacks amfi_get_out_of_my_way=1"
if [ "$ARCH" = arm64 ] && [[ "$ARGS" != *-arm64e_preview_abi* ]]; then
    die "boot-args lacks -arm64e_preview_abi (needed to run a re-signed arm64e binary)"
fi
xcrun -f otool >/dev/null 2>&1 || die "install Xcode Command Line Tools (xcode-select --install)"

# The root file system is a snapshot of the system volume: mount the volume itself.
SNAP=$(diskutil info / | awk '/Device Node:/ {print $3}')
DEV=${SNAP%s[0-9]*}
[ "$DEV" != "$SNAP" ] || die "/ is not a snapshot ($SNAP)"
mkdir -p "$MNT"
mount | grep -q " on $MNT " || mount -o nobrowse -t apfs "$DEV" "$MNT"
TARGET="$MNT/$REL"
[ -f "$TARGET" ] || die "$TARGET not found"

# Keep the original once per macOS build.
mkdir -p "$BACKUP"
[ -f "$BACKUP/com.apple.Virtualization.VirtualMachine" ] ||
    cp -p "$TARGET" "$BACKUP/com.apple.Virtualization.VirtualMachine"
SRC="$BACKUP/com.apple.Virtualization.VirtualMachine"

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
/usr/bin/python3 "$HERE/patch.py" "$SRC" "$TMP/vm"
codesign -d --entitlements - --xml "$SRC" > "$TMP/entitlements.plist"
codesign -f -s - --options runtime --entitlements "$TMP/entitlements.plist" "$TMP/vm"
codesign -v "$TMP/vm"

install -o root -g wheel -m 755 "$TMP/vm" "$TARGET"
if [ "$ARCH" = arm64 ]; then
    bless --mount "$MNT" --bootefi --create-snapshot
else
    bless --folder "$MNT/System/Library/CoreServices" --bootefi --create-snapshot
fi
echo "Patched. Reboot to boot the new snapshot. Original saved in $BACKUP."
