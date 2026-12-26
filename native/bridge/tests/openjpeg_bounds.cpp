#include <openjpeg.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "jpdfium.h"

namespace {

struct VecStream {
    std::vector<uint8_t> bytes;
    size_t pos = 0;
};

OPJ_SIZE_T vec_write(void* buf, OPJ_SIZE_T len, void* userData) {
    auto* vs = static_cast<VecStream*>(userData);
    const auto* src = static_cast<const uint8_t*>(buf);
    const size_t end = vs->pos + static_cast<size_t>(len);
    if (end > vs->bytes.size()) vs->bytes.resize(end);
    std::memcpy(vs->bytes.data() + vs->pos, src, static_cast<size_t>(len));
    vs->pos = end;
    return len;
}

OPJ_OFF_T vec_skip(OPJ_OFF_T bytes, void* userData) {
    auto* vs = static_cast<VecStream*>(userData);
    if (bytes < 0 && vs->pos < static_cast<size_t>(-bytes)) {
        vs->pos = 0;
    } else {
        vs->pos += static_cast<size_t>(bytes);
    }
    if (vs->pos > vs->bytes.size()) vs->bytes.resize(vs->pos, 0);
    return bytes;
}

OPJ_BOOL vec_seek(OPJ_OFF_T bytes, void* userData) {
    auto* vs = static_cast<VecStream*>(userData);
    if (bytes < 0) return OPJ_FALSE;
    const auto pos = static_cast<size_t>(bytes);
    if (pos > vs->bytes.size()) vs->bytes.resize(pos, 0);
    vs->pos = pos;
    return OPJ_TRUE;
}

std::vector<uint8_t> encode_j2k(int width, int height, bool subsampled) {
    std::array<opj_image_cmptparm_t, 3> params{};
    for (int c = 0; c < 3; ++c) {
        const OPJ_UINT32 sub = (subsampled && c > 0) ? 2u : 1u;
        params[static_cast<size_t>(c)].dx = sub;
        params[static_cast<size_t>(c)].dy = sub;
        params[static_cast<size_t>(c)].w = static_cast<OPJ_UINT32>(width) / sub;
        params[static_cast<size_t>(c)].h = static_cast<OPJ_UINT32>(height) / sub;
        params[static_cast<size_t>(c)].prec = 8;
        params[static_cast<size_t>(c)].sgnd = 0;
    }
    opj_image_t* img = opj_image_create(3, params.data(), OPJ_CLRSPC_SRGB);
    if (!img) std::abort();
    img->x0 = 0;
    img->y0 = 0;
    img->x1 = static_cast<OPJ_UINT32>(width);
    img->y1 = static_cast<OPJ_UINT32>(height);

    for (int c = 0; c < 3; ++c) {
        const size_t n =
            static_cast<size_t>(img->comps[c].w) * static_cast<size_t>(img->comps[c].h);
        for (size_t i = 0; i < n; ++i) {
            img->comps[c].data[i] = static_cast<OPJ_INT32>((c * 50 + i * 7) & 0xFF);
        }
    }

    opj_cparameters_t cp{};
    opj_set_default_encoder_parameters(&cp);
    cp.tcp_numlayers = 1;
    cp.tcp_rates[0] = 0;  // lossless
    cp.cp_disto_alloc = 1;
    cp.irreversible = 0;
    cp.numresolution = 1;

    opj_codec_t* codec = opj_create_compress(OPJ_CODEC_J2K);
    if (!codec || !opj_setup_encoder(codec, &cp, img)) std::abort();

    VecStream vs;
    opj_stream_t* stream = opj_stream_default_create(OPJ_FALSE);
    if (!stream) std::abort();
    opj_stream_set_user_data(stream, &vs, nullptr);
    opj_stream_set_write_function(stream, vec_write);
    opj_stream_set_skip_function(stream, vec_skip);
    opj_stream_set_seek_function(stream, vec_seek);

    const bool ok = opj_start_compress(codec, img, stream) && opj_encode(codec, stream) &&
                    opj_end_compress(codec, stream);
    opj_stream_destroy(stream);
    opj_destroy_codec(codec);
    opj_image_destroy(img);
    if (!ok) std::abort();
    return vs.bytes;
}

}  // namespace

int main() {
    constexpr int kW = 4;
    constexpr int kH = 4;

    // Full-resolution control: must succeed and match exact pixel values.
    const std::vector<uint8_t> full = encode_j2k(kW, kH, false);
    uint8_t* raw = nullptr;
    int64_t rawLen = 0;
    int32_t w = 0;
    int32_t h = 0;
    int32_t comps = 0;
    const int32_t okRc = jpdfium_jpx_to_raw(full.data(), static_cast<int64_t>(full.size()), &raw,
                                            &rawLen, &w, &h, &comps);
    if (okRc != JPDFIUM_OK || !raw || rawLen != kW * kH * 3 || w != kW || h != kH || comps != 3) {
        std::fprintf(stderr, "full-res decode failed: rc=%d len=%lld %dx%dx%d\n", okRc,
                     static_cast<long long>(rawLen), w, h, comps);
        std::free(raw);
        return 1;
    }
    for (int i = 0; i < kW * kH; ++i) {
        for (int c = 0; c < 3; ++c) {
            const uint8_t expected = static_cast<uint8_t>((c * 50 + i * 7) & 0xFF);
            const uint8_t actual = raw[i * 3 + c];
            if (actual != expected) {
                std::fprintf(stderr, "pixel mismatch at i=%d c=%d: got %u expected %u\n", i, c,
                             actual, expected);
                std::free(raw);
                return 1;
            }
        }
    }
    std::free(raw);

    // Subsampled component plane: must fail with JPDFIUM_ERR_INVALID and leave outputs untouched.
    const std::vector<uint8_t> sub = encode_j2k(kW, kH, true);
    uint8_t sentinel = 0x5A;
    uint8_t* outPtr = &sentinel;
    int64_t outLen = 123;
    int32_t outW = 7;
    int32_t outH = 8;
    int32_t outComps = 9;
    const int32_t subRc = jpdfium_jpx_to_raw(sub.data(), static_cast<int64_t>(sub.size()), &outPtr,
                                             &outLen, &outW, &outH, &outComps);
    if (subRc != JPDFIUM_ERR_INVALID || outPtr != &sentinel || outLen != 123 || outW != 7 ||
        outH != 8 || outComps != 9) {
        std::fprintf(stderr, "subsampled rejection failed: rc=%d ptrChanged=%d len=%lld %dx%dx%d\n",
                     subRc, outPtr != &sentinel ? 1 : 0, static_cast<long long>(outLen), outW, outH,
                     outComps);
        return 1;
    }

    std::puts("openjpeg_bounds: ok");
    return 0;
}
