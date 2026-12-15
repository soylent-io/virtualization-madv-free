#!/bin/bash
# Puts the original VM service binary, saved by install.sh, back on the system volume and
# blesses a new boot snapshot. Protections stay off; uninstall.sh returns to Apple's seal.
set -euo pipefail

REL=System/Library/Frameworks/Virtualization.framework/Versions/A/XPCServices/com.apple.Virtualization.VirtualMachine.xpc/Contents/MacOS/com.apple.Virtualization.VirtualMachine
MNT=/private/var/tmp/vz-madv-free-mnt
SRC="/Library/Application Support/virtualization-madv-free/$(sw_vers -buildVersion)/com.apple.Virtualization.VirtualMachine"

die() { echo "error: $*" >&2; exit 1; }

[ "$(id -u)" = 0 ] || die "run with sudo"
[ -f "$SRC" ] || die "no backup for this macOS build: $SRC"
# A bare copy fails codesign -v (its signature binds the bundle's Info.plist): check the signer.
SIG=$(codesign -dvv "$SRC" 2>&1 || true)
grep -qx "Authority=macOS Software Signing" <<< "$SIG" || die "backup is not signed by Apple: $SRC"

SNAP=$(diskutil info / | awk '/Device Node:/ {print $3}')
DEV=${SNAP%s[0-9]*}
[ "$DEV" != "$SNAP" ] || die "/ is not a snapshot ($SNAP)"
mkdir -p "$MNT"
grep -q " on $MNT " <<< "$(mount)" || mount -o nobrowse -t apfs "$DEV" "$MNT"
TARGET="$MNT/$REL"
[ -f "$TARGET" ] || die "$TARGET not found"

install -o root -g wheel -m 755 "$SRC" "$TARGET"
if [ "$(uname -m)" = arm64 ]; then
    bless --mount "$MNT" --bootefi --create-snapshot
else
    bless --folder "$MNT/System/Library/CoreServices" --bootefi --create-snapshot
fi
echo "Original restored. Reboot to boot the new snapshot."
