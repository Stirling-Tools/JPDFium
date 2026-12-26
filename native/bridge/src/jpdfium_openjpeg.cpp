// jpdfium_openjpeg.cpp - JPEG2000 stream validation and partial recovery.
//
// Opt-in: requires JPDFIUM_HAS_OPENJPEG at build time.
// Validates /JPXDecode streams with non-strict mode for partial bitstream
// recovery, and can re-encode partially decoded images as raw pixels.

#include <algorithm>
#include <array>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "jpdfium.h"

#ifdef JPDFIUM_HAS_OPENJPEG

#include <openjpeg.h>

// Memory-backed stream for reading from byte buffer
struct MemStream {
    const uint8_t* data;
    size_t len;
    size_t pos;
};

static OPJ_SIZE_T mem_read(void* buf, OPJ_SIZE_T bytes, void* userData) {
    auto* ms = static_cast<MemStream*>(userData);
    if (ms->pos >= ms->len) return static_cast<OPJ_SIZE_T>(-1);
    size_t toRead = (ms->pos + bytes > ms->len) ? (ms->len - ms->pos) : bytes;
    memcpy(buf, ms->data + ms->pos, toRead);
    ms->pos += toRead;
    return static_cast<OPJ_SIZE_T>(toRead);
}

static OPJ_OFF_T mem_skip(OPJ_OFF_T bytes, void* userData) {
    auto* ms = static_cast<MemStream*>(userData);
    if (bytes < 0) {
        if (ms->pos < static_cast<size_t>(-bytes))
            ms->pos = 0;
        else
            ms->pos += bytes;
    } else {
        ms->pos += static_cast<size_t>(bytes);
        if (ms->pos > ms->len) ms->pos = ms->len;
    }
    return static_cast<OPJ_OFF_T>(bytes);
}

static OPJ_BOOL mem_seek(OPJ_OFF_T bytes, void* userData) {
    auto* ms = static_cast<MemStream*>(userData);
    if (bytes < 0 || static_cast<size_t>(bytes) > ms->len) return OPJ_FALSE;
    ms->pos = static_cast<size_t>(bytes);
    return OPJ_TRUE;
}

// Error capture
struct ErrorCtx {
    std::string msg;
    int count = 0;
};

static void opj_error_cb(const char* msg, void* data) {
    auto* ctx = static_cast<ErrorCtx*>(data);
    if (msg && ctx->msg.empty()) ctx->msg = msg;
    ctx->count++;
}
static void opj_warn_cb(const char*, void*) {}
static void opj_info_cb(const char*, void*) {}

static std::string json_escape_opj(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        if (c == '\n') {
            out += "\\n";
            continue;
        }
        if (c == '\r') continue;
        out += c;
    }
    return out;
}

// Reject malformed or oversized headers before opj_decode allocates and fills
// component planes. The pixel count limit matches jpdfium_jpx_to_raw's INT32
// indexing/allocation ceiling.
static bool valid_image_dims(const opj_image_t* image) {
    if (!image || image->x1 <= image->x0 || image->y1 <= image->y0 || image->numcomps == 0) {
        return false;
    }
    const uint64_t w = static_cast<uint64_t>(image->x1 - image->x0);
    const uint64_t h = static_cast<uint64_t>(image->y1 - image->y0);
    const uint64_t comps = static_cast<uint64_t>(image->numcomps);
    constexpr uint64_t kMaxPixels = static_cast<uint64_t>(INT32_MAX);
    if (w > kMaxPixels || h > kMaxPixels / w) return false;
    const uint64_t pixels = w * h;
    return comps <= kMaxPixels / pixels;
}

struct OpjStreamDeleter {
    void operator()(opj_stream_t* s) const {
        if (s) opj_stream_destroy(s);
    }
};
struct OpjCodecDeleter {
    void operator()(opj_codec_t* c) const {
        if (c) opj_destroy_codec(c);
    }
};
struct OpjImageDeleter {
    void operator()(opj_image_t* img) const {
        if (img) opj_image_destroy(img);
    }
};
struct FreeDeleter {
    void operator()(uint8_t* p) const {
        free(p);
    }
};
using OpjStreamPtr = std::unique_ptr<opj_stream_t, OpjStreamDeleter>;
using OpjCodecPtr = std::unique_ptr<opj_codec_t, OpjCodecDeleter>;
using OpjImagePtr = std::unique_ptr<opj_image_t, OpjImageDeleter>;
using MallocBytesPtr = std::unique_ptr<uint8_t, FreeDeleter>;

// Try to decode with a specific codec type
static opj_image_t* try_decode(const uint8_t* data, size_t len, OPJ_CODEC_FORMAT fmt,
                               ErrorCtx& errCtx) {
    MemStream ms = {data, len, 0};

    OpjStreamPtr stream(opj_stream_create(std::min<size_t>(len, 65536), OPJ_TRUE));
    if (!stream) return nullptr;

    opj_stream_set_user_data(stream.get(), &ms, nullptr);
    opj_stream_set_user_data_length(stream.get(), len);
    opj_stream_set_read_function(stream.get(), mem_read);
    opj_stream_set_seek_function(stream.get(), mem_seek);
    opj_stream_set_skip_function(stream.get(), mem_skip);

    OpjCodecPtr codec(opj_create_decompress(fmt));
    if (!codec) return nullptr;

    opj_set_error_handler(codec.get(), opj_error_cb, &errCtx);
    opj_set_warning_handler(codec.get(), opj_warn_cb, nullptr);
    opj_set_info_handler(codec.get(), opj_info_cb, nullptr);

    // Non-strict mode for partial bitstream recovery
    opj_decoder_set_strict_mode(codec.get(), OPJ_FALSE);

    opj_dparameters_t params;
    opj_set_default_decoder_parameters(&params);
    opj_setup_decoder(codec.get(), &params);

    opj_image_t* rawImage = nullptr;
    if (!opj_read_header(stream.get(), codec.get(), &rawImage)) {
        return nullptr;
    }
    OpjImagePtr image(rawImage);

    if (!valid_image_dims(image.get())) {
        if (errCtx.msg.empty()) errCtx.msg = "invalid image dimensions";
        errCtx.count++;
        return nullptr;
    }

    if (!opj_decode(codec.get(), stream.get(), image.get())) {
        // Partial - image may have partial data
        // Still return the image for inspection
    }

    return image.release();
}

// Pick the codec from the stream signature so valid J2K codestreams skip a
// wasted JP2 box parse, while corrupt inputs that still carry one signature
// keep the other codec as a recovery fallback.
static opj_image_t* decode_jpx(const uint8_t* data, size_t len, ErrorCtx& errCtx) {
    const bool isJp2 = len >= 12 && memcmp(data + 4, "jP  ", 4) == 0;
    const bool isJ2k = len >= 2 && data[0] == 0xFF && data[1] == 0x4F;
    if (!isJp2 && !isJ2k) {
        if (errCtx.msg.empty()) errCtx.msg = "not a JPEG2000 stream";
        return nullptr;
    }
    const OPJ_CODEC_FORMAT first = (isJ2k && !isJp2) ? OPJ_CODEC_J2K : OPJ_CODEC_JP2;
    const OPJ_CODEC_FORMAT second = (first == OPJ_CODEC_J2K) ? OPJ_CODEC_JP2 : OPJ_CODEC_J2K;
    opj_image_t* image = try_decode(data, len, first, errCtx);
    if (image) return image;
    errCtx = {};
    return try_decode(data, len, second, errCtx);
}

extern "C" {

JPDFIUM_EXPORT int32_t jpdfium_validate_jpx_stream(const uint8_t* jpxData, int64_t jpxLen,
                                                   char** resultJson) {
    try {
        if (!jpxData || jpxLen <= 0 || !resultJson) return JPDFIUM_ERR_INVALID;

        ErrorCtx errCtx;
        size_t len = static_cast<size_t>(jpxLen);

        // Own the decoded image the moment it exists: for large JPX input it is
        // large, and every exit below (including a throw while building the JSON)
        // must release it.
        std::unique_ptr<opj_image_t, decltype(&opj_image_destroy)> image(
            decode_jpx(jpxData, len, errCtx), &opj_image_destroy);

        if (!image) {
            std::ostringstream os;
            os << "{\"status\":\"unreadable\",\"width\":0,\"height\":0,\"components\":0,"
               << "\"error\":\"" << json_escape_opj(errCtx.msg) << "\"}";
            *resultJson = strdup(os.str().c_str());
            if (!*resultJson) return JPDFIUM_ERR_NATIVE;
            return -1;
        }

        int w = static_cast<int>(image->x1 - image->x0);
        int h = static_cast<int>(image->y1 - image->y0);
        int comps = static_cast<int>(image->numcomps);

        const char* status = (errCtx.count > 0) ? "partial" : "valid";
        int rc = (errCtx.count > 0) ? 1 : 0;

        std::ostringstream os;
        os << "{\"status\":\"" << status << "\",\"width\":" << w << ",\"height\":" << h
           << ",\"components\":" << comps << ",\"error\":\"" << json_escape_opj(errCtx.msg)
           << "\"}";

        *resultJson = strdup(os.str().c_str());
        if (!*resultJson) return JPDFIUM_ERR_NATIVE;
        return rc;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_jpx_to_raw(const uint8_t* jpxData, int64_t jpxLen,
                                          uint8_t** rawPixels, int64_t* rawLen, int32_t* width,
                                          int32_t* height, int32_t* components) {
    try {
        if (!jpxData || jpxLen <= 0 || !rawPixels || !rawLen || !width || !height || !components)
            return JPDFIUM_ERR_INVALID;

        ErrorCtx errCtx;
        size_t len = static_cast<size_t>(jpxLen);

        OpjImagePtr image(decode_jpx(jpxData, len, errCtx));
        if (!image) return JPDFIUM_ERR_INVALID;

        const int imgW = static_cast<int>(image->x1 - image->x0);
        const int imgH = static_cast<int>(image->y1 - image->y0);
        const int imgComps = static_cast<int>(image->numcomps);
        if (imgW <= 0 || imgH <= 0 || imgComps <= 0 || !image->comps) {
            return JPDFIUM_ERR_INVALID;
        }

        // Overflow-checked allocation: width * height * components must fit in
        // both the pixel loop index arithmetic (int) and the malloc size_t.
        uint64_t pixelCount = static_cast<uint64_t>(imgW) * static_cast<uint64_t>(imgH) *
                              static_cast<uint64_t>(imgComps);
        if (pixelCount > SIZE_MAX || pixelCount > static_cast<uint64_t>(INT32_MAX)) {
            return JPDFIUM_ERR_INVALID;
        }
        MallocBytesPtr raw(static_cast<uint8_t*>(malloc(static_cast<size_t>(pixelCount))));
        if (!raw) {
            return JPDFIUM_ERR_NATIVE;
        }

        // Hoist component plane pointers out of the pixel loop; keep the common
        // 1-8 component case on the stack.
        std::array<const OPJ_INT32*, 8> stackPlanes{};
        std::vector<const OPJ_INT32*> heapPlanes;
        const OPJ_INT32** planes = stackPlanes.data();
        if (imgComps > static_cast<int>(stackPlanes.size())) {
            heapPlanes.resize(static_cast<size_t>(imgComps));
            planes = heapPlanes.data();
        }
        for (int c = 0; c < imgComps; ++c) {
            const auto& comp = image->comps[c];
            if (!comp.data || comp.w != static_cast<OPJ_UINT32>(imgW) ||
                comp.h != static_cast<OPJ_UINT32>(imgH)) {
                return JPDFIUM_ERR_INVALID;
            }
            planes[c] = comp.data;
        }

        // Interleave component planes into contiguous pixel buffer
        uint8_t* dstBase = raw.get();
        for (int y = 0; y < imgH; ++y) {
            const size_t rowOff = static_cast<size_t>(y) * static_cast<size_t>(imgW);
            uint8_t* dstRow = dstBase + rowOff * static_cast<size_t>(imgComps);
            for (int x = 0; x < imgW; ++x) {
                const size_t pixelIndex = rowOff + static_cast<size_t>(x);
                uint8_t* dst = dstRow + static_cast<size_t>(x) * static_cast<size_t>(imgComps);
                for (int c = 0; c < imgComps; ++c) {
                    dst[c] = static_cast<uint8_t>(std::clamp<int>(planes[c][pixelIndex], 0, 255));
                }
            }
        }

        *width = static_cast<int32_t>(imgW);
        *height = static_cast<int32_t>(imgH);
        *components = static_cast<int32_t>(imgComps);
        *rawPixels = raw.release();
        *rawLen = static_cast<int64_t>(pixelCount);
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

}  // extern "C"

#else  // !JPDFIUM_HAS_OPENJPEG

extern "C" {

JPDFIUM_EXPORT int32_t jpdfium_validate_jpx_stream(const uint8_t*, int64_t, char** resultJson) {
    if (resultJson) *resultJson = strdup("{\"status\":\"unavailable\"}");
    return JPDFIUM_ERR_NATIVE;
}

JPDFIUM_EXPORT int32_t jpdfium_jpx_to_raw(const uint8_t*, int64_t, uint8_t**, int64_t*, int32_t*,
                                          int32_t*, int32_t*) {
    return JPDFIUM_ERR_NATIVE;
}

}  // extern "C"

#endif  // JPDFIUM_HAS_OPENJPEG
