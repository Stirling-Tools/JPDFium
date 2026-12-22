// jpdfium_font_fuzz - libFuzzer harness for FreeType/HarfBuzz font parsing.
//
// Mirrors PDFium's pdf_font_fuzzer and pdf_hint_table_fuzzer split: malformed
// font programs must be rejected without corrupting the process.
//
// The second half drives the document-level font pipeline on opened PDFs,
// which the pure font-bytes section above cannot reach.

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

    // Document-level font pipeline. Non-PDF seeds fail to open and skip
    // this. The last byte selects the stages and page.
    {
        const uint8_t selector = data[size - 1];
        int64_t doc = 0;
        if (jpdfium_doc_open_bytes(data, static_cast<int64_t>(size), &doc) == JPDFIUM_OK) {
            int32_t count = 0;
            if (jpdfium_doc_page_count(doc, &count) == JPDFIUM_OK && count > 0) {
                const int32_t pageIndex =
                    static_cast<int32_t>(selector % static_cast<uint32_t>(count));
                const int32_t targetPage = (selector & 0x10) ? -1 : pageIndex;
                int32_t fixed = 0;
                if (selector & 0x01) (void)jpdfium_font_fix_tounicode(doc, targetPage, &fixed);
                if (selector & 0x02) (void)jpdfium_font_repair_widths(doc, targetPage, &fixed);
                if (selector & 0x04) {
                    char* fjson = nullptr;
                    if (jpdfium_font_normalize_page(doc, targetPage, &fjson) == JPDFIUM_OK) {
                        freeJson(fjson);
                    }
                }
                int64_t page = 0;
                if (jpdfium_page_open(doc, pageIndex, &page) == JPDFIUM_OK) {
                    uint8_t* fontData = nullptr;
                    int64_t fontLen = 0;
                    if (jpdfium_font_get_data(page, 0, &fontData, &fontLen) == JPDFIUM_OK &&
                        fontData && fontLen > 0) {
                        char* fjson = nullptr;
                        if (jpdfium_font_classify(fontData, fontLen, &fjson) == JPDFIUM_OK) {
                            freeJson(fjson);
                        }
                        const uint32_t codepoints[4] = {0x41, 0x61, 0x20, 0x30};
                        uint8_t* sub = nullptr;
                        int64_t subLen = 0;
                        if (jpdfium_font_subset(fontData, fontLen, codepoints, 4,
                                                selector & 0x08 ? 1 : 0, &sub,
                                                &subLen) == JPDFIUM_OK) {
                            freeBuffer(sub);
                        }
                        freeBuffer(fontData);
                    }
                    jpdfium_page_close(page);
                }
            }
            jpdfium_doc_close(doc);
        }
    }

    return 0;
}
