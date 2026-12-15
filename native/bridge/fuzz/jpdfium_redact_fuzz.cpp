// jpdfium_redact_fuzz - libFuzzer harness for redaction and metadata removal.
//
// The parser target already opens PDFs; this target concentrates on the
// security-sensitive mutators that can silently miss content:
//   - word/pattern redaction, including regex and whole-word modes
//   - glyph-aware redaction (ligatures, bidi, grapheme clusters)
//   - mark/commit Object Fission and REDACT annotations
//   - XMP /Info redaction and sanitize diagnostics
//
// A successful-looking redaction is not asserted here; ASan/UBSan and the
// native contract checks catch memory corruption, while the Java corpus tests
// assert semantic removal.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "jpdfium.h"

namespace {

constexpr size_t kMaxInputSize = 4 * 1024 * 1024;
constexpr size_t kMaxWordLen = 24;

bool g_initialized = false;

void ensureInit() {
    if (!g_initialized) {
        jpdfium_init();
        g_initialized = true;
    }
}

void freeBuffer(uint8_t* buf) {
    if (buf) jpdfium_free_buffer(buf);
}

void freeJson(char* json) {
    if (json) jpdfium_free_string(json);
}

void makeWord(const uint8_t* data, size_t size, size_t offset, char* out, size_t outLen) {
    const size_t n = outLen - 1;
    for (size_t i = 0; i < n; ++i)
        out[i] = static_cast<char>('a' + (data[(offset + i * 7) % size] % 26));
    out[n] = '\0';
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 16 || size > kMaxInputSize) return 0;
    ensureInit();

    int64_t doc = 0;
    if (jpdfium_doc_open_bytes(data, static_cast<int64_t>(size), &doc) != JPDFIUM_OK) return 0;

    // Metadata rewrite may reload the native document, so run it before page
    // handles are opened. The pattern is fixed and PCRE2-safe; the input only
    // controls which documents reach it.
    {
        const char* patterns[1] = {"[A-Za-z]{3,}"};
        int32_t fields = 0;
        jpdfium_xmp_redact_patterns(doc, patterns, 1, &fields);
        char* report = nullptr;
        if (jpdfium_doc_sanitize_report(doc, &report) == JPDFIUM_OK) freeJson(report);
    }

    const uint8_t* ops = data + size - 4;
    int32_t pageCount = 0;
    if (jpdfium_doc_page_count(doc, &pageCount) == JPDFIUM_OK && pageCount > 0) {
        int64_t page = 0;
        if (jpdfium_page_open(doc, 0, &page) == JPDFIUM_OK) {
            char w0[kMaxWordLen];
            char w1[kMaxWordLen];
            makeWord(data, size, 0, w0, sizeof(w0));
            makeWord(data, size, 8, w1, sizeof(w1));
            const char* words[2] = {w0, w1};

            // Full word/pattern surface, including both case and regex modes.
            int32_t matches = 0;
            jpdfium_redact_words_ex(page, words, 2, 0xFF000000, static_cast<float>(ops[0] % 8),
                                    ops[0] & 1, ops[1] & 1, ops[2] & 1, ops[3] & 1, &matches);
            jpdfium_redact_pattern(page, "[A-Za-z]{1,8}", 0xFF000000, ops[0] & 1);

            // Glyph-aware path with every feature combination reachable.
            const uint32_t glyphFlags = static_cast<uint32_t>(ops[2] & 0x0F);
            char* glyphJson = nullptr;
            int32_t glyphMatches = 0;
            if (jpdfium_redact_glyph_aware(page, words, 2, 0xFF000000, 1.0f, glyphFlags,
                                           &glyphMatches, &glyphJson) == JPDFIUM_OK)
                freeJson(glyphJson);

            // Mark -> query -> remove/clear -> commit. These are separate
            // mutation phases with distinct ownership.
            int32_t marked = 0;
            jpdfium_redact_mark_words(page, words, 2, 1.0f, ops[1] & 1, ops[2] & 1, 0, 0xFF000000,
                                      &marked);
            int32_t annotCount = 0;
            if (jpdfium_annot_count_redacts(page, &annotCount) != JPDFIUM_OK) abort();
            char* annotJson = nullptr;
            if (jpdfium_annot_get_redacts_json(page, &annotJson) == JPDFIUM_OK) freeJson(annotJson);
            int32_t annotIndex = 0;
            if (jpdfium_annot_create_redact(page, 4.0f, 4.0f, 40.0f, 12.0f, 0xFF000000,
                                            &annotIndex) == JPDFIUM_OK) {
                // Contract: the created annot is counted at the returned
                // index, and removing that index removes exactly that annot.
                // Exact +1 counting is not asserted: on widget-heavy pages
                // the pinned PDFium surfaces a pre-existing widget annot as
                // REDACT once CreateAnnot touches the annot list, so one
                // create can raise the count by more than one.
                char* createdJson = nullptr;
                int32_t afterCreate = 0;
                if (jpdfium_annot_count_redacts(page, &afterCreate) != JPDFIUM_OK ||
                    afterCreate < annotCount + 1 ||
                    jpdfium_annot_get_redacts_json(page, &createdJson) != JPDFIUM_OK ||
                    !createdJson)
                    abort();
                char indexToken[32];
                snprintf(indexToken, sizeof(indexToken), "\"idx\":%d,", annotIndex);
                const bool createdListed = strstr(createdJson, indexToken) != nullptr;
                freeJson(createdJson);
                if (!createdListed) abort();
                if (jpdfium_annot_remove_redact(page, annotIndex) != JPDFIUM_OK) abort();
                int32_t afterRemove = 0;
                if (jpdfium_annot_count_redacts(page, &afterRemove) != JPDFIUM_OK ||
                    afterRemove != afterCreate - 1)
                    abort();
            }
            if (ops[3] & 1) jpdfium_annot_clear_redacts(page);
            int32_t committed = 0;
            jpdfium_redact_commit(page, 0xFF000000, ops[0] & 1, &committed);

            jpdfium_page_flatten(page);
            jpdfium_page_close(page);
        }
    }

    // Save through the sanitize-on-save path so the redaction sanitize
    // stage (including its content/form scans) is fuzz-covered.
    jpdfium_doc_set_sanitize_on_save(doc, 1);
    uint8_t* saved = nullptr;
    int64_t savedLen = 0;
    if (jpdfium_doc_save_bytes(doc, &saved, &savedLen) == JPDFIUM_OK) freeBuffer(saved);
    jpdfium_doc_close(doc);
    return 0;
}
