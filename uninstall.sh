#!/bin/bash
# Boots the last Apple-sealed snapshot again, which drops the patch.
set -euo pipefail
[ "$(id -u)" = 0 ] || { echo "error: run with sudo" >&2; exit 1; }
bless --mount / --last-sealed-snapshot
echo "Reboot, then re-enable protections in Recovery (see README)."
