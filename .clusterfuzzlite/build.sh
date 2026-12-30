#!/bin/bash -eu
# Build every JPDFium libFuzzer target for ClusterFuzzLite.
#
# The root workflow builds the same targets directly; this script exists so
# ClusterFuzzLite can discover, sanitize, and seed them in its own image.

PROJECT_DIR="$SRC/jpdfium"
# ClusterFuzzLite checks the repository out at $SRC/jpdfium. Local smoke tests
# may run this script from the repository itself; use it when the conventional
# path is not the project root.
if [ ! -d "$PROJECT_DIR/native" ]; then
  PROJECT_DIR="$(pwd)"
fi
cd "$PROJECT_DIR"

# ClusterFuzzLite exports OSS-Fuzz's nightly-only -Zsanitizer flags. The
# project pins a stable Rust toolchain for its static library; the C/C++
# bridge and fuzz harness still carry ASan/UBSan.
unset RUSTFLAGS RUSTDOCFLAGS

# OSS-Fuzz builds fuzzers with libc++. Make that explicit for every C++
# dependency built below, so qpdf and pugixml expose std::__1 symbols rather
# than mixing in the image's libstdc++ ABI.
case " ${CXXFLAGS:-} " in
  *" -stdlib=libc++ "*) ;;
  *) export CXXFLAGS="${CXXFLAGS:-} -stdlib=libc++" ;;
esac
export PKG_CONFIG_PATH="/usr/local/lib/pkgconfig:${PKG_CONFIG_PATH:-}"

# Build qpdf 12 with the same libc++ ABI as the bridge in this compile stage.
# Building it in the Dockerfile would use the image's default libstdc++ and
# leave every QPDF symbol unresolved at the fuzzer link.
bash native/build-qpdf-native-crypto.sh

# System pugixml is libstdc++; build the pinned release from source with the
# same libc++ flags before CMake resolves pkg-config.
PUGIXML_TAG=v1.16
PUGIXML_WORK="$(mktemp -d)"
SEED_DIR=""
cleanup() {
  rm -rf "$PUGIXML_WORK"
  if [ -n "$SEED_DIR" ]; then
    rm -rf "$SEED_DIR"
  fi
}
trap cleanup EXIT
git clone --depth 1 -b "$PUGIXML_TAG" https://github.com/zeux/pugixml.git "$PUGIXML_WORK/src"
cmake -S "$PUGIXML_WORK/src" -B "$PUGIXML_WORK/build" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr/local \
  -DBUILD_SHARED_LIBS=OFF \
  -DBUILD_TESTS=OFF \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DCMAKE_CXX_FLAGS="${CXXFLAGS} -fPIC"
cmake --build "$PUGIXML_WORK/build" --parallel
cmake --install "$PUGIXML_WORK/build"
export PKG_CONFIG_PATH="/usr/local/lib/pkgconfig:${PKG_CONFIG_PATH}"

# The prebuilt PDFium fork is checksum-pinned in native/pdfium-checksums.txt.
bash native/fetch-prebuilt-pdfium.sh linux-x64

cmake -S native -B build-fuzz \
  -DCMAKE_C_COMPILER=clang \
  -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DJPDFIUM_USE_PDFIUM=ON \
  -DPDFIUM_DIR="$PROJECT_DIR/native/pdfium" \
  -DJPDFIUM_BUILD_FUZZERS=ON \
  -DJPDFIUM_BUILD_TESTS=OFF \
  -DJPDFIUM_SANITIZE="${SANITIZER:-address}"

read -r -a targets <<< "jpdfium_fuzz jpdfium_parse_fuzz jpdfium_lifecycle_fuzz jpdfium_codec_fuzz jpdfium_font_fuzz jpdfium_stream_fuzz jpdfium_filter_fuzz jpdfium_document_ops_fuzz jpdfium_redact_fuzz jpdfium_io_cache_fuzz"
cmake --build build-fuzz --parallel --target "${targets[@]}"

for target in "${targets[@]}"; do
  test -x "build-fuzz/$target"
  cp "build-fuzz/$target" "$OUT/"
done

# ClusterFuzzLite runs the binaries from $OUT in a runner image that does not
# have qpdf/ICU/HarfBuzz/pcre2/PDFium. Bundle the shared libraries and point
# every binary at its siblings; system C/C++ runtime libraries stay on the
# runner and are not copied.
for target in "${targets[@]}"; do
  ldd "build-fuzz/$target" | while read -r line; do
    case "$line" in
      *"=> /"*)
        dep="${line##*=> }"
        dep="${dep%% (*}"
        case "$(basename "$dep")" in
          libc.so*|libm.so*|libpthread.so*|librt.so*|libdl.so*|libstdc++.so*|libgcc_s.so*|ld-linux*)
            ;;
          *) cp -L "$dep" "$OUT/" 2>/dev/null || true ;;
        esac
        ;;
    esac
  done
done
# Keep absolute $OUT on the rpath for ClusterFuzz's bad-build check, which copies
# a binary to a temp directory before executing it; $ORIGIN covers the runner.
for binary in "$OUT"/jpdfium_fuzz "$OUT"/jpdfium_*_fuzz; do
  [ -x "$binary" ] || continue
  patchelf --set-rpath "\$ORIGIN:$OUT" "$binary"
done
for library in "$OUT"/*.so*; do
  [ -e "$library" ] && patchelf --set-rpath "\$ORIGIN:$OUT" "$library"
done

# Seed PDF-based targets with a bounded, deterministic spread of real PDFs.
# The lifecycle target gets its own JPLF-framed corpus below.
SEED_DIR="$(mktemp -d)"
find jpdfium/src/test/resources/pdfs -name '*.pdf' -size -512k -print0 \
  | sort -z | xargs -0 -I{} cp {} "$SEED_DIR/"
cp native/bridge/fuzz/regressions/*.pdf "$SEED_DIR/" 2>/dev/null || true
for target in jpdfium_fuzz jpdfium_parse_fuzz jpdfium_document_ops_fuzz jpdfium_redact_fuzz; do
  if compgen -G "$SEED_DIR/*.pdf" >/dev/null; then
    (cd "$SEED_DIR" && zip -q -j "$OUT/${target}_seed_corpus.zip" ./*.pdf)
  fi
  cp native/bridge/fuzz/pdf.dict "$OUT/${target}.dict"
done
cp native/bridge/fuzz/pdf.dict "$OUT/jpdfium_lifecycle_fuzz.dict"

# The filter target has a tiny grammar-specific seed set; keep it explicit.
printf '\00087cURD]~>' > "$SEED_DIR/ascii85.seed"
printf '\0064142>' > "$SEED_DIR/asciihex.seed"
printf '\002\002AB\200' > "$SEED_DIR/runlength.seed"
python3 -c 'import sys,zlib; sys.stdout.buffer.write(bytes([5])+zlib.compress(b"AB"))' \
  > "$SEED_DIR/flate.seed"
(cd "$SEED_DIR" && zip -q -j "$OUT/jpdfium_filter_fuzz_seed_corpus.zip" ./*.seed)

# IO cache differential fuzzer seeds cover all 16 mode flag combinations.
IOCACHE_DIR="$SEED_DIR/io_cache"
mkdir -p "$IOCACHE_DIR"
python3 - "$IOCACHE_DIR" <<'PY'
import pathlib, sys
out = pathlib.Path(sys.argv[1])
for mode in range(16):
    ops = bytes([(i * 17) & 0xFF for i in range(64)])
    payload = bytes([(i * 31 + mode) & 0xFF for i in range(4096)])
    (out / f"io_mode_{mode:02d}.bin").write_bytes(bytes([mode, 16, 0, 0]) + ops + payload)
PY
(cd "$IOCACHE_DIR" && zip -q -j "$OUT/jpdfium_io_cache_fuzz_seed_corpus.zip" ./*.bin)

# Codec and stream targets need their own formats; PDF seeds are rejected.
CODEC_DIR="$SEED_DIR/codec"
mkdir -p "$CODEC_DIR"
find jpdfium/src/test/resources/images -type f -size -2M -print0 2>/dev/null \
  | sort -z | xargs -0 -r -I{} cp {} "$CODEC_DIR/" || true
if compgen -G "$CODEC_DIR/*" >/dev/null; then
  (cd "$CODEC_DIR" && zip -q -j "$OUT/jpdfium_codec_fuzz_seed_corpus.zip" ./*)
fi

STREAM_DIR="$SEED_DIR/stream"
mkdir -p "$STREAM_DIR"
find jpdfium/src/main/resources -type f \( -iname '*.icc' -o -iname '*.br' \) -print0 2>/dev/null \
  | xargs -0 -r -I{} cp {} "$STREAM_DIR/" || true
if compgen -G "$STREAM_DIR/*" >/dev/null; then
  (cd "$STREAM_DIR" && zip -q -j "$OUT/jpdfium_stream_fuzz_seed_corpus.zip" ./*)
fi

FONT_DIR="$SEED_DIR/font"
mkdir -p "$FONT_DIR"
FONT_COUNT=0
for root in /usr/share/fonts /usr/local/share/fonts; do
  [ -d "$root" ] || continue
  while IFS= read -r -d '' font; do
    cp "$font" "$FONT_DIR/$(printf '%04d' "$FONT_COUNT").font"
    FONT_COUNT=$((FONT_COUNT + 1))
    [ "$FONT_COUNT" -ge 40 ] && break
  done < <(find "$root" -type f \( -iname '*.ttf' -o -iname '*.otf' -o -iname '*.ttc' \) -size -5M -print0 2>/dev/null | sort -z)
  [ "$FONT_COUNT" -ge 40 ] && break
done
if [ -d "$FONT_DIR" ] && compgen -G "$FONT_DIR/*" >/dev/null; then
  (cd "$FONT_DIR" && zip -q -j "$OUT/jpdfium_font_fuzz_seed_corpus.zip" ./*)
fi

# The lifecycle target consumes JPLF-framed PDFs, not bare PDFs.
python3 - "$SEED_DIR" "$OUT/jpdfium_lifecycle_fuzz_seed_corpus.zip" <<'PY'
import pathlib
import struct
import sys
import zipfile

seed_dir = pathlib.Path(sys.argv[1])
out = pathlib.Path(sys.argv[2])
pdfs = sorted(p for p in seed_dir.glob("*.pdf"))
step = max(1, (len(pdfs) + 39) // 40)
pdfs = pdfs[::step][:40]
if pdfs:
    # Aligned (opcode, slot) pairs matching fuzz.yml: open slot 0, render,
    # undersized render, progressive start/continue, text, redact mark+commit,
    # save variants, page-to-image, stale text check, close, then open slot 1,
    # strip metadata, close.
    tail = (
        b"\x00\x00\x02\x00\x03\x00\x04\x00\x05\x00\x08\x00\x09\x00"
        b"\x0a\x00\x07\x00\x08\x00\x01\x00\x00\x01\x06\x00\x01\x01"
    )
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as archive:
        for index, pdf in enumerate(pdfs):
            data = pdf.read_bytes()
            archive.writestr(f"{index:04d}.jplf", b"JPLF" + struct.pack("<I", len(data)) + data + tail)
PY
