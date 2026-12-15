#!/bin/bash
# Makes the Virtualization.framework VM service on the system volume load libvzunmap.dylib
# (interpose/) and blesses a new boot snapshot. Starts from the original binary, saved once
# per macOS build; restore.sh puts that original back. Requires SIP, authenticated root and AMFI to be disabled (see README).
set -euo pipefail

REL=System/Library/Frameworks/Virtualization.framework/Versions/A/XPCServices/com.apple.Virtualization.VirtualMachine.xpc/Contents/MacOS/com.apple.Virtualization.VirtualMachine
HERE=$(cd "$(dirname "$0")" && pwd)
MNT=/private/var/tmp/vz-madv-free-mnt
BUILD=$(sw_vers -buildVersion)
DIR="/Library/Application Support/virtualization-madv-free"
BACKUP="$DIR/$BUILD"
DYLIB="$DIR/libvzunmap.dylib"
ARCH=$(uname -m)

die() { echo "error: $*" >&2; exit 1; }

[ "$(id -u)" = 0 ] || die "run with sudo"
grep -qi "status: disabled" <<< "$(csrutil status)" || die "SIP is enabled (csrutil disable in Recovery)"
grep -qi "status: disabled" <<< "$(csrutil authenticated-root status)" ||
    die "authenticated root is enabled (csrutil authenticated-root disable in Recovery)"
ARGS=$(nvram boot-args 2>/dev/null | cut -f2- || true)
[[ "$ARGS" == *amfi_get_out_of_my_way=1* ]] || die "boot-args lacks amfi_get_out_of_my_way=1"
if [ "$ARCH" = arm64 ] && [[ "$ARGS" != *-arm64e_preview_abi* ]]; then
    die "boot-args lacks -arm64e_preview_abi (needed to run a re-signed arm64e binary)"
fi
xcrun -f clang >/dev/null 2>&1 || die "install Xcode Command Line Tools (xcode-select --install)"

# The root file system is a snapshot of the system volume: mount the volume itself.
SNAP=$(diskutil info / | awk '/Device Node:/ {print $3}')
DEV=${SNAP%s[0-9]*}
[ "$DEV" != "$SNAP" ] || die "/ is not a snapshot ($SNAP)"
mkdir -p "$MNT"
grep -q " on $MNT " <<< "$(mount)" || mount -o nobrowse -t apfs "$DEV" "$MNT"
TARGET="$MNT/$REL"
[ -f "$TARGET" ] || die "$TARGET not found"

# Keep the original once per macOS build.
mkdir -p "$BACKUP"
[ -f "$BACKUP/com.apple.Virtualization.VirtualMachine" ] ||
    cp -p "$TARGET" "$BACKUP/com.apple.Virtualization.VirtualMachine"
SRC="$BACKUP/com.apple.Virtualization.VirtualMachine"

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
/usr/bin/python3 "$HERE/add_dylib.py" "$SRC" "$TMP/vm" "$DYLIB"
codesign -d --entitlements - --xml "$SRC" > "$TMP/entitlements.plist"
/usr/libexec/PlistBuddy -c "Add :com.apple.security.cs.disable-library-validation bool true" "$TMP/entitlements.plist"
codesign -f -s - --options runtime --entitlements "$TMP/entitlements.plist" "$TMP/vm"
codesign -v "$TMP/vm"

"$HERE/interpose/build.sh" "$TMP/libvzunmap.dylib"
install -o root -g wheel -m 755 "$TMP/libvzunmap.dylib" "$DYLIB"
install -o root -g wheel -m 755 "$TMP/vm" "$TARGET"
if [ "$ARCH" = arm64 ]; then
    bless --mount "$MNT" --bootefi --create-snapshot
else
    bless --folder "$MNT/System/Library/CoreServices" --bootefi --create-snapshot
fi
echo "Patched. Reboot to boot the new snapshot. Original saved in $BACKUP."
echo "Later changes to libvzunmap.dylib need no reboot: run update.sh, then restart the VM."
