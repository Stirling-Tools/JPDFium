// jpdfium_codec_fuzz - libFuzzer harness for raw image and JPEG2000 codecs.
//
// PDFium's own fuzzer suite keeps codec parsers in separate targets so a
// malformed JPX or image stream cannot be masked by the PDF parser. JPDFium
// exposes those decoders directly; this target mirrors that split.

#include <cstddef>
#include <cstdint>

#include "jpdfium.h"

namespace {

constexpr size_t kMaxInputSize = 4 * 1024 * 1024;

bool g_initialized = false;

void ensureInit() {
    if (!g_initialized) {
        jpdfium_init();
        g_initialized = true;
    }
}

void freeJson(char* json) {
    if (json) jpdfium_free_string(json);
}

void freeBuffer(uint8_t* buf) {
    if (buf) jpdfium_free_buffer(buf);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size == 0 || size > kMaxInputSize) return 0;
    ensureInit();

    // JPEG2000 validation and decode, matching PDFium's pdf_jpx_fuzzer.
    char* json = nullptr;
    jpdfium_validate_jpx_stream(data, static_cast<int64_t>(size), &json);
    freeJson(json);

    uint8_t* pixels = nullptr;
    int64_t pixelsLen = 0;
    int32_t width = 0;
    int32_t height = 0;
    int32_t components = 0;
    jpdfium_jpx_to_raw(data, static_cast<int64_t>(size), &pixels, &pixelsLen, &width, &height,
                       &components);
    freeBuffer(pixels);

    // PNG/JPEG/auto-detected image to PDF, matching the image codec boundary.
    int64_t doc = 0;
    if (jpdfium_image_to_pdf(data, static_cast<int64_t>(size), 595.0f, 842.0f, 0.0f, 0, 0, &doc) ==
        JPDFIUM_OK) {
        jpdfium_doc_close(doc);
    }

    // Raw RGBA (image_format = 3) boundary: valid, truncated, and mismatched geometry.
    int64_t rgbaDoc = 0;
    if (jpdfium_image_to_pdf(data, static_cast<int64_t>(size), 595.0f, 842.0f, 0.0f, 0, 3,
                             &rgbaDoc) == JPDFIUM_OK) {
        jpdfium_doc_close(rgbaDoc);
    }
    if (size >= 8) {
        const uint8_t trunc[7] = {data[0], data[1], data[2], data[3], data[4], data[5], data[6]};
        int64_t badDoc = 0;
        if (jpdfium_image_to_pdf(trunc, static_cast<int64_t>(sizeof(trunc)), 100.0f, 100.0f, 0.0f,
                                 0, 3, &badDoc) == JPDFIUM_OK) {
            jpdfium_doc_close(badDoc);
        }
    }

    return 0;
}
