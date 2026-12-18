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

if [ ! -d "$tap/.git" ] || [ "$(git -C "$tap" rev-parse HEAD 2>/dev/null || true)" != "$SNAPSHOT_COMMIT" ]; then
  echo "Pinning homebrew/core to Intel bottle snapshot $SNAPSHOT_COMMIT"
  rm -rf "$tap"
  mkdir -p "$(dirname "$tap")"
  git init --quiet "$tap"
  git -C "$tap" remote add origin https://github.com/Homebrew/homebrew-core
  git -C "$tap" fetch --depth 1 --no-tags origin "$SNAPSHOT_COMMIT"
  git -C "$tap" checkout --quiet FETCH_HEAD
fi

# A few formulae already lost their Intel bottle hashes in the snapshot. The
# runner image pins the previous bottled revision of openssl@3 (3.6.3), so
# mirror that pin here; otherwise brew upgrades/rebuilds it from source and
# relinks over the preinstalled copy (which fails the `brew link` step).
OPENSSL_FORMULA_COMMIT="${HOMEBREW_OPENSSL_SNAPSHOT:-ac0bc95fef0e5aed25b3662f6271020410cfbc3d}"
OPENSSL_FORMULA_SHA256="2df2729c060ea67e06801020f2a700fef3d095319102ac9bb2dc6a9e4fd97154"
OPENSSL_FORMULA_URL="https://raw.githubusercontent.com/Homebrew/homebrew-core/${OPENSSL_FORMULA_COMMIT}/Formula/o/openssl@3.rb"
tmp_formula="${tap}/Formula/o/openssl@3.rb.tmp"
curl -fsSL --retry 3 --retry-delay 3 "$OPENSSL_FORMULA_URL" -o "$tmp_formula"
if command -v sha256sum >/dev/null 2>&1; then
  actual_sha256="$(sha256sum "$tmp_formula" | awk '{print $1}')"
else
  actual_sha256="$(shasum -a 256 "$tmp_formula" | awk '{print $1}')"
fi
if [ "$actual_sha256" != "$OPENSSL_FORMULA_SHA256" ]; then
  echo "ERROR: openssl@3 formula checksum mismatch: $actual_sha256" >&2
  rm -f "$tmp_formula"
  exit 1
fi
mv "$tmp_formula" "${tap}/Formula/o/openssl@3.rb"
