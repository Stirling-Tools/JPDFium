// jpdfium_pixel_ops.h - Internal pixel hot-path helpers shared with tests.
//
// Kept header-only so the native reference tests can compile the exact SIMD
// and scalar paths without exporting any new public C ABI symbols.

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace jpdfium_pixel_ops {

// Exact fixed-point reciprocal table (1 KiB vs 64 KiB runtime-init LUT):
// for all a in 1..255 and v in 0..a, ((v * kUnpremulScale[a] + 32768u) >> 16)
// equals (v * 255 + a / 2) / a bit-for-bit.
inline constexpr std::array<uint32_t, 256> kUnpremulScale = [] {
    std::array<uint32_t, 256> table{};
    for (uint32_t a = 1; a < 256; ++a) {
        table[a] = ((255u << 16) + a - 1u) / a;
    }
    return table;
}();

inline uint8_t unpremulChannel(uint8_t v, uint8_t a, uint32_t scale) {
    const uint32_t clamped = v < a ? v : a;
    return static_cast<uint8_t>((clamped * scale + 32768u) >> 16);
}

#if defined(__aarch64__) || defined(_M_ARM64)
inline uint32x4_t unpremulScaleVec(uint32_t alphas) {
    uint32x4_t v = vdupq_n_u32(0);
    v = vsetq_lane_u32(kUnpremulScale[alphas & 0xFFu], v, 0);
    v = vsetq_lane_u32(kUnpremulScale[(alphas >> 8) & 0xFFu], v, 1);
    v = vsetq_lane_u32(kUnpremulScale[(alphas >> 16) & 0xFFu], v, 2);
    v = vsetq_lane_u32(kUnpremulScale[alphas >> 24], v, 3);
    return v;
}

inline uint8x16_t unpremulChannelNeon16(uint8x16_t v, uint8x16_t a, uint32x4_t s0, uint32x4_t s1,
                                        uint32x4_t s2, uint32x4_t s3) {
    const uint8x16_t clamped = vminq_u8(v, a);
    const uint16x8_t lo16 = vmovl_u8(vget_low_u8(clamped));
    const uint16x8_t hi16 = vmovl_u8(vget_high_u8(clamped));
    const uint32x4_t r0 = vrshrq_n_u32(vmulq_u32(vmovl_u16(vget_low_u16(lo16)), s0), 16);
    const uint32x4_t r1 = vrshrq_n_u32(vmulq_u32(vmovl_u16(vget_high_u16(lo16)), s1), 16);
    const uint32x4_t r2 = vrshrq_n_u32(vmulq_u32(vmovl_u16(vget_low_u16(hi16)), s2), 16);
    const uint32x4_t r3 = vrshrq_n_u32(vmulq_u32(vmovl_u16(vget_high_u16(hi16)), s3), 16);
    const uint16x8_t lo = vcombine_u16(vqmovn_u32(r0), vqmovn_u32(r1));
    const uint16x8_t hi = vcombine_u16(vqmovn_u32(r2), vqmovn_u32(r3));
    return vcombine_u8(vqmovn_u16(lo), vqmovn_u16(hi));
}

inline void unpremulNeon16(uint8x16x4_t& px) {
    const uint8x16_t a = px.val[3];
    const uint64_t alo = vgetq_lane_u64(vreinterpretq_u64_u8(a), 0);
    const uint64_t ahi = vgetq_lane_u64(vreinterpretq_u64_u8(a), 1);
    const uint32x4_t s0 = unpremulScaleVec(static_cast<uint32_t>(alo));
    const uint32x4_t s1 = unpremulScaleVec(static_cast<uint32_t>(alo >> 32));
    const uint32x4_t s2 = unpremulScaleVec(static_cast<uint32_t>(ahi));
    const uint32x4_t s3 = unpremulScaleVec(static_cast<uint32_t>(ahi >> 32));
    px.val[0] = unpremulChannelNeon16(px.val[0], a, s0, s1, s2, s3);
    px.val[1] = unpremulChannelNeon16(px.val[1], a, s0, s1, s2, s3);
    px.val[2] = unpremulChannelNeon16(px.val[2], a, s0, s1, s2, s3);
}
#endif

inline void swapBgraRow(uint8_t* __restrict r, size_t w) {
    size_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
    for (; i + 16 <= w; i += 16) {
        uint8_t* p = r + static_cast<std::ptrdiff_t>(i) * 4;
        uint8x16x4_t pixels = vld4q_u8(p);
        uint8x16_t b = pixels.val[0];
        pixels.val[0] = pixels.val[2];
        pixels.val[2] = b;
        vst4q_u8(p, pixels);
    }
#elif defined(__SSSE3__)
    const __m128i mask = _mm_setr_epi8(2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
    for (; i + 4 <= w; i += 4) {
        uint8_t* p = r + static_cast<std::ptrdiff_t>(i) * 4;
        __m128i px = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
        px = _mm_shuffle_epi8(px, mask);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(p), px);
    }
#endif
    // Unaligned-safe: caller buffers only guarantee byte alignment.
    for (; i < w; ++i) {
        uint8_t* p = r + static_cast<std::ptrdiff_t>(i) * 4;
        uint32_t px = 0;
        std::memcpy(&px, p, sizeof(px));
        uint32_t swapped =
            (px & 0xFF00FF00u) | ((px & 0x00FF0000u) >> 16) | ((px & 0x000000FFu) << 16);
        std::memcpy(p, &swapped, sizeof(swapped));
    }
}

inline void bgraToRgbaInPlace(uint8_t* __restrict buf, int w, int h, int stride) {
    if (w <= 0 || h <= 0) return;
    const size_t width = static_cast<size_t>(w);
    if (static_cast<size_t>(stride) == width * 4u) {
        swapBgraRow(buf, width * static_cast<size_t>(h));
        return;
    }

    for (int row = 0; row < h; ++row) {
        uint8_t* r = buf + static_cast<std::ptrdiff_t>(row) * stride;
        swapBgraRow(r, width);
    }
}

template <bool Reverse>
inline void unpremulRow(uint8_t* __restrict r, size_t count) {
    size_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
    for (; i + 16 <= count; i += 16) {
        uint8_t* p = r + static_cast<std::ptrdiff_t>(i) * 4;
        uint8x16x4_t px = vld4q_u8(p);
        const uint8x16_t a = px.val[3];
        if (vminvq_u8(a) == 255) {
            if constexpr (Reverse) {
                const uint8x16_t b = px.val[0];
                px.val[0] = px.val[2];
                px.val[2] = b;
                vst4q_u8(p, px);
            }
            continue;
        }
        if (vmaxvq_u8(a) == 0) {
            const uint8x16_t zero = vdupq_n_u8(0);
            px.val[0] = zero;
            px.val[1] = zero;
            px.val[2] = zero;
            vst4q_u8(p, px);
            continue;
        }
        unpremulNeon16(px);
        if constexpr (Reverse) {
            const uint8x16_t b = px.val[0];
            px.val[0] = px.val[2];
            px.val[2] = b;
        }
        vst4q_u8(p, px);
    }
#endif
    for (; i < count; ++i) {
        uint8_t* rp = r + static_cast<std::ptrdiff_t>(i) * 4;
        const uint8_t a = rp[3];
        if (a == 255) {
            if constexpr (Reverse) {
                const uint8_t b = rp[0];
                rp[0] = rp[2];
                rp[2] = b;
            }
            continue;
        }
        if (a == 0) {
            rp[0] = 0;
            rp[1] = 0;
            rp[2] = 0;
            continue;
        }
        const uint32_t scale = kUnpremulScale[a];
        const uint8_t b = unpremulChannel(rp[0], a, scale);
        const uint8_t g = unpremulChannel(rp[1], a, scale);
        const uint8_t red = unpremulChannel(rp[2], a, scale);
        if constexpr (Reverse) {
            rp[0] = red;
            rp[1] = g;
            rp[2] = b;
        } else {
            rp[0] = b;
            rp[1] = g;
            rp[2] = red;
        }
    }
}

inline void unpremulAndSwapBgraInPlace(uint8_t* __restrict buf, int w, int h, int stride,
                                       bool reverse_byte_order) {
    if (w <= 0 || h <= 0) return;
    const size_t width = static_cast<size_t>(w);
    if (static_cast<size_t>(stride) == width * 4u) {
        const size_t total = width * static_cast<size_t>(h);
        if (reverse_byte_order) {
            unpremulRow<true>(buf, total);
        } else {
            unpremulRow<false>(buf, total);
        }
        return;
    }

    for (int row = 0; row < h; ++row) {
        uint8_t* r = buf + static_cast<std::ptrdiff_t>(row) * stride;
        if (reverse_byte_order) {
            unpremulRow<true>(r, width);
        } else {
            unpremulRow<false>(r, width);
        }
    }
}

// Trilinear interpolation over the same RGB->CMYK grid the Java vector path
// builds. Keeping the order of operations identical makes an sRGB vector fill
// and an sRGB image pixel quantise to the same ink values.
inline void RgbToCmykLut(const uint8_t* __restrict lut, int32_t last, float scale, size_t stride_g,
                         size_t stride_r, uint8_t r, uint8_t g, uint8_t b,
                         uint8_t* __restrict out) {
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

#if defined(__aarch64__) || defined(_M_ARM64)
    const auto loadCorner = [](const uint8_t* p) {
        uint32_t packed = 0;
        std::memcpy(&packed, p, sizeof(packed));
        const uint8x8_t bytes = vreinterpret_u8_u32(vdup_n_u32(packed));
        return vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(bytes))));
    };
    const float32x4_t v000 = loadCorner(p000);
    const float32x4_t v100 = loadCorner(p100);
    const float32x4_t v010 = loadCorner(p010);
    const float32x4_t v110 = loadCorner(p110);
    const float32x4_t v001 = loadCorner(p001);
    const float32x4_t v101 = loadCorner(p101);
    const float32x4_t v011 = loadCorner(p011);
    const float32x4_t v111 = loadCorner(p111);

    const float32x4_t v00 = vmlaq_n_f32(v000, vsubq_f32(v100, v000), dr);
    const float32x4_t v10 = vmlaq_n_f32(v010, vsubq_f32(v110, v010), dr);
    const float32x4_t v01 = vmlaq_n_f32(v001, vsubq_f32(v101, v001), dr);
    const float32x4_t v11 = vmlaq_n_f32(v011, vsubq_f32(v111, v011), dr);
    const float32x4_t v0 = vmlaq_n_f32(v00, vsubq_f32(v10, v00), dg);
    const float32x4_t v1 = vmlaq_n_f32(v01, vsubq_f32(v11, v01), dg);
    const float32x4_t value = vmlaq_n_f32(v0, vsubq_f32(v1, v0), db);

    // vcvtaq_s32_f32 is ARM64 fcvtas: round-half-away-from-zero, matching
    // std::lround in one instruction. Saturating narrows clamp to 0..255.
    const int32x4_t rounded = vcvtaq_s32_f32(value);
    const uint16x8_t narrowed_wide = vcombine_u16(vqmovun_s32(rounded), vdup_n_u16(0));
    const uint8x8_t narrowed = vqmovn_u16(narrowed_wide);
    const uint32_t packed = vget_lane_u32(vreinterpret_u32_u8(narrowed), 0);
    std::memcpy(out, &packed, sizeof(packed));
#elif defined(__x86_64__) || defined(_M_X64)
    const float dr4[4] = {dr, dr, dr, dr};
    const float dg4[4] = {dg, dg, dg, dg};
    const float db4[4] = {db, db, db, db};
    const auto loadCorner = [](const uint8_t* p) {
        uint32_t packed = 0;
        std::memcpy(&packed, p, sizeof(packed));
        const __m128i bytes = _mm_cvtsi32_si128(static_cast<int>(packed));
        const __m128i zero = _mm_setzero_si128();
        const __m128i lo16 = _mm_unpacklo_epi8(bytes, zero);
        const __m128i lo32 = _mm_unpacklo_epi16(lo16, zero);
        return _mm_cvtepi32_ps(lo32);
    };
    const __m128 v000 = loadCorner(p000);
    const __m128 v100 = loadCorner(p100);
    const __m128 v010 = loadCorner(p010);
    const __m128 v110 = loadCorner(p110);
    const __m128 v001 = loadCorner(p001);
    const __m128 v101 = loadCorner(p101);
    const __m128 v011 = loadCorner(p011);
    const __m128 v111 = loadCorner(p111);
    const __m128 vdr = _mm_loadu_ps(dr4);
    const __m128 vdg = _mm_loadu_ps(dg4);
    const __m128 vdb = _mm_loadu_ps(db4);
    const __m128 v00 = _mm_add_ps(v000, _mm_mul_ps(_mm_sub_ps(v100, v000), vdr));
    const __m128 v10 = _mm_add_ps(v010, _mm_mul_ps(_mm_sub_ps(v110, v010), vdr));
    const __m128 v01 = _mm_add_ps(v001, _mm_mul_ps(_mm_sub_ps(v101, v001), vdr));
    const __m128 v11 = _mm_add_ps(v011, _mm_mul_ps(_mm_sub_ps(v111, v011), vdr));
    const __m128 v0 = _mm_add_ps(v00, _mm_mul_ps(_mm_sub_ps(v10, v00), vdg));
    const __m128 v1 = _mm_add_ps(v01, _mm_mul_ps(_mm_sub_ps(v11, v01), vdg));
    const __m128 value = _mm_add_ps(v0, _mm_mul_ps(_mm_sub_ps(v1, v0), vdb));

    // LUT bytes are non-negative, so trunc(value + 0.5f) matches lround.
    const __m128i rounded = _mm_cvttps_epi32(_mm_add_ps(value, _mm_set1_ps(0.5f)));
    const __m128i zero = _mm_setzero_si128();
    const __m128i i16 = _mm_packs_epi32(rounded, zero);
    const __m128i i8 = _mm_packus_epi16(i16, zero);
    const uint32_t packed = static_cast<uint32_t>(_mm_cvtsi128_si32(i8));
    std::memcpy(out, &packed, sizeof(packed));
#else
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
#endif
}

inline void swapBgraRowCopy(const uint8_t* __restrict src, uint8_t* __restrict dst, size_t count) {
    size_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
    for (; i + 16 <= count; i += 16) {
        const size_t off = i * 4u;
        uint8x16x4_t px = vld4q_u8(src + static_cast<std::ptrdiff_t>(off));
        const uint8x16_t b = px.val[0];
        px.val[0] = px.val[2];
        px.val[2] = b;
        vst4q_u8(dst + static_cast<std::ptrdiff_t>(off), px);
    }
#elif defined(__SSSE3__)
    const __m128i mask = _mm_setr_epi8(2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
    for (; i + 4 <= count; i += 4) {
        const size_t off = i * 4u;
        const __m128i px = _mm_loadu_si128(
            reinterpret_cast<const __m128i*>(src + static_cast<std::ptrdiff_t>(off)));
        const __m128i swapped = _mm_shuffle_epi8(px, mask);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + static_cast<std::ptrdiff_t>(off)),
                         swapped);
    }
#endif
    for (; i < count; ++i) {
        const uint8_t* s = src + static_cast<std::ptrdiff_t>(i) * 4;
        uint8_t* d = dst + static_cast<std::ptrdiff_t>(i) * 4;
        d[0] = s[2];
        d[1] = s[1];
        d[2] = s[0];
        d[3] = s[3];
    }
}

inline bool hasTransparentPixel(const uint8_t* buf, int w, int h, int stride) {
    if (w <= 0 || h <= 0) return false;
    const size_t width = static_cast<size_t>(w);
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = buf + static_cast<std::ptrdiff_t>(y) * stride;
        size_t x = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
        for (; x + 16 <= width; x += 16) {
            const uint8x16x4_t px = vld4q_u8(row + x * 4u);
            if (vminvq_u8(px.val[3]) != 255) return true;
        }
#elif defined(__x86_64__) || defined(_M_X64)
        const __m128i alpha_mask = _mm_set1_epi32(static_cast<int>(0xFF000000u));
        for (; x + 4 <= width; x += 4) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + x * 4u));
            const __m128i alpha = _mm_and_si128(v, alpha_mask);
            if (_mm_movemask_epi8(_mm_cmpeq_epi32(alpha, alpha_mask)) != 0xFFFF) return true;
        }
#endif
        for (; x < width; ++x) {
            if (row[x * 4u + 3u] != 255) return true;
        }
    }
    return false;
}

inline void scanOpaqueAndGray(const uint8_t* buf, int w, int h, int stride, int bpp, bool hasAlpha,
                              bool& opaque, bool& gray) {
    opaque = true;
    gray = true;
    if (w <= 0 || h <= 0) return;
    const size_t width = static_cast<size_t>(w);
    if (bpp == 4) {
        for (int y = 0; y < h; ++y) {
            const uint8_t* row = buf + static_cast<std::ptrdiff_t>(y) * stride;
            size_t x = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
            for (; x + 16 <= width; x += 16) {
                const uint8x16x4_t px = vld4q_u8(row + x * 4u);
                if (hasAlpha && opaque && vminvq_u8(px.val[3]) != 255) opaque = false;
                if (gray) {
                    const uint8x16_t same =
                        vandq_u8(vceqq_u8(px.val[0], px.val[1]), vceqq_u8(px.val[1], px.val[2]));
                    if (vminvq_u8(same) != 255) gray = false;
                }
                if (!opaque && !gray) return;
            }
#elif defined(__x86_64__) || defined(_M_X64)
            const __m128i alpha_mask = _mm_set1_epi32(static_cast<int>(0xFF000000u));
            for (; x + 4 <= width; x += 4) {
                const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + x * 4u));
                if (hasAlpha && opaque) {
                    const __m128i alpha = _mm_and_si128(v, alpha_mask);
                    if (_mm_movemask_epi8(_mm_cmpeq_epi32(alpha, alpha_mask)) != 0xFFFF) {
                        opaque = false;
                    }
                }
                if (gray) {
                    const __m128i g = _mm_srli_epi32(v, 8);
                    const __m128i r = _mm_srli_epi32(v, 16);
                    const __m128i same = _mm_and_si128(_mm_cmpeq_epi8(v, g), _mm_cmpeq_epi8(g, r));
                    if ((_mm_movemask_epi8(same) & 0x1111) != 0x1111) gray = false;
                }
                if (!opaque && !gray) return;
            }
#endif
            for (; x < width; ++x) {
                const uint8_t* p = row + x * 4u;
                if (hasAlpha && p[3] != 255) opaque = false;
                if (p[0] != p[1] || p[1] != p[2]) gray = false;
                if (!opaque && !gray) return;
            }
        }
        return;
    }
    if (bpp == 3) {
        for (int y = 0; y < h; ++y) {
            const uint8_t* row = buf + static_cast<std::ptrdiff_t>(y) * stride;
            size_t x = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
            for (; x + 16 <= width && gray; x += 16) {
                const uint8x16x3_t px = vld3q_u8(row + x * 3u);
                const uint8x16_t same =
                    vandq_u8(vceqq_u8(px.val[0], px.val[1]), vceqq_u8(px.val[1], px.val[2]));
                if (vminvq_u8(same) != 255) gray = false;
            }
#endif
            for (; x < width && gray; ++x) {
                const uint8_t* p = row + x * 3u;
                if (p[0] != p[1] || p[1] != p[2]) gray = false;
            }
            if (!gray) return;
        }
    }
}

inline void packBgraToGrayRow(const uint8_t* __restrict src, uint8_t* __restrict dst, size_t w) {
    size_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
    for (; i + 16 <= w; i += 16) {
        const uint8x16x4_t px = vld4q_u8(src + i * 4u);
        vst1q_u8(dst + i, px.val[0]);
    }
#elif defined(__x86_64__) || defined(_M_X64)
    const __m128i mask = _mm_set1_epi32(0xFF);
    for (; i + 4 <= w; i += 4) {
        const __m128i px = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i * 4u));
        const __m128i bytes = _mm_and_si128(px, mask);
        const __m128i i16 = _mm_packs_epi32(bytes, _mm_setzero_si128());
        const __m128i i8 = _mm_packus_epi16(i16, _mm_setzero_si128());
        const uint32_t packed = static_cast<uint32_t>(_mm_cvtsi128_si32(i8));
        std::memcpy(dst + i, &packed, sizeof(packed));
    }
#endif
    for (; i < w; ++i) dst[i] = src[i * 4u];
}

inline void packBgraToBgrRow(const uint8_t* __restrict src, uint8_t* __restrict dst, size_t w) {
    size_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
    for (; i + 16 <= w; i += 16) {
        const uint8x16x4_t px = vld4q_u8(src + i * 4u);
        uint8x16x3_t out;
        out.val[0] = px.val[0];
        out.val[1] = px.val[1];
        out.val[2] = px.val[2];
        vst3q_u8(dst + i * 3u, out);
    }
#elif defined(__SSSE3__)
    const __m128i mask = _mm_setr_epi8(0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, -1, -1, -1, -1);
    for (; i + 4 <= w; i += 4) {
        const __m128i px = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i * 4u));
        const __m128i packed = _mm_shuffle_epi8(px, mask);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(dst + i * 3u), packed);
        const uint32_t tail = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_srli_si128(packed, 8)));
        std::memcpy(dst + i * 3u + 8, &tail, sizeof(tail));
    }
#endif
    for (; i < w; ++i) {
        std::memcpy(dst + i * 3u, src + i * 4u, 3);
    }
}

inline void packBgrToGrayRow(const uint8_t* __restrict src, uint8_t* __restrict dst, size_t w) {
    size_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
    for (; i + 16 <= w; i += 16) {
        const uint8x16x3_t px = vld3q_u8(src + i * 3u);
        vst1q_u8(dst + i, px.val[0]);
    }
#endif
    for (; i < w; ++i) dst[i] = src[i * 3u];
}

inline bool isBilevelGray(const uint8_t* data, size_t n) {
    size_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
    for (; i + 16 <= n; i += 16) {
        const uint8x16_t v = vld1q_u8(data + i);
        const uint8x16_t is_bw = vorrq_u8(vceqq_u8(v, vdupq_n_u8(0)), vceqq_u8(v, vdupq_n_u8(255)));
        if (vminvq_u8(is_bw) != 255) return false;
    }
#elif defined(__x86_64__) || defined(_M_X64)
    const __m128i zero = _mm_setzero_si128();
    const __m128i ones = _mm_set1_epi8(-1);
    for (; i + 16 <= n; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
        const __m128i is_bw = _mm_or_si128(_mm_cmpeq_epi8(v, zero), _mm_cmpeq_epi8(v, ones));
        if (_mm_movemask_epi8(is_bw) != 0xFFFF) return false;
    }
#endif
    for (; i < n; ++i) {
        if (data[i] != 0 && data[i] != 255) return false;
    }
    return true;
}

inline constexpr std::array<uint8_t, 16> kNibbleReverse = {0, 8, 4, 12, 2, 10, 6, 14,
                                                           1, 9, 5, 13, 3, 11, 7, 15};

inline void packBilevelRowMsb(const uint8_t* __restrict src, uint8_t* __restrict dst, size_t w) {
    size_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
    static constexpr uint8_t kWeights[16] = {128, 64, 32, 16, 8, 4, 2, 1,
                                             128, 64, 32, 16, 8, 4, 2, 1};
    const uint8x16_t weights = vld1q_u8(kWeights);
    const uint8x16_t zero = vdupq_n_u8(0);
    for (; i + 16 <= w; i += 16) {
        const uint8x16_t v = vld1q_u8(src + i);
        const uint8x16_t nz = vcgtq_u8(v, zero);
        const uint8x16_t weighted = vandq_u8(nz, weights);
        dst[i >> 3] = vaddv_u8(vget_low_u8(weighted));
        dst[(i >> 3) + 1] = vaddv_u8(vget_high_u8(weighted));
    }
#elif defined(__x86_64__) || defined(_M_X64)
    const __m128i zero = _mm_setzero_si128();
    for (; i + 16 <= w; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
        const uint32_t mask =
            static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, zero)) ^ 0xFFFF);
        const uint8_t lo = static_cast<uint8_t>(mask & 0xFFu);
        const uint8_t hi = static_cast<uint8_t>((mask >> 8) & 0xFFu);
        dst[i >> 3] =
            static_cast<uint8_t>((kNibbleReverse[lo & 0x0Fu] << 4) | kNibbleReverse[lo >> 4]);
        dst[(i >> 3) + 1] =
            static_cast<uint8_t>((kNibbleReverse[hi & 0x0Fu] << 4) | kNibbleReverse[hi >> 4]);
    }
#endif
    const size_t outBytes = (w + 7u) / 8u;
    for (size_t b = i / 8u; b < outBytes; ++b) dst[b] = 0;
    for (; i < w; ++i) {
        if (src[i] != 0) dst[i >> 3] |= static_cast<uint8_t>(0x80u >> (i & 7u));
    }
}

inline void asciiLowerInPlace(char* data, size_t len) {
    auto* p = reinterpret_cast<uint8_t*>(data);
    size_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
    const uint8x16_t a = vdupq_n_u8('A');
    const uint8x16_t lower_bit = vdupq_n_u8(0x20);
    const uint8x16_t limit = vdupq_n_u8(25);
    for (; i + 16 <= len; i += 16) {
        const uint8x16_t v = vld1q_u8(p + i);
        const uint8x16_t upper = vcleq_u8(vsubq_u8(v, a), limit);
        vst1q_u8(p + i, vorrq_u8(v, vandq_u8(upper, lower_bit)));
    }
#elif defined(__x86_64__) || defined(_M_X64)
    const __m128i before_a = _mm_set1_epi8(static_cast<char>('A' - 1));
    const __m128i z = _mm_set1_epi8(static_cast<char>('Z'));
    const __m128i lower_bit = _mm_set1_epi8(0x20);
    for (; i + 16 <= len; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i ge_a = _mm_cmpgt_epi8(v, before_a);
        const __m128i le_z = _mm_andnot_si128(_mm_cmpgt_epi8(v, z), _mm_set1_epi8(-1));
        const __m128i mask = _mm_and_si128(ge_a, le_z);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(p + i),
                         _mm_add_epi8(v, _mm_and_si128(mask, lower_bit)));
    }
#endif
    for (; i < len; ++i) {
        if (p[i] >= 'A' && p[i] <= 'Z') p[i] = static_cast<uint8_t>(p[i] + 0x20u);
    }
}

inline bool isJsonEscapeByte(uint8_t c) {
    return c < 0x20u || c == static_cast<uint8_t>('"') || c == static_cast<uint8_t>('\\');
}

inline size_t findJsonEscapePos(const char* data, size_t len) {
    const auto* p = reinterpret_cast<const uint8_t*>(data);
    size_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
    const uint8x16_t quote = vdupq_n_u8('"');
    const uint8x16_t backslash = vdupq_n_u8('\\');
    const uint8x16_t ctrl = vdupq_n_u8(0x20);
    for (; i + 16 <= len; i += 16) {
        const uint8x16_t v = vld1q_u8(p + i);
        const uint8x16_t combined =
            vorrq_u8(vorrq_u8(vcltq_u8(v, ctrl), vceqq_u8(v, quote)), vceqq_u8(v, backslash));
        const uint64x2_t bits = vreinterpretq_u64_u8(combined);
        const uint64_t lo = vgetq_lane_u64(bits, 0);
        if (lo != 0) return i + static_cast<size_t>(std::countr_zero(lo) / 8);
        const uint64_t hi = vgetq_lane_u64(bits, 1);
        if (hi != 0) return i + 8u + static_cast<size_t>(std::countr_zero(hi) / 8);
    }
#elif defined(__x86_64__) || defined(_M_X64)
    const __m128i zero = _mm_setzero_si128();
    const __m128i ctrl_mask = _mm_set1_epi8(static_cast<char>(0xE0));
    const __m128i quote = _mm_set1_epi8('"');
    const __m128i backslash = _mm_set1_epi8('\\');
    for (; i + 16 <= len; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i is_ctrl = _mm_cmpeq_epi8(_mm_and_si128(v, ctrl_mask), zero);
        const __m128i combined = _mm_or_si128(_mm_or_si128(is_ctrl, _mm_cmpeq_epi8(v, quote)),
                                              _mm_cmpeq_epi8(v, backslash));
        const uint32_t mask = static_cast<uint32_t>(_mm_movemask_epi8(combined)) & 0xFFFFu;
        if (mask != 0) return i + static_cast<size_t>(std::countr_zero(mask));
    }
#endif
    for (; i < len; ++i) {
        if (isJsonEscapeByte(p[i])) return i;
    }
    return len;
}

inline size_t widenAsciiToUtf16le(const uint8_t* __restrict src, size_t len,
                                  uint16_t* __restrict dst) {
    size_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
    for (; i + 16 <= len; i += 16) {
        const uint8x16_t v = vld1q_u8(src + i);
        if (vmaxvq_u8(v) >= 0x80) break;
        vst1q_u16(dst + i, vmovl_u8(vget_low_u8(v)));
        vst1q_u16(dst + i + 8, vmovl_u8(vget_high_u8(v)));
    }
#elif defined(__x86_64__) || defined(_M_X64)
    const __m128i zero = _mm_setzero_si128();
    for (; i + 16 <= len; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
        if ((_mm_movemask_epi8(v) & 0xFFFF) != 0) break;
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), _mm_unpacklo_epi8(v, zero));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i + 8), _mm_unpackhi_epi8(v, zero));
    }
#endif
    for (; i < len && src[i] < 0x80u; ++i) dst[i] = src[i];
    return i;
}

}  // namespace jpdfium_pixel_ops
