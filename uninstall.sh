#!/bin/bash
# Boots the last Apple-sealed snapshot again, which drops the patch.
set -euo pipefail
[ "$(id -u)" = 0 ] || { echo "error: run with sudo" >&2; exit 1; }
if [ "$(uname -m)" = arm64 ]; then
    bless --mount / --bootefi --last-sealed-snapshot
else
    bless --folder /System/Library/CoreServices --bootefi --last-sealed-snapshot
fi
echo "Reboot, then re-enable protections in Recovery (see README)."
