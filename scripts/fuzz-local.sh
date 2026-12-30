#!/usr/bin/env bash
# Local fuzz helper: build | run <target> <secs> | replay <target> <files> | minimize main <file>
set -euo pipefail
CALLER_DIR="$PWD"
cd "$(dirname "$0")/.."

TARGET_BIN=""
case "${2:-}" in
  parse)        TARGET_BIN=jpdfium_parse_fuzz ;;
  font)         TARGET_BIN=jpdfium_font_fuzz ;;
  lifecycle)    TARGET_BIN=jpdfium_lifecycle_fuzz ;;
  main)         TARGET_BIN=jpdfium_fuzz ;;
  codec)        TARGET_BIN=jpdfium_codec_fuzz ;;
  stream)       TARGET_BIN=jpdfium_stream_fuzz ;;
  filter)       TARGET_BIN=jpdfium_filter_fuzz ;;
  document_ops) TARGET_BIN=jpdfium_document_ops_fuzz ;;
  redact)       TARGET_BIN=jpdfium_redact_fuzz ;;
  io_cache)     TARGET_BIN=jpdfium_io_cache_fuzz ;;
esac

build() {
  local cxx=""
  if [[ "$(uname)" == "Darwin" ]]; then
    cxx="$(brew --prefix llvm)/bin/clang++"
    export PKG_CONFIG_PATH="/opt/homebrew/opt/icu4c@79/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
  else
    cxx="clang++"
  fi
  local pdfium_dir="${PDFIUM_DIR:-$PWD/native/pdfium}"
  if [[ ! -d "$pdfium_dir/lib" ]]; then
    echo "PDFium prebuilt not found at $pdfium_dir - fetch it first:" >&2
    echo "  bash native/fetch-prebuilt-pdfium.sh darwin-arm64   # macOS" >&2
    echo "  bash native/fetch-prebuilt-pdfium.sh linux-x64     # Linux" >&2
    echo "or point PDFIUM_DIR at an existing pdfium tree." >&2
    exit 1
  fi
  cmake -S native -B native/build-fuzz -G Ninja \
    -DCMAKE_CXX_COMPILER="$cxx" \
    -DJPDFIUM_USE_PDFIUM=ON -DPDFIUM_DIR="$pdfium_dir" \
    -DJPDFIUM_BUILD_FUZZERS=ON -DJPDFIUM_BUILD_TESTS=OFF \
    -DJPDFIUM_SANITIZE=address,undefined \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo
  cmake --build native/build-fuzz --parallel \
    --target jpdfium_fuzz jpdfium_parse_fuzz jpdfium_lifecycle_fuzz jpdfium_codec_fuzz \
    jpdfium_font_fuzz jpdfium_stream_fuzz jpdfium_filter_fuzz \
    jpdfium_document_ops_fuzz jpdfium_redact_fuzz jpdfium_io_cache_fuzz
}

seed_corpus() {
  local dir="${1:-$PWD/native/build-fuzz/corpus}"
  mkdir -p "$dir" "$PWD/native/build-fuzz/artifacts"
  cp -n native/bridge/fuzz/regressions/*.pdf "$dir"/ 2>/dev/null || true
  find jpdfium/src/test/resources/pdfs -name '*.pdf' -size -512k -print0 |
    while IFS= read -r -d '' f; do
      cp -n "$f" "$dir/$(sha256sum < "$f" | cut -c1-16)-$(basename "$f")" 2>/dev/null || true
    done
  # Lifecycle needs JPLF-framed seeds (magic + u32LE len + pdf + opcodes).
  # Generate into a sibling temp dir and publish only on success, so a
  # failed run (e.g. python3 not installed yet) cannot leave an empty
  # corpus dir that later runs mistake for completed seeding.
  if [[ ! -d "$dir-lifecycle" ]] || [[ -z "$(ls -A "$dir-lifecycle" 2>/dev/null)" ]]; then
    local lifecycle_tmp="$dir-lifecycle.tmp.$$"
    rm -rf "$lifecycle_tmp"
    mkdir -p "$lifecycle_tmp"
    python3 - "$lifecycle_tmp" <<'PY'
import glob, os, struct, sys
out = sys.argv[1]
pdfs = [p for p in sorted(glob.glob("jpdfium/src/test/resources/pdfs/**/*.pdf", recursive=True))
        if os.path.getsize(p) < 512 * 1024]
step = max(1, len(pdfs) // 40)
# (opcode, slot) pairs: open slot 0, render it, undersized render,
# progressive start/continue, text, redact mark+commit, save variants,
# page-to-image (invalidates), text on the stale slot, close; then open
# slot 1, strip metadata (invalidates), close. Each sequence opens a page
# before it renders, mutates, or extracts text from it.
tail = bytes([0, 0, 2, 0, 3, 0, 4, 0, 5, 0, 8, 0, 9, 0, 10, 0, 7, 0, 8, 0, 1, 0, 0, 1, 6, 0, 1, 1])
for i in range(0, len(pdfs), step):
    data = open(pdfs[i], "rb").read()
    open(f"{out}/{i//step:04d}.jplf", "wb").write(b"JPLF" + struct.pack("<I", len(data)) + data + tail)
PY
    rm -rf "$dir-lifecycle"
    mv "$lifecycle_tmp" "$dir-lifecycle"
  fi
}

export UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1"
export ASAN_OPTIONS="abort_on_error=1${ASAN_OPTIONS:+:$ASAN_OPTIONS}"

case "${1:-}" in
  build)
    build ;;
  run)
    [[ -n "$TARGET_BIN" ]] || { echo "usage: $0 run <parse|font|lifecycle|main|codec|stream|filter|document_ops|redact|io_cache> [secs]"; exit 2; }
    seed_corpus
    secs="${3:-300}"
    rss=2048
    if [[ "$TARGET_BIN" == jpdfium_lifecycle_fuzz ]]; then
      corpus="$PWD/native/build-fuzz/corpus-lifecycle"
      rss=4096  # PDFium caches retained until library destroy grow worker RSS
    else
      corpus="$PWD/native/build-fuzz/corpus"
    fi
    exec "native/build-fuzz/$TARGET_BIN" \
      -dict=native/bridge/fuzz/pdf.dict -max_len=4194304 -timeout=25 -rss_limit_mb="$rss" \
      -max_total_time="$secs" -print_final_stats=1 \
      -artifact_prefix="$PWD/native/build-fuzz/artifacts/" \
      -jobs=4 -workers=4 "$corpus" ;;
  replay)
    shift
    [[ $# -ge 2 ]] || { echo "usage: $0 replay <parse|font|lifecycle|main> <files...>"; exit 2; }
    # replay takes target as $1 after shift handling in caller is awkward; support:
    #   fuzz-local.sh replay parse file...
    t="${1:-}"; shift
    case "$t" in
      parse) TARGET_BIN=jpdfium_parse_fuzz ;;
      font) TARGET_BIN=jpdfium_font_fuzz ;;
      lifecycle) TARGET_BIN=jpdfium_lifecycle_fuzz ;;
      main) TARGET_BIN=jpdfium_fuzz ;;
      codec) TARGET_BIN=jpdfium_codec_fuzz ;;
      stream) TARGET_BIN=jpdfium_stream_fuzz ;;
      filter) TARGET_BIN=jpdfium_filter_fuzz ;;
      document_ops) TARGET_BIN=jpdfium_document_ops_fuzz ;;
      redact) TARGET_BIN=jpdfium_redact_fuzz ;;
      io_cache) TARGET_BIN=jpdfium_io_cache_fuzz ;;
      *) echo "usage: $0 replay <target> <files...>"; exit 2 ;;
    esac
    for f in "$@"; do
      case "$f" in
        /*) ;;
        *) f="$CALLER_DIR/$f" ;;
      esac
      echo "== $f"
      "native/build-fuzz/$TARGET_BIN" -runs=1 -timeout=60 "$f"
    done ;;
  minimize)
    [[ "$TARGET_BIN" == jpdfium_fuzz || "${2:-}" == main ]] || true
    f="${3:-}"
    [[ -n "$f" ]] || { echo "usage: $0 minimize main <crashfile>"; exit 2; }
    case "$f" in
      /*) ;;
      *) f="$CALLER_DIR/$f" ;;
    esac
    exec native/build-fuzz/jpdfium_fuzz -minimize_crash=1 -runs=100000 "$f" ;;
  *)
    echo "usage: $0 build|run <parse|font|lifecycle|main> [secs]|replay <target> <files...>|minimize main <file>"
    exit 2 ;;
esac
