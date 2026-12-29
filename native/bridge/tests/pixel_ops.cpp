// pixel_ops - exact scalar-vs-SIMD reference tests for the pixel hot paths.
//
// Covers unpremulRow (NEON/SSSE3 + scalar tail), swapBgraRow, and the CMYK
// trilinear LUT interpolation. The production helpers live in
// jpdfium_pixel_ops.h so this test compiles the same code the bridge does
// without exporting any new public C ABI symbols.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jpdfium_pixel_ops.h"

namespace {

int g_failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "pixel_ops: FAIL %s\n", what);
        ++g_failures;
    }
}

// Independent scalar reference for unpremul: (v * 255 + a / 2) / a, with the
// same clamp-to-alpha and alpha 0/255 special cases as the production path.
uint8_t RefUnpremulChannel(uint8_t v, uint8_t a) {
    if (a == 0) return 0;
    if (a == 255) return v;
    const uint32_t clamped = v < a ? v : a;
    return static_cast<uint8_t>((clamped * 255u + a / 2u) / a);
}

template <bool Reverse>
void RefUnpremulRow(uint8_t* r, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        uint8_t* p = r + i * 4;
        const uint8_t a = p[3];
        if (a == 255) {
            if constexpr (Reverse) std::swap(p[0], p[2]);
            continue;
        }
        if (a == 0) {
            p[0] = 0;
            p[1] = 0;
            p[2] = 0;
            continue;
        }
        const uint8_t b = RefUnpremulChannel(p[0], a);
        const uint8_t g = RefUnpremulChannel(p[1], a);
        const uint8_t red = RefUnpremulChannel(p[2], a);
        if constexpr (Reverse) {
            p[0] = red;
            p[1] = g;
            p[2] = b;
        } else {
            p[0] = b;
            p[1] = g;
            p[2] = red;
        }
    }
}

void RefSwapBgraRow(uint8_t* r, size_t w) {
    for (size_t i = 0; i < w; ++i) {
        std::swap(r[i * 4], r[i * 4 + 2]);
    }
}

void RefRgbToCmykLut(const uint8_t* lut, int32_t last, float scale, size_t stride_g,
                     size_t stride_r, uint8_t r, uint8_t g, uint8_t b, uint8_t* out) {
    const float fr = static_cast<float>(r) * scale;
    const float fg = static_cast<float>(g) * scale;
    const float fb = static_cast<float>(b) * scale;
    const int32_t r0 = static_cast<int32_t>(fr);
    const int32_t g0 = static_cast<int32_t>(fg);
    const int32_t b0 = static_cast<int32_t>(fb);
    const int32_t r1 = std::min(r0 + 1, last);
    const int32_t g1 = std::min(g0 + 1, last);
    const int32_t b1 = std::min(b0 + 1, last);
    const float dr = fr - static_cast<float>(r0);
    const float dg = fg - static_cast<float>(g0);
    const float db = fb - static_cast<float>(b0);

    const size_t r0off = static_cast<size_t>(r0) * stride_r;
    const size_t r1off = static_cast<size_t>(r1) * stride_r;
    const size_t g0off = static_cast<size_t>(g0) * stride_g;
    const size_t g1off = static_cast<size_t>(g1) * stride_g;
    const size_t b0off = static_cast<size_t>(b0) * 4u;
    const size_t b1off = static_cast<size_t>(b1) * 4u;
    const uint8_t* p000 = lut + r0off + g0off + b0off;
    const uint8_t* p100 = lut + r1off + g0off + b0off;
    const uint8_t* p010 = lut + r0off + g1off + b0off;
    const uint8_t* p110 = lut + r1off + g1off + b0off;
    const uint8_t* p001 = lut + r0off + g0off + b1off;
    const uint8_t* p101 = lut + r1off + g0off + b1off;
    const uint8_t* p011 = lut + r0off + g1off + b1off;
    const uint8_t* p111 = lut + r1off + g1off + b1off;

    for (int32_t c = 0; c < 4; ++c) {
        const float v000 = static_cast<float>(p000[c]);
        const float v100 = static_cast<float>(p100[c]);
        const float v010 = static_cast<float>(p010[c]);
        const float v110 = static_cast<float>(p110[c]);
        const float v001 = static_cast<float>(p001[c]);
        const float v101 = static_cast<float>(p101[c]);
        const float v011 = static_cast<float>(p011[c]);
        const float v111 = static_cast<float>(p111[c]);

        const float v00 = v000 + (v100 - v000) * dr;
        const float v10 = v010 + (v110 - v010) * dr;
        const float v01 = v001 + (v101 - v001) * dr;
        const float v11 = v011 + (v111 - v011) * dr;
        const float v0 = v00 + (v10 - v00) * dg;
        const float v1 = v01 + (v11 - v01) * dg;
        const float value = v0 + (v1 - v0) * db;
        out[c] = static_cast<uint8_t>(std::clamp(static_cast<int32_t>(std::lround(value)), 0, 255));
    }
}

void FillPattern(uint8_t* pixels, size_t count, unsigned seed) {
    for (size_t i = 0; i < count; ++i) {
        const unsigned x = static_cast<unsigned>(i) * 73u + seed * 151u;
        pixels[i * 4 + 0] = static_cast<uint8_t>(x & 0xFFu);
        pixels[i * 4 + 1] = static_cast<uint8_t>((x * 3u + 17u) & 0xFFu);
        pixels[i * 4 + 2] = static_cast<uint8_t>((x * 5u + 41u) & 0xFFu);
        pixels[i * 4 + 3] = static_cast<uint8_t>((x * 7u + 13u) & 0xFFu);
    }
}

void TestUnpremulTable() {
    int mismatches = 0;
    for (uint32_t a = 1; a < 256; ++a) {
        for (uint32_t v = 0; v < 256; ++v) {
            const uint8_t got =
                jpdfium_pixel_ops::unpremulChannel(static_cast<uint8_t>(v), static_cast<uint8_t>(a),
                                                   jpdfium_pixel_ops::kUnpremulScale[a]);
            const uint8_t want =
                RefUnpremulChannel(static_cast<uint8_t>(v), static_cast<uint8_t>(a));
            if (got != want) ++mismatches;
        }
    }
    Check(mismatches == 0, "unpremul reciprocal table matches (v*255+a/2)/a");
}

void TestUnpremulWidths() {
    constexpr size_t kWidths[] = {0, 1, 3, 4, 7, 8, 15, 16, 17, 31, 32, 33, 65};
    constexpr uint8_t kAlphas[] = {0, 1, 127, 128, 254, 255};
    constexpr size_t kMaxOffset = 15;
    constexpr size_t kTailSentinel = 32;
    constexpr uint8_t kSentinel = 0xA5;

    for (size_t width : kWidths) {
        for (size_t offset = 0; offset <= kMaxOffset; ++offset) {
            for (int pattern = 0; pattern < 4; ++pattern) {
                const size_t bytes = width * 4;
                std::vector<uint8_t> storage(offset + bytes + kTailSentinel, kSentinel);
                uint8_t* pixels = storage.data() + offset;
                FillPattern(pixels, width, static_cast<unsigned>(pattern + 1));
                if (pattern == 1) {
                    for (size_t i = 0; i < width; ++i) pixels[i * 4 + 3] = 0;
                } else if (pattern == 2) {
                    for (size_t i = 0; i < width; ++i) pixels[i * 4 + 3] = 255;
                } else if (pattern == 3) {
                    for (size_t i = 0; i < width; ++i) {
                        pixels[i * 4 + 3] = kAlphas[i % (sizeof(kAlphas) / sizeof(kAlphas[0]))];
                    }
                }

                for (bool reverse : {false, true}) {
                    std::vector<uint8_t> got = storage;
                    std::vector<uint8_t> want = storage;
                    uint8_t* got_pixels = got.data() + offset;
                    uint8_t* want_pixels = want.data() + offset;
                    if (reverse) {
                        jpdfium_pixel_ops::unpremulRow<true>(got_pixels, width);
                        RefUnpremulRow<true>(want_pixels, width);
                    } else {
                        jpdfium_pixel_ops::unpremulRow<false>(got_pixels, width);
                        RefUnpremulRow<false>(want_pixels, width);
                    }
                    Check(got == want, "unpremulRow matches scalar reference");
                    bool sentinels_ok = true;
                    for (size_t i = 0; i < offset; ++i) {
                        if (got[i] != kSentinel) sentinels_ok = false;
                    }
                    for (size_t i = offset + bytes; i < got.size(); ++i) {
                        if (got[i] != kSentinel) sentinels_ok = false;
                    }
                    Check(sentinels_ok, "unpremulRow leaves byte-offset sentinels untouched");
                }
            }
        }
    }
}

void TestUnpremulPaddedRows() {
    constexpr size_t kWidths[] = {0, 1, 3, 4, 7, 8, 15, 16, 17, 31, 32, 33, 65};
    constexpr size_t kPads[] = {0, 1, 3, 7, 15};
    constexpr int kHeight = 3;
    constexpr uint8_t kPadSentinel = 0x5A;

    for (size_t width : kWidths) {
        for (size_t pad : kPads) {
            const size_t stride = width * 4 + pad;
            const size_t total = stride * kHeight;
            std::vector<uint8_t> base(total, kPadSentinel);
            for (int row = 0; row < kHeight; ++row) {
                FillPattern(base.data() + static_cast<size_t>(row) * stride, width,
                            static_cast<unsigned>(row + 1));
            }

            for (bool reverse : {false, true}) {
                std::vector<uint8_t> got = base;
                std::vector<uint8_t> want = base;
                jpdfium_pixel_ops::unpremulAndSwapBgraInPlace(got.data(), static_cast<int>(width),
                                                              kHeight, static_cast<int>(stride),
                                                              reverse);
                for (int row = 0; row < kHeight; ++row) {
                    uint8_t* row_pixels = want.data() + static_cast<size_t>(row) * stride;
                    if (reverse) {
                        RefUnpremulRow<true>(row_pixels, width);
                    } else {
                        RefUnpremulRow<false>(row_pixels, width);
                    }
                }
                Check(got == want, "unpremulAndSwapBgraInPlace padded rows match scalar reference");
                bool padding_ok = true;
                for (int row = 0; row < kHeight; ++row) {
                    const size_t start = static_cast<size_t>(row) * stride + width * 4;
                    for (size_t i = start; i < static_cast<size_t>(row + 1) * stride; ++i) {
                        if (got[i] != kPadSentinel) padding_ok = false;
                    }
                }
                Check(padding_ok, "unpremulAndSwapBgraInPlace leaves row padding untouched");
            }
        }
    }
}

void TestUnpremulFullPairSweep() {
    // Every alpha/color pair (256 * 256) through unpremulAndSwapBgraInPlace.
    // A 256-pixel row is a multiple of arm64's 16-pixel SIMD width (scalar on
    // x86); TestUnpremulWidths covers non-multiple scalar tails.
    for (uint32_t a = 0; a < 256; ++a) {
        std::vector<uint8_t> base(static_cast<size_t>(256) * 4);
        for (uint32_t v = 0; v < 256; ++v) {
            base[v * 4 + 0] = static_cast<uint8_t>(v);
            base[v * 4 + 1] = static_cast<uint8_t>(255u - v);
            base[v * 4 + 2] = static_cast<uint8_t>((v * 37u) & 0xFFu);
            base[v * 4 + 3] = static_cast<uint8_t>(a);
        }
        for (bool reverse : {false, true}) {
            std::vector<uint8_t> got = base;
            std::vector<uint8_t> want = base;
            if (reverse) {
                jpdfium_pixel_ops::unpremulRow<true>(got.data(), 256);
                RefUnpremulRow<true>(want.data(), 256);
            } else {
                jpdfium_pixel_ops::unpremulRow<false>(got.data(), 256);
                RefUnpremulRow<false>(want.data(), 256);
            }
            if (got != want) {
                Check(false, "unpremulRow full alpha/color pair sweep");
                return;
            }
        }
    }
    Check(true, "unpremulRow full alpha/color pair sweep");

    // Mixed alpha lanes inside one vector chunk.
    std::vector<uint8_t> base(static_cast<size_t>(256) * 4);
    for (uint32_t i = 0; i < 256; ++i) {
        base[i * 4 + 0] = static_cast<uint8_t>((i * 73u) & 0xFFu);
        base[i * 4 + 1] = static_cast<uint8_t>((i * 29u + 5u) & 0xFFu);
        base[i * 4 + 2] = static_cast<uint8_t>((i * 11u + 200u) & 0xFFu);
        base[i * 4 + 3] = static_cast<uint8_t>(i);
    }
    for (bool reverse : {false, true}) {
        std::vector<uint8_t> got = base;
        std::vector<uint8_t> want = base;
        if (reverse) {
            jpdfium_pixel_ops::unpremulRow<true>(got.data(), 256);
            RefUnpremulRow<true>(want.data(), 256);
        } else {
            jpdfium_pixel_ops::unpremulRow<false>(got.data(), 256);
            RefUnpremulRow<false>(want.data(), 256);
        }
        Check(got == want, "unpremulRow mixed alpha lanes match scalar reference");
    }
}

void TestSwapBgra() {
    constexpr size_t kWidths[] = {0, 1, 2, 3, 4, 5, 7, 8, 15, 16, 17, 31, 32, 33, 65};
    constexpr size_t kMaxOffset = 15;
    constexpr size_t kTailSentinel = 32;
    constexpr uint8_t kSentinel = 0xC3;

    for (size_t width : kWidths) {
        for (size_t offset = 0; offset <= kMaxOffset; ++offset) {
            const size_t bytes = width * 4;
            std::vector<uint8_t> storage(offset + bytes + kTailSentinel, kSentinel);
            uint8_t* pixels = storage.data() + offset;
            FillPattern(pixels, width, static_cast<unsigned>(offset + 1));

            std::vector<uint8_t> got = storage;
            std::vector<uint8_t> want = storage;
            jpdfium_pixel_ops::swapBgraRow(got.data() + offset, width);
            RefSwapBgraRow(want.data() + offset, width);
            Check(got == want, "swapBgraRow matches scalar reference");
            bool sentinels_ok = true;
            for (size_t i = 0; i < offset; ++i) {
                if (got[i] != kSentinel) sentinels_ok = false;
            }
            for (size_t i = offset + bytes; i < got.size(); ++i) {
                if (got[i] != kSentinel) sentinels_ok = false;
            }
            Check(sentinels_ok, "swapBgraRow leaves byte-offset sentinels untouched");
        }
    }

    constexpr size_t kPads[] = {0, 1, 3, 7, 15};
    constexpr int kHeight = 3;
    constexpr uint8_t kPadSentinel = 0x3C;
    for (size_t width : kWidths) {
        for (size_t pad : kPads) {
            const size_t stride = width * 4 + pad;
            std::vector<uint8_t> base(stride * kHeight, kPadSentinel);
            for (int row = 0; row < kHeight; ++row) {
                FillPattern(base.data() + static_cast<size_t>(row) * stride, width,
                            static_cast<unsigned>(row + 1));
            }
            std::vector<uint8_t> got = base;
            std::vector<uint8_t> want = base;
            jpdfium_pixel_ops::bgraToRgbaInPlace(got.data(), static_cast<int>(width), kHeight,
                                                 static_cast<int>(stride));
            for (int row = 0; row < kHeight; ++row) {
                RefSwapBgraRow(want.data() + static_cast<size_t>(row) * stride, width);
            }
            Check(got == want, "bgraToRgbaInPlace padded rows match scalar reference");
            bool padding_ok = true;
            for (int row = 0; row < kHeight; ++row) {
                const size_t start = static_cast<size_t>(row) * stride + width * 4;
                for (size_t i = start; i < static_cast<size_t>(row + 1) * stride; ++i) {
                    if (got[i] != kPadSentinel) padding_ok = false;
                }
            }
            Check(padding_ok, "bgraToRgbaInPlace leaves row padding untouched");
        }
    }
}

void TestCmykLut() {
    constexpr int32_t kGrids[] = {2, 3, 5, 17, 33, 256};
    constexpr uint8_t kAxisValues[] = {0, 1, 2, 127, 128, 253, 254, 255};
    constexpr size_t kOffsets[] = {0, 1, 3, 7, 15};
    constexpr uint8_t kSentinel = 0xE7;

    for (int32_t grid : kGrids) {
        const int32_t last = grid - 1;
        const float scale = static_cast<float>(last) / 255.0f;
        const size_t stride_g = static_cast<size_t>(grid) * 4u;
        const size_t stride_r = static_cast<size_t>(grid) * stride_g;
        const size_t lut_bytes = static_cast<size_t>(grid) * stride_r;

        // Grid 256 is 64 MiB; exercise one unaligned offset there and all
        // offsets on the smaller grids.
        const size_t offset_count = grid == 256 ? 1 : (sizeof(kOffsets) / sizeof(kOffsets[0]));
        for (size_t oi = 0; oi < offset_count; ++oi) {
            const size_t offset = grid == 256 ? 1 : kOffsets[oi];
            std::vector<uint8_t> storage(offset + lut_bytes + 16, kSentinel);
            uint8_t* lut = storage.data() + offset;
            for (size_t i = 0; i < lut_bytes; ++i) {
                lut[i] = static_cast<uint8_t>((i * 37u + (i >> 7) * 91u) & 0xFFu);
            }
            // Pin the corners to extremes so the grid-edge checks hit 0/255.
            lut[0] = 0;
            lut[lut_bytes - 1] = 255;

            std::vector<std::array<uint8_t, 3>> samples;
            samples.reserve(4096);
            for (uint8_t r : kAxisValues) {
                for (uint8_t g : kAxisValues) {
                    for (uint8_t b : kAxisValues) {
                        samples.push_back({r, g, b});
                    }
                }
            }
            for (int32_t k = 0; k <= last; ++k) {
                const int32_t knot = static_cast<int32_t>(
                    std::lround(static_cast<double>(k) * 255.0 / static_cast<double>(last)));
                const uint8_t kv = static_cast<uint8_t>(std::clamp(knot, 0, 255));
                const uint8_t lo = static_cast<uint8_t>(std::max(0, knot - 1));
                const uint8_t hi = static_cast<uint8_t>(std::min(255, knot + 1));
                samples.push_back({kv, kv, kv});
                samples.push_back({kv, 0, 255});
                samples.push_back({0, kv, 255});
                samples.push_back({255, kv, 0});
                samples.push_back({lo, kv, hi});
                samples.push_back({hi, kv, lo});
            }
            for (uint32_t v = 0; v < 256; ++v) {
                samples.push_back(
                    {static_cast<uint8_t>(v), static_cast<uint8_t>(v), static_cast<uint8_t>(v)});
                samples.push_back({static_cast<uint8_t>(v), static_cast<uint8_t>(255u - v),
                                   static_cast<uint8_t>(v)});
            }
            uint32_t state = 0x9E3779B9u;
            for (int i = 0; i < 20000; ++i) {
                state ^= state << 13;
                state ^= state >> 17;
                state ^= state << 5;
                samples.push_back({static_cast<uint8_t>(state & 0xFFu),
                                   static_cast<uint8_t>((state >> 8) & 0xFFu),
                                   static_cast<uint8_t>((state >> 16) & 0xFFu)});
            }

            bool all_match = true;
            for (const auto& s : samples) {
                uint8_t got[4] = {};
                uint8_t want[4] = {};
                jpdfium_pixel_ops::RgbToCmykLut(lut, last, scale, stride_g, stride_r, s[0], s[1],
                                                s[2], got);
                RefRgbToCmykLut(lut, last, scale, stride_g, stride_r, s[0], s[1], s[2], want);
                if (std::memcmp(got, want, sizeof(got)) != 0) {
                    all_match = false;
                    break;
                }
            }
            Check(all_match, "RgbToCmykLut matches scalar reference bit-identically");

            bool sentinels_ok = true;
            for (size_t i = 0; i < offset; ++i) {
                if (storage[i] != kSentinel) sentinels_ok = false;
            }
            for (size_t i = offset + lut_bytes; i < storage.size(); ++i) {
                if (storage[i] != kSentinel) sentinels_ok = false;
            }
            Check(sentinels_ok, "RgbToCmykLut leaves unaligned LUT sentinels untouched");
        }
    }
}

constexpr size_t kWidths[] = {0, 1, 2, 3, 7, 8, 15, 16, 17, 31, 32, 33, 63, 64, 65};
constexpr size_t kOffsets[] = {0, 1, 7, 15};

void TestSwapBgraRowCopy() {
    constexpr size_t kTailSentinel = 32;
    constexpr uint8_t kSentinel = 0xC3;
    for (size_t width : kWidths) {
        for (size_t offset : kOffsets) {
            const size_t bytes = width * 4;
            std::vector<uint8_t> src_storage(offset + bytes + kTailSentinel, kSentinel);
            FillPattern(src_storage.data() + offset, width, static_cast<unsigned>(offset + 1));
            const std::vector<uint8_t> src_original = src_storage;
            std::vector<uint8_t> got(offset + bytes + kTailSentinel, kSentinel);
            std::vector<uint8_t> want(offset + bytes + kTailSentinel, kSentinel);
            for (size_t i = 0; i < width; ++i) {
                const uint8_t* s = src_storage.data() + offset + i * 4;
                uint8_t* d = want.data() + offset + i * 4;
                d[0] = s[2];
                d[1] = s[1];
                d[2] = s[0];
                d[3] = s[3];
            }
            jpdfium_pixel_ops::swapBgraRowCopy(src_storage.data() + offset, got.data() + offset,
                                               width);
            Check(got == want, "swapBgraRowCopy matches scalar reference");
            Check(src_storage == src_original, "swapBgraRowCopy leaves source untouched");
        }
    }
}

void TestHasTransparentPixel() {
    constexpr int kPads[] = {0, 1, 3, 7, 15};
    constexpr uint8_t kBadAlphas[] = {0, 1, 127, 128, 254};
    for (size_t width : kWidths) {
        for (int pad : kPads) {
            const int w = static_cast<int>(width);
            const int h = 3;
            const int stride = w * 4 + pad;
            std::vector<uint8_t> base(static_cast<size_t>(stride) * static_cast<size_t>(h), 0x5A);
            FillPattern(base.data(), width * static_cast<size_t>(h), 7);
            for (size_t i = 0; i < width * static_cast<size_t>(h); ++i) {
                base[i * 4 + 3] = 255;
            }
            // Repack rows to the padded stride.
            std::vector<uint8_t> padded(static_cast<size_t>(stride) * static_cast<size_t>(h), 0x5A);
            for (int y = 0; y < h; ++y) {
                std::memcpy(padded.data() + static_cast<size_t>(y) * stride,
                            base.data() + static_cast<size_t>(y) * width * 4, width * 4);
            }
            Check(!jpdfium_pixel_ops::hasTransparentPixel(padded.data(), w, h, stride),
                  "hasTransparentPixel all-opaque returns false");
            if (w == 0) continue;
            const size_t positions[3] = {0, width / 2, width - 1};
            for (int row : {0, h / 2, h - 1}) {
                for (size_t pos : positions) {
                    for (uint8_t alpha : kBadAlphas) {
                        std::vector<uint8_t> test = padded;
                        test[static_cast<size_t>(row) * stride + pos * 4 + 3] = alpha;
                        Check(jpdfium_pixel_ops::hasTransparentPixel(test.data(), w, h, stride),
                              "hasTransparentPixel detects translucent pixel");
                    }
                }
            }
        }
    }
}

void CheckOpaqueGrayBuffer(const std::vector<uint8_t>& buf, int w, int h, int stride, int bpp,
                           bool hasAlpha, bool want_opaque, bool want_gray, const char* what) {
    bool opaque = !want_opaque;
    bool gray = !want_gray;
    jpdfium_pixel_ops::scanOpaqueAndGray(buf.data(), w, h, stride, bpp, hasAlpha, opaque, gray);
    Check(opaque == want_opaque && gray == want_gray, what);
}

void TestScanOpaqueAndGray() {
    constexpr int kPads[] = {0, 1, 5};
    for (size_t width : kWidths) {
        for (int pad : kPads) {
            const int w = static_cast<int>(width);
            const int h = 3;
            for (int bpp : {3, 4}) {
                const int stride = w * bpp + pad;
                const size_t total = static_cast<size_t>(stride) * static_cast<size_t>(h);
                std::vector<uint8_t> base(total, 0x77);
                for (int y = 0; y < h; ++y) {
                    for (int x = 0; x < w; ++x) {
                        uint8_t* p = base.data() + static_cast<size_t>(y) * stride +
                                     static_cast<size_t>(x) * static_cast<size_t>(bpp);
                        const uint8_t g = static_cast<uint8_t>((x * 37 + y * 13) & 0xFF);
                        p[0] = g;
                        p[1] = g;
                        p[2] = g;
                        if (bpp == 4) p[3] = 255;
                    }
                }
                const bool alpha = bpp == 4;
                CheckOpaqueGrayBuffer(base, w, h, stride, bpp, alpha, true, true,
                                      "scanOpaqueAndGray all gray/opaque");
                if (bpp == 4) {
                    CheckOpaqueGrayBuffer(base, w, h, stride, bpp, false, true, true,
                                          "scanOpaqueAndGray ignores alpha when hasAlpha=false");
                }
                if (w == 0) continue;
                const int xs[3] = {0, w / 2, w - 1};
                for (int y : {0, h / 2, h - 1}) {
                    for (int x : xs) {
                        uint8_t* p = base.data() + static_cast<size_t>(y) * stride +
                                     static_cast<size_t>(x) * static_cast<size_t>(bpp);
                        if (bpp == 4) {
                            const uint8_t orig = p[3];
                            p[3] = 128;
                            CheckOpaqueGrayBuffer(base, w, h, stride, bpp, true, false, true,
                                                  "scanOpaqueAndGray detects alpha");
                            p[3] = orig;
                        }
                        const uint8_t o0 = p[0];
                        const uint8_t o1 = p[1];
                        const uint8_t o2 = p[2];
                        p[0] = static_cast<uint8_t>(o0 + 1);
                        CheckOpaqueGrayBuffer(base, w, h, stride, bpp, alpha, true, false,
                                              "scanOpaqueAndGray detects color");
                        if (bpp == 4) {
                            p[3] = 0;
                            CheckOpaqueGrayBuffer(base, w, h, stride, bpp, true, false, false,
                                                  "scanOpaqueAndGray detects both");
                            p[3] = 255;
                        }
                        p[0] = o0;
                        p[1] = o1;
                        p[2] = o2;
                    }
                }
            }
        }
    }
}

void TestPackRows() {
    constexpr size_t kTailSentinel = 32;
    constexpr uint8_t kSentinel = 0x99;
    for (size_t width : kWidths) {
        for (size_t offset : kOffsets) {
            const size_t src_bytes = width * 4;
            std::vector<uint8_t> src(offset + src_bytes + kTailSentinel, kSentinel);
            FillPattern(src.data() + offset, width, static_cast<unsigned>(offset + 3));

            {
                const size_t out_bytes = width;
                std::vector<uint8_t> got(offset + out_bytes + kTailSentinel, kSentinel);
                std::vector<uint8_t> want(offset + out_bytes + kTailSentinel, kSentinel);
                for (size_t i = 0; i < width; ++i) {
                    want[offset + i] = src[offset + i * 4];
                }
                jpdfium_pixel_ops::packBgraToGrayRow(src.data() + offset, got.data() + offset,
                                                     width);
                Check(got == want, "packBgraToGrayRow matches scalar reference");
            }
            {
                const size_t out_bytes = width * 3;
                std::vector<uint8_t> got(offset + out_bytes + kTailSentinel, kSentinel);
                std::vector<uint8_t> want(offset + out_bytes + kTailSentinel, kSentinel);
                for (size_t i = 0; i < width; ++i) {
                    std::memcpy(want.data() + offset + i * 3, src.data() + offset + i * 4, 3);
                }
                jpdfium_pixel_ops::packBgraToBgrRow(src.data() + offset, got.data() + offset,
                                                    width);
                Check(got == want, "packBgraToBgrRow matches scalar reference");
            }
        }
        for (size_t offset : kOffsets) {
            const size_t src_bytes = width * 3;
            std::vector<uint8_t> src(offset + src_bytes + kTailSentinel, kSentinel);
            for (size_t i = 0; i < src_bytes; ++i) {
                src[offset + i] = static_cast<uint8_t>((i * 53u + 17u) & 0xFFu);
            }
            const size_t out_bytes = width;
            std::vector<uint8_t> got(offset + out_bytes + kTailSentinel, kSentinel);
            std::vector<uint8_t> want(offset + out_bytes + kTailSentinel, kSentinel);
            for (size_t i = 0; i < width; ++i) want[offset + i] = src[offset + i * 3];
            jpdfium_pixel_ops::packBgrToGrayRow(src.data() + offset, got.data() + offset, width);
            Check(got == want, "packBgrToGrayRow matches scalar reference");
        }
    }
}

void TestBilevelGray() {
    constexpr uint8_t kNonBilevel[] = {1, 127, 128, 254};
    for (size_t n : kWidths) {
        std::vector<uint8_t> data(n);
        for (size_t i = 0; i < n; ++i) data[i] = (i & 1u) ? 255 : 0;
        Check(jpdfium_pixel_ops::isBilevelGray(data.data(), n), "isBilevelGray accepts 0/255 data");
        if (n == 0) continue;
        const size_t positions[3] = {0, n / 2, n - 1};
        for (size_t pos : positions) {
            for (uint8_t bad : kNonBilevel) {
                std::vector<uint8_t> test = data;
                test[pos] = bad;
                Check(!jpdfium_pixel_ops::isBilevelGray(test.data(), n),
                      "isBilevelGray rejects non-bilevel byte");
            }
        }
    }
    std::vector<uint8_t> all_bytes(256);
    for (size_t i = 0; i < 256; ++i) all_bytes[i] = static_cast<uint8_t>(i);
    Check(!jpdfium_pixel_ops::isBilevelGray(all_bytes.data(), all_bytes.size()),
          "isBilevelGray rejects full byte range");
}

void RefPackBilevelRowMsb(const uint8_t* src, uint8_t* dst, size_t w) {
    const size_t out_bytes = (w + 7u) / 8u;
    std::memset(dst, 0, out_bytes);
    for (size_t x = 0; x < w; ++x) {
        if (src[x] != 0) dst[x >> 3] |= static_cast<uint8_t>(0x80u >> (x & 7u));
    }
}

void CheckBilevelPack(const std::vector<uint8_t>& src, size_t w, const char* what) {
    constexpr size_t kTailSentinel = 16;
    constexpr uint8_t kSentinel = 0x55;
    const size_t out_bytes = (w + 7u) / 8u;
    for (size_t offset : {size_t{0}, size_t{1}, size_t{7}}) {
        std::vector<uint8_t> got(offset + out_bytes + kTailSentinel, kSentinel);
        std::vector<uint8_t> want(offset + out_bytes + kTailSentinel, kSentinel);
        RefPackBilevelRowMsb(src.data(), want.data() + offset, w);
        jpdfium_pixel_ops::packBilevelRowMsb(src.data(), got.data() + offset, w);
        Check(got == want, what);
    }
}

void TestPackBilevelRowMsb() {
    for (size_t width : kWidths) {
        std::vector<uint8_t> src(width);
        for (size_t i = 0; i < width; ++i) src[i] = ((i * 7u + 3u) % 5u < 2u) ? 255 : 0;
        CheckBilevelPack(src, width, "packBilevelRowMsb pattern matches scalar reference");
        std::vector<uint8_t> zeros(width, 0);
        CheckBilevelPack(zeros, width, "packBilevelRowMsb all-zero");
        std::vector<uint8_t> ones(width, 255);
        CheckBilevelPack(ones, width, "packBilevelRowMsb all-one");
    }
    for (size_t bit = 0; bit < 16; ++bit) {
        std::vector<uint8_t> src(16, 0);
        src[bit] = 255;
        CheckBilevelPack(src, 16, "packBilevelRowMsb single bit 0..15");
        std::vector<uint8_t> inv(16, 255);
        inv[bit] = 0;
        CheckBilevelPack(inv, 16, "packBilevelRowMsb single clear bit 0..15");
    }
}

void TestAsciiLower() {
    constexpr char kEdge[] = {
        '@', 'A', 'Z', '[', 'a', 'z', 0x7F, static_cast<char>(0x80), static_cast<char>(0xFF),
        '0', 'M', 'm'};
    constexpr size_t kEdgeLen = sizeof(kEdge) / sizeof(kEdge[0]);
    for (size_t len : kWidths) {
        for (size_t offset : {size_t{0}, size_t{1}, size_t{15}}) {
            constexpr uint8_t kSentinel = 0xA5;
            std::vector<uint8_t> storage(offset + len + 16, kSentinel);
            for (size_t i = 0; i < len; ++i) {
                storage[offset + i] = static_cast<uint8_t>(kEdge[i % kEdgeLen]);
            }
            std::vector<uint8_t> want = storage;
            for (size_t i = 0; i < len; ++i) {
                uint8_t& c = want[offset + i];
                if (c >= 'A' && c <= 'Z') c = static_cast<uint8_t>(c + 0x20u);
            }
            jpdfium_pixel_ops::asciiLowerInPlace(reinterpret_cast<char*>(storage.data() + offset),
                                                 len);
            Check(storage == want, "asciiLowerInPlace matches scalar reference");
        }
    }
    std::vector<uint8_t> all_non_letters = {64, 65, 90, 91, 96, 97, 122, 123, 0x7F, 0x80, 0xFF};
    std::vector<uint8_t> want = all_non_letters;
    for (uint8_t& c : want) {
        if (c >= 'A' && c <= 'Z') c = static_cast<uint8_t>(c + 0x20u);
    }
    jpdfium_pixel_ops::asciiLowerInPlace(reinterpret_cast<char*>(all_non_letters.data()),
                                         all_non_letters.size());
    Check(all_non_letters == want, "asciiLowerInPlace leaves non-ASCII/edge bytes unchanged");
}

void TestFindJsonEscapePos() {
    auto is_special = [](uint8_t c) { return c < 0x20u || c == '"' || c == '\\'; };
    for (size_t len : kWidths) {
        std::string clean(len, 'a');
        Check(jpdfium_pixel_ops::findJsonEscapePos(clean.data(), len) == len,
              "findJsonEscapePos clean string returns len");
        for (size_t pos = 0; pos < len; ++pos) {
            for (uint8_t special :
                 {uint8_t{'"'}, uint8_t{'\\'}, uint8_t{0}, uint8_t{1}, uint8_t{0x1F}}) {
                std::string probe = clean;
                probe[pos] = static_cast<char>(special);
                Check(jpdfium_pixel_ops::findJsonEscapePos(probe.data(), len) == pos,
                      "findJsonEscapePos finds special at position");
            }
        }
    }
    for (uint32_t c = 0; c < 256; ++c) {
        std::string one(1, static_cast<char>(c));
        const size_t got = jpdfium_pixel_ops::findJsonEscapePos(one.data(), 1);
        const size_t want = is_special(static_cast<uint8_t>(c)) ? 0u : 1u;
        Check(got == want, "findJsonEscapePos single-byte classification");
    }
    for (size_t lane = 0; lane < 16; ++lane) {
        for (size_t len : {size_t{16}, size_t{33}, size_t{65}}) {
            std::string probe(len, 'x');
            probe[lane] = '"';
            Check(jpdfium_pixel_ops::findJsonEscapePos(probe.data(), len) == lane,
                  "findJsonEscapePos lane 0..15");
        }
    }
    std::string high = "\x80\xFFzz";
    Check(jpdfium_pixel_ops::findJsonEscapePos(high.data(), high.size()) == high.size(),
          "findJsonEscapePos ignores high bytes");
}

void TestWidenAsciiToUtf16le() {
    constexpr uint16_t kSentinel = 0xBEEF;
    for (size_t len : kWidths) {
        for (size_t offset : {size_t{0}, size_t{1}, size_t{15}}) {
            std::vector<uint8_t> src(offset + len + 16, 0x7F);
            for (size_t i = 0; i < len; ++i) {
                src[offset + i] = static_cast<uint8_t>(i == 0 ? 0x20u : (0x21u + (i % 90u)));
            }
            std::vector<uint16_t> dst(offset + len + 16, kSentinel);
            const size_t n = jpdfium_pixel_ops::widenAsciiToUtf16le(src.data() + offset, len,
                                                                    dst.data() + offset);
            Check(n == len, "widenAsciiToUtf16le widens full ASCII length");
            bool ok = true;
            for (size_t i = 0; i < len; ++i) {
                if (dst[offset + i] != src[offset + i]) ok = false;
            }
            for (size_t i = 0; i < offset; ++i) {
                if (dst[i] != kSentinel) ok = false;
            }
            for (size_t i = offset + len; i < dst.size(); ++i) {
                if (dst[i] != kSentinel) ok = false;
            }
            Check(ok, "widenAsciiToUtf16le pure ASCII + sentinels");
        }
        if (len == 0) continue;
        std::vector<uint8_t> ascii(len, 'q');
        for (size_t pos = 0; pos < len && pos < 16; ++pos) {
            for (uint8_t high : {uint8_t{0x80}, uint8_t{0xC3}, uint8_t{0xFF}}) {
                std::vector<uint8_t> mixed = ascii;
                mixed[pos] = high;
                std::vector<uint16_t> dst(len + 16, kSentinel);
                const size_t n =
                    jpdfium_pixel_ops::widenAsciiToUtf16le(mixed.data(), len, dst.data());
                bool ok = n == pos;
                for (size_t i = 0; i < n; ++i) {
                    if (dst[i] != mixed[i]) ok = false;
                }
                for (size_t i = n; i < dst.size(); ++i) {
                    if (dst[i] != kSentinel) ok = false;
                }
                Check(ok, "widenAsciiToUtf16le stops before non-ASCII");
            }
        }
    }
}

}  // namespace

int main() {
    try {
        TestUnpremulTable();
        TestUnpremulWidths();
        TestUnpremulPaddedRows();
        TestUnpremulFullPairSweep();
        TestSwapBgra();
        TestCmykLut();
        TestSwapBgraRowCopy();
        TestHasTransparentPixel();
        TestScanOpaqueAndGray();
        TestPackRows();
        TestBilevelGray();
        TestPackBilevelRowMsb();
        TestAsciiLower();
        TestFindJsonEscapePos();
        TestWidenAsciiToUtf16le();
        std::printf("pixel_ops: failures=%d\n", g_failures);
        return g_failures == 0 ? 0 : 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "pixel_ops: unexpected exception: %s\n", e.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "pixel_ops: unexpected unknown exception\n");
        return 1;
    }
}
