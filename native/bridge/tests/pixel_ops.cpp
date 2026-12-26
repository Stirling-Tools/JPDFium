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

}  // namespace

int main() {
    TestUnpremulTable();
    TestUnpremulWidths();
    TestUnpremulPaddedRows();
    TestUnpremulFullPairSweep();
    TestSwapBgra();
    TestCmykLut();
    std::printf("pixel_ops: failures=%d\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
