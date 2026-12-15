#!/usr/bin/env bash
# Provide a pinned local homebrew/core tap on Intel macOS CI runners.
#
# GitHub's macos-15-intel image preinstalls formulae from the last homebrew-core
# commit with x86_64 bottles (Homebrew stopped building Intel bottles on
# 2026-09-02), but does not ship the tap checkout itself. Homebrew 7 defaults
# to the live JSON API, whose current formulae no longer have Intel bottles;
# forcing HOMEBREW_NO_INSTALL_FROM_API=1 without a local tap makes brew clone
# current homebrew-core and/or build Python and CMake from source. Fetch the
# same single snapshot commit the runner image was provisioned from so
# forced-tap installs stay bottled and fast.
set -euo pipefail

if [ "$(uname -s)" != "Darwin" ] || [ "$(uname -m)" != "x86_64" ]; then
  exit 0
fi

BREW="${BREW:-/usr/local/bin/brew}"
if [ ! -x "$BREW" ]; then
  echo "warning: Intel Homebrew not found at $BREW; skipping tap snapshot" >&2
  exit 0
fi

SNAPSHOT_COMMIT="${HOMEBREW_CORE_SNAPSHOT:-9e0071fca71f307d466b49e932a3a418931b1543}"
HOMEBREW_REPO="$(env -u HOMEBREW_NO_INSTALL_FROM_API "$BREW" --repository)"
tap="$HOMEBREW_REPO/Library/Taps/homebrew/homebrew-core"

if [ -d "$tap/.git" ] && [ "$(git -C "$tap" rev-parse HEAD 2>/dev/null || true)" = "$SNAPSHOT_COMMIT" ]; then
  exit 0
fi

echo "Pinning homebrew/core to Intel bottle snapshot $SNAPSHOT_COMMIT"
rm -rf "$tap"
mkdir -p "$(dirname "$tap")"
git init --quiet "$tap"
git -C "$tap" remote add origin https://github.com/Homebrew/homebrew-core
git -C "$tap" fetch --depth 1 --no-tags origin "$SNAPSHOT_COMMIT"
git -C "$tap" checkout --quiet FETCH_HEAD
