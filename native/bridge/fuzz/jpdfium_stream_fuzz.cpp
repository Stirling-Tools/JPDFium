// jpdfium_stream_fuzz - libFuzzer harness for Brotli, ICC, and text-engine
// stream parsers.
//
// PDFium keeps codec and stream parsers in separate targets; these are the
// remaining raw boundaries JPDFium exposes without a PDF wrapper, including
// the pattern/FlashText/ICU string entry points.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>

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

std::string boundedCString(const uint8_t* data, size_t size, size_t offset, size_t maxLen) {
    const size_t len = std::min(size, maxLen);
    std::string out(len, 'a');
    for (size_t i = 0; i < len; ++i) {
        const uint8_t c = data[(offset + i) % size];
        out[i] = c == 0 ? static_cast<char>('a') : static_cast<char>(c);
    }
    return out;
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

    const std::string pattern = boundedCString(data, size, 0, 96);
    const std::string text = boundedCString(data, size, size / 3, 384);
    const std::string keyword = boundedCString(data, size, size / 5, 48);
    const std::string label = boundedCString(data, size, size / 7, 48);

    int64_t patternHandle = 0;
    if (jpdfium_pcre2_compile(pattern.c_str(), static_cast<uint32_t>(data[0] & 0x1F),
                              &patternHandle) == JPDFIUM_OK) {
        char* matches = nullptr;
        (void)jpdfium_pcre2_match_all(patternHandle, text.c_str(), &matches);
        freeJson(matches);
        jpdfium_pcre2_free(patternHandle);
    }

    int64_t flashtext = 0;
    if (jpdfium_flashtext_create(&flashtext) == JPDFIUM_OK) {
        if (jpdfium_flashtext_add_keyword(flashtext, keyword.c_str(), label.c_str()) ==
            JPDFIUM_OK) {
            char* matches = nullptr;
            (void)jpdfium_flashtext_find(flashtext, text.c_str(), &matches);
            freeJson(matches);
        }
        jpdfium_flashtext_free(flashtext);
    }

    char* icu = nullptr;
    (void)jpdfium_icu_break_sentences(text.c_str(), &icu);
    freeJson(icu);
    icu = nullptr;
    (void)jpdfium_icu_bidi_reorder(text.c_str(), &icu);
    freeJson(icu);
    icu = nullptr;
    (void)jpdfium_icu_normalize_nfc(text.c_str(), &icu);
    freeJson(icu);

    return 0;
}
