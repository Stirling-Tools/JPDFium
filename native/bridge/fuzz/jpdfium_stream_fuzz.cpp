// jpdfium_stream_fuzz - libFuzzer harness for Brotli and ICC stream parsers.
//
// PDFium keeps codec and stream parsers in separate targets; these are the
// remaining raw stream boundaries JPDFium exposes without a PDF wrapper.

#include <cstddef>
#include <cstdint>

#include "jpdfium.h"

namespace {

constexpr size_t kMaxInputSize = 8 * 1024 * 1024;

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

    uint8_t* output = nullptr;
    int64_t outputLen = 0;
    jpdfium_brotli_decode(data, static_cast<int64_t>(size), &output, &outputLen);
    freeBuffer(output);

    output = nullptr;
    outputLen = 0;
    jpdfium_brotli_to_flate(data, static_cast<int64_t>(size), &output, &outputLen);
    freeBuffer(output);

    char* json = nullptr;
    jpdfium_validate_icc_profile(data, static_cast<int64_t>(size), 3, &json);
    freeJson(json);

    return 0;
}
