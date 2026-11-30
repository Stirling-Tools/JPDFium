// jpdfium_font_fuzz - libFuzzer harness for FreeType/HarfBuzz font parsing.
//
// Mirrors PDFium's pdf_font_fuzzer and pdf_hint_table_fuzzer split: malformed
// font programs must be rejected without corrupting the process.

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

    char* json = nullptr;
    jpdfium_font_classify(data, static_cast<int64_t>(size), &json);
    freeJson(json);

    const int32_t codepoints[] = {0x20, 0x41, 0x7F, 0x20AC, 0x1F600};
    uint8_t covered[sizeof(codepoints) / sizeof(codepoints[0])] = {};
    jpdfium_font_covers_text(data, static_cast<int64_t>(size), codepoints,
                             static_cast<int32_t>(sizeof(codepoints) / sizeof(codepoints[0])),
                             covered);

    json = nullptr;
    jpdfium_text_shape(data, static_cast<int64_t>(size), "A", 12.0f, &json);
    freeJson(json);

    const uint32_t subset[] = {0x41, 0x42};
    uint8_t* output = nullptr;
    int64_t outputLen = 0;
    jpdfium_font_subset(data, static_cast<int64_t>(size), subset, 2, 0, &output, &outputLen);
    freeBuffer(output);

    return 0;
}
