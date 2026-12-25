// jpdfium_fuzz - libFuzzer harness for the bridge's untrusted-input boundary.
//
// Fuzzes the call sequences the JVM performs on arbitrary PDF bytes, covering
// the main feature surface at the C bridge:
//   - document open / save (full + incremental)
//   - render + text extraction (crop / auto-crop detection path)
//   - redaction: region, words, pattern and the mark->commit Object Fission
//     engine (with content removal)
//   - flatten
//   - merge / N-up layout (import_n_pages_to_one)
//   - repair: qpdf pipeline, PDFio XRef recovery, Rust/lopdf tolerant rebuild
//   - Rust/zopfli compression
//
// The bridge's input validation (length caps, dimension caps, checked
// allocations) keeps the fuzz loop memory-bounded; ASan/UBSan report any
// violation and libFuzzer fails the run.
//
// Build (Clang only - Apple's clang lacks the libFuzzer runtime, use apt clang):
//   cmake -DCMAKE_CXX_COMPILER=clang++ -DJPDFIUM_BUILD_FUZZERS=ON \
//         -DJPDFIUM_SANITIZE=address,undefined
//   ./jpdfium_fuzz -max_total_time=120 corpus/
//
// Any crash aborts with a non-zero exit, so the CI job fails.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "jpdfium.h"
#include "jpdfium_rust.h"

namespace {

// Keep fuzz inputs bounded: huge PDFs make save/render too slow to be useful.
constexpr size_t kMaxInputSize = 8 * 1024 * 1024;
// Zopfli is superlinear and can exceed the per-input fuzz timeout on large
// documents. Keep it in the corpus for parser/repair coverage but skip the
// compression pass above this size.
constexpr size_t kMaxCompressInputSize = 64 * 1024;

bool g_initialized = false;

void ensureInit() {
    if (!g_initialized) {
        jpdfium_init();
        g_initialized = true;
    }
}

// Round-trip invariant: bytes we produced must re-open. A save/repair output
// that fails to parse is a corruption finding even when nothing crashed.
// Known trigger, recorded rather than suppressed: page_to_image on a
// pathological document whose page object is also the catalog//Pages root
// (self-referencing /Pages, no /Type/Page leaf). The bridge now fails that
// operation loudly, but the delete has already committed in memory, so a
// later save can still emit unreadable bytes and trip this check. That is
// the intended finding signal for the class until the bridge can refuse
// the delete before committing it.
void checkReopens(const uint8_t* bytes, int64_t len) {
    if (!bytes || len <= 0) return;  // failed producers leave no output to check
    int64_t reopened = 0;
    if (jpdfium_doc_open_bytes(bytes, len, &reopened) == JPDFIUM_OK) {
        jpdfium_doc_close(reopened);
        return;
    }
    // Produced bytes that do not re-open are a corruption finding, exactly
    // like a crash: abort() keeps the input as a libFuzzer artifact.
    abort();
}

void freeJson(char* json) {
    if (json) jpdfium_free_string(json);
}

void freeBuffer(uint8_t* buf) {
    if (buf) jpdfium_free_buffer(buf);
}

// Derive a bounded, NUL-terminated word from the fuzz bytes so the redaction
// engine sees attacker-shaped search terms (not just a fixed dictionary).
void makeWord(const uint8_t* data, size_t size, uint32_t seed, char* out, size_t outLen) {
    size_t n = outLen - 1;
    for (size_t i = 0; i < n; i++) {
        out[i] = static_cast<char>(data[(i * 7 + seed) % size]);
    }
    out[n] = '\0';
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size == 0 || size > kMaxInputSize) return 0;
    ensureInit();

    // Standalone pipelines over the raw bytes - the repair feature (qpdf,
    // PDFio XRef recovery, Rust/lopdf) and Rust/zopfli compression. The repair
    // functions report success as FIXED/PARTIAL (not JPDFIUM_OK) and still own
    // the output buffer on those paths, so free it whenever it was produced
    // (reset before every call - a failed call leaves the pointer untouched).
    {
        uint8_t* out = nullptr;
        int64_t outLen = 0;
        jpdfium_repair_pdf(data, static_cast<int64_t>(size), &out, &outLen,
                           JPDFIUM_REPAIR_NORMALIZE_XREF | JPDFIUM_REPAIR_FIX_STARTXREF);
        checkReopens(out, outLen);
        freeBuffer(out);

        out = nullptr;
        outLen = 0;
        int32_t pagesRecovered = 0;
        jpdfium_pdfio_try_repair(data, static_cast<int64_t>(size), &out, &outLen, &pagesRecovered);
        checkReopens(out, outLen);
        freeBuffer(out);

        out = nullptr;
        outLen = 0;
        jpdfium_rust_repair_lopdf(data, static_cast<int64_t>(size), &out, &outLen);
        checkReopens(out, outLen);
        freeBuffer(out);

        if (size <= kMaxCompressInputSize) {
            out = nullptr;
            outLen = 0;
            jpdfium_rust_compress_pdf(data, static_cast<int64_t>(size), &out, &outLen, 5);
            checkReopens(out, outLen);
            freeBuffer(out);
        }
    }

    int64_t doc = 0;
    if (jpdfium_doc_open_bytes(data, static_cast<int64_t>(size), &doc) != JPDFIUM_OK) return 0;

    // Exercise the pugixml XMP parser through the metadata-redaction entry
    // point. PDFium's own fuzzers split XML/XMP out; this keeps that surface
    // in the JPDFium bridge reachable from a normal PDF.
    {
        const char* patterns[] = {"secret"};
        int32_t fields = 0;
        jpdfium_xmp_redact_patterns(doc, patterns, 1, &fields);
    }

    int32_t count = 0;
    // No page-count ceiling, so large documents still reach render and
    // redact. Page 0 gets the full sequence and the last page gets text.
    if (jpdfium_doc_page_count(doc, &count) == JPDFIUM_OK && count > 0) {
        int64_t page = 0;
        if (jpdfium_page_open(doc, 0, &page) == JPDFIUM_OK) {
            uint8_t* rgba = nullptr;
            int32_t w = 0, h = 0;
            if (jpdfium_render_page(page, 36, &rgba, &w, &h) == JPDFIUM_OK) freeBuffer(rgba);

            // Form-render entry point with a bounded target; form may be NULL.
            const int64_t rawPage = jpdfium_page_raw_handle(page);
            if (rawPage != 0) {
                uint8_t formTarget[16 * 16 * 4] = {};
                jpdfium_render_page_form_into(
                    reinterpret_cast<void*>(static_cast<uintptr_t>(rawPage)), nullptr, formTarget,
                    sizeof(formTarget), 16, 16, 16 * 4, 0x01);
            }

            char* json = nullptr;
            if (jpdfium_text_get_chars(page, &json) == JPDFIUM_OK) freeJson(json);
            if (jpdfium_text_get_char_positions(page, &json) == JPDFIUM_OK) freeJson(json);
            if (jpdfium_text_find(page, "a", &json) == JPDFIUM_OK) freeJson(json);

            // Redaction (Object Fission) with content removal: region, derived
            // words, regex pattern, and the mark->commit two-phase path.
            jpdfium_redact_region(page, 0.0f, 0.0f, 100.0f, 100.0f, 0xFF000000, 1);

            char w0[8], w1[8];
            makeWord(data, size, 0, w0, sizeof(w0));
            makeWord(data, size, 1, w1, sizeof(w1));
            const char* words[2] = {w0, w1};
            jpdfium_redact_words(page, words, 2, 0xFF000000, 2.0f, 0, 0, 1);
            jpdfium_redact_pattern(page, "[A-Za-z]{1,4}", 0xFF000000, 1);

            int32_t commitCount = 0;
            jpdfium_annot_create_redact(page, 10.0f, 10.0f, 50.0f, 50.0f, 0, nullptr);
            jpdfium_redact_commit(page, 0xFF000000, 1, &commitCount);

            jpdfium_page_flatten(page);
            jpdfium_page_close(page);
        }

        if (count > 1) {
            int64_t lastPage = 0;
            if (jpdfium_page_open(doc, count - 1, &lastPage) == JPDFIUM_OK) {
                char* json = nullptr;
                if (jpdfium_text_get_chars(lastPage, &json) == JPDFIUM_OK) freeJson(json);
                jpdfium_page_close(lastPage);
            }
        }

        // Merge / N-up layout - imports pages of the same doc into a grid. The
        // bridge takes the raw FPDF_DOCUMENT (the JVM passes it via
        // jpdfium_doc_raw_handle), NOT the bridge's int64 doc handle - passing
        // the handle here is a type confusion that crashes inside PDFium.
        int64_t rawDoc = jpdfium_doc_raw_handle(doc);
        uint8_t* nup = nullptr;
        int64_t nupLen = 0;
        if (rawDoc != 0 &&
            jpdfium_import_n_pages_to_one(reinterpret_cast<void*>(rawDoc), 595.0f, 842.0f, 2, 2,
                                          &nup, &nupLen) == JPDFIUM_OK) {
            freeBuffer(nup);
        }

        // Crop / auto-crop detection path: bitmap content-bounds scan.
        jpdfium_page_to_image(doc, 0, 72);
    }

    uint8_t* out = nullptr;
    int64_t outLen = 0;
    if (jpdfium_doc_save_bytes(doc, &out, &outLen) == JPDFIUM_OK) {
        checkReopens(out, outLen);
        freeBuffer(out);
    }
    out = nullptr;
    outLen = 0;
    if (jpdfium_doc_save_incremental(doc, &out, &outLen) == JPDFIUM_OK) {
        checkReopens(out, outLen);
        freeBuffer(out);
    }

    jpdfium_doc_close(doc);
    return 0;
}
