#!/usr/bin/env bash
# Fails when a native artifact jar ships no libraries.
#
# The published native jars carry their payload in natives/<platform>/ next to
# the native-libs.txt manifest that NativeLoader reads at runtime. A platform
# whose native build produced nothing still publishes a jar with the licenses
# and two empty manifests, so every consumer on that platform fails to load
# while the release looks healthy. This checks the zip listing only, so it runs
# anywhere without extracting anything.
#
# The musl modules are experimental: release.yml skips them when the Alpine
# PDFium prebuild is missing, so they only warn. Everything else must be real.
#
# Usage: check-natives-jars.sh <jar-or-directory>...
set -euo pipefail

# Platforms that must ship libraries, plus the bridge each one must contain.
# NativeLoader checks for the bridge first and throws NativeNotFoundException
# when it is absent, so a jar without it cannot serve that platform at all.
# It looks the bridge up under the exact name nativeFilename() derives from the
# running host, so the platform's own name is required: a jar that carries
# libjpdfium.so under natives/darwin-*/ passes a loose pattern and still fails
# to load. A jar must also carry the platform its file name names, so a jar
# built for one platform cannot pass on another platform's libraries.
# The platform directories a natives jar can carry, longest first so that
# vips-<platform> matches before the core <platform> it is built on. The file
# name is parsed against this list rather than by stripping a trailing segment,
# which would eat a hyphenated version such as 1.2.1-SNAPSHOT or 1.2.1-rc.1.
KNOWN_PLATFORMS="linux-musl-x64 linux-musl-arm64 vips-linux-x64 vips-linux-arm64
vips-darwin-x64 vips-darwin-arm64 vips-windows-x64 vips-windows-arm64
vips-freebsd-x64
linux-x64 linux-arm64 darwin-x64 darwin-arm64 windows-x64 windows-arm64"
# The awk below matches a native library name (.so, .dylib or .dll, optionally
# versioned) with a regex literal, because passing the pattern through `-v`
# would turn `\.` into a wildcard and count a name like libfooXso as a library.

# The bridge filename NativeLoader looks up for a platform, mirroring
# NativeLoader.nativeFilename(). A platform outside these families (the musl
# modules) has no bridge of its own.
bridge_for() {
  case "$1" in
    darwin-*) printf '%s\n' 'libjpdfium.dylib' ;;
    windows-*) printf '%s\n' 'jpdfium.dll' ;;
    linux-*) printf '%s\n' 'libjpdfium.so' ;;
    *) printf '\n' ;;
  esac
}

if [ "$#" -eq 0 ]; then
  echo "ERROR: pass one or more native jars or directories" >&2
  exit 2
fi

# Prints "<uncompressed size> <entry>" per line.
list_entries() {
  if command -v unzip >/dev/null 2>&1; then
    unzip -l "$1" | awk 'NF >= 4 && $1 ~ /^[0-9]+$/ { print $1, $NF }'
  elif command -v jar >/dev/null 2>&1; then
    jar tvf "$1" | awk 'NF >= 2 && $1 ~ /^[0-9]+$/ { print $1, $NF }'
  else
    echo "ERROR: neither unzip nor jar is available to read the native jars" >&2
    exit 2
  fi
}

# Prints "<payload> <manifest size> <checksum size> <bridge present>" for one
# platform directory, where payload counts non-empty native libraries and the
# bridge counts only when the platform's exact bridge filename is present and
# non-empty too.
summarise() {
  local jar="$1" entries="$2" platform="$3" dir="natives/${3}/" bridge_name
  bridge_name="$(bridge_for "$platform")"
  local summary payload manifest hashes found bundle_flag loose_payload mixed=0
  summary="$(printf '%s\n' "$entries" | awk -v dir="$dir" -v bridge="$bridge_name" '
    index($2, dir) == 1 {
      rest = substr($2, length(dir) + 1)
      if (rest == "") next
      sub(/\r$/, "", rest)
      if (rest == "native-libs.txt")    { manifest = $1; next }
      if (rest == "native-libs.sha256") { hashes = $1; next }
      if (rest == "bundle.xz" && $1 > 0)    { bundle_xz++; next }
      if (rest == "bundle.sizes" && $1 > 0) { bundle_sizes++; next }
      if ($1 > 0 && rest ~ /\.(so|dylib|dll)(\.[0-9]+)*(\.xz)?$/) payload++
      if ($1 > 0 && (rest == bridge || rest == bridge ".xz")) found = 1
    }
    END {
      solid = (bundle_xz == 1 && bundle_sizes == 1) ? 1 : 0
      loose = payload
      if (payload == 0 && solid == 1) payload = 1
      printf "%d %d %d %d %d %d\n", payload, manifest, hashes, found, solid, loose
    }
  ')"
  read -r payload manifest hashes found bundle_flag loose_payload <<< "$summary"
  if [ "$bundle_flag" = "1" ] && [ "$loose_payload" -gt 0 ]; then
    mixed=1
  elif [ "$bundle_flag" = "1" ] && [ "$found" = "0" ]; then
    local sizes_content=""
    if command -v unzip >/dev/null 2>&1; then
      if ! sizes_content="$(unzip -p "$jar" "${dir}bundle.sizes" 2>/dev/null)"; then
        sizes_content=""
      fi
    elif command -v jar >/dev/null 2>&1; then
      local abs_jar tmpdir
      abs_jar="$(cd "$(dirname "$jar")" && pwd)/$(basename "$jar")"
      tmpdir="$(mktemp -d)"
      trap 'rm -rf -- "${tmpdir:-}"' RETURN
      if (cd "$tmpdir" && jar xf "$abs_jar" "${dir}bundle.sizes" >/dev/null 2>&1) && [ -f "$tmpdir/${dir}bundle.sizes" ]; then
        sizes_content="$(cat -- "$tmpdir/${dir}bundle.sizes")"
      fi
    fi
    if [ -n "$sizes_content" ] && printf '%s\n' "$sizes_content" | awk -F '\t' -v b="$bridge_name" '
      NF == 2 && $1 == b {
        sub(/\r$/, "", $2)
        if ($2 !~ /^[0-9]+$/) { invalid = 1; next }
        s = $2
        sub(/^0+/, "", s)
        if (s != "" && (length(s) < 19 || (length(s) == 19 && s <= "9223372036854775807"))) {
          ok = 1
        } else {
          invalid = 1
        }
      }
      END { exit !(ok && !invalid) }
    '; then
      found=1
    fi
  fi
  printf '%d %d %d %d %d\n' "$payload" "$manifest" "$hashes" "$found" "$mixed"
}

JARS=()
for arg in "$@"; do
  if [ -d "$arg" ]; then
    while IFS= read -r jar; do JARS+=("$jar"); done < <(
      find "$arg" -maxdepth 1 -name 'jpdfium-natives-*.jar' | sort
    )
  elif [ -f "$arg" ]; then
    JARS+=("$arg")
  else
    echo "ERROR: $arg is not a file or a directory" >&2
    exit 2
  fi
done
if [ "${#JARS[@]}" -eq 0 ]; then
  echo "ERROR: no jpdfium-natives-*.jar found" >&2
  exit 2
fi

FAILURES=0
WARNINGS=0

for jar in "${JARS[@]}"; do
  name="$(basename -- "$jar")"

  # The platform the file name declares, which the jar must actually carry.
  declared=""
  for candidate in $KNOWN_PLATFORMS; do
    case "$name" in
      "jpdfium-natives-$candidate-"*.jar)
        declared="$candidate"
        break
        ;;
    esac
  done
  if [ -z "$declared" ]; then
    echo "  [FAIL] $name does not name a supported platform"
    FAILURES=$((FAILURES + 1))
    continue
  fi

  entries="$(list_entries "$jar")"
  platforms="$(printf '%s\n' "$entries" |
    sed -n 's#^[0-9]*[[:space:]]\{1,\}natives/\([^/]*\)/.*#\1#p' | sort -u)"

  if [ -z "$platforms" ]; then
    # Nothing under natives/, so the module published without libraries. The
    # musl prebuild is experimental and may legitimately be missing; every
    # other platform is a packaging failure.
    if printf '%s' "$declared" | grep -Eq '^linux-musl-'; then
      echo "  [WARN] $name carries no native libraries (experimental platform)"
      WARNINGS=$((WARNINGS + 1))
    else
      echo "  [FAIL] $name carries no natives/ payload"
      FAILURES=$((FAILURES + 1))
    fi
    continue
  fi

  if ! printf '%s\n' "$platforms" | grep -qxF "$declared"; then
    echo "  [FAIL] $name names $declared but ships no natives/$declared/"
    FAILURES=$((FAILURES + 1))
    continue
  fi

  while IFS= read -r platform; do
    [ -n "$platform" ] || continue
    read -r payload manifest hashes bridge mixed < <(summarise "$jar" "$entries" "$platform")

    # Only the core modules ship the bridge; the vips modules add codecs on
    # top of a core module that already provides it.
    wants_bridge=1
    case "$platform" in vips-*) wants_bridge=0 ;; esac

    if [ "$mixed" != "1" ] && [ "$payload" -gt 0 ] && [ "$manifest" -gt 0 ] && [ "$hashes" -gt 0 ] &&
      { [ "$wants_bridge" -eq 0 ] || [ "$bridge" = "1" ]; }; then
      if [ "$payload" -eq 1 ]; then
        echo "  [ok]   $name ships 1 library for $platform"
      else
        echo "  [ok]   $name ships $payload libraries for $platform"
      fi
      continue
    fi

    detail=""
    if [ "$mixed" = "1" ]; then
      detail="mixed solid bundle and loose libraries"
    elif [ "$payload" -eq 0 ]; then
      detail="no libraries"
    elif [ "$wants_bridge" -eq 1 ] && [ "$bridge" != "1" ]; then
      detail="no bridge library"
    elif [ "$manifest" -eq 0 ]; then
      detail="empty native-libs.txt"
    elif [ "$hashes" -eq 0 ]; then
      detail="empty native-libs.sha256"
    fi

    if printf '%s' "$platform" | grep -Eq '^linux-musl-'; then
      echo "  [WARN] $name: $platform ($detail, experimental platform)"
      WARNINGS=$((WARNINGS + 1))
    else
      echo "  [FAIL] $name: $platform ($detail)"
      FAILURES=$((FAILURES + 1))
    fi
  done <<< "$platforms"
done

echo "Checked ${#JARS[@]} native jar(s): $FAILURES failure(s), $WARNINGS warning(s)."
if [ "$FAILURES" -ne 0 ]; then
  echo "ERROR: a supported platform published a native jar without libraries." >&2
  exit 1
fi
