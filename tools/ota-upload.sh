#!/usr/bin/env bash
#
# Uploads firmware over the network instead of USB.
#
#   ./tools/ota-upload.sh                  # targets t-dongle-s3.local
#   ./tools/ota-upload.sh 192.168.1.42    # or an explicit address
#
# The OTA password is read straight out of the gitignored include/secrets.h and
# passed to PlatformIO through the environment. It is never printed.
#
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
secrets="$repo_root/include/secrets.h"

if [ ! -f "$secrets" ]; then
  echo "include/secrets.h not found - run ./tools/set-wifi-secrets.sh first." >&2
  exit 1
fi

OTA_PASSWORD="$(sed -n 's/^#define OTA_PASSWORD[[:space:]]*"\(.*\)"[[:space:]]*$/\1/p' "$secrets")"
if [ -z "$OTA_PASSWORD" ]; then
  echo "OTA_PASSWORD missing from include/secrets.h - re-run ./tools/set-wifi-secrets.sh." >&2
  exit 1
fi
export OTA_PASSWORD

target="${1:-t-dongle-s3.local}"
echo "Uploading over the network to ${target} ..."

# PlatformIO invokes espota.py with --debug, which prints its whole options dict
# including the password. espota logs through Python's logging module, which
# writes to stderr, so both streams have to go through the filter. pipefail
# (set above) preserves pio's exit status.
"$HOME/.platformio/penv/bin/pio" run -e ota -t upload --upload-port "$target" 2>&1 \
  | sed "s/'auth': '[^']*'/'auth': '<redacted>'/"
