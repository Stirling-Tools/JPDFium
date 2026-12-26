// jpdfium_pixel_ops.h - Internal pixel hot-path helpers shared with tests.
//
// Kept header-only so the native reference tests can compile the exact SIMD
// and scalar paths without exporting any new public C ABI symbols.

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__ARM_NEON) || defined(__aarch64__)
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

#if defined(__ARM_NEON) || defined(__aarch64__)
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
#if defined(__ARM_NEON) || defined(__aarch64__)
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
#if defined(__ARM_NEON) || defined(__aarch64__)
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

#if defined(__ARM_NEON) || defined(__aarch64__)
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

}  // namespace jpdfium_pixel_ops
