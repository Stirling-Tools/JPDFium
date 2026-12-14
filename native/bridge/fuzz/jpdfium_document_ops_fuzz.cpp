// jpdfium_document_ops_fuzz - libFuzzer harness for document structure edits.
//
// Covers the operations that are easy to forget in parser-oriented fuzzing:
//   - page extraction / split (qpdf_extract_pages)
//   - lossless document merge (qpdf_merge)
//   - hard crop / content removal, including the margin variant
//   - qpdf sanitize over attacker-controlled flags
//
// The input is a complete PDF. Derived page indices and crop rectangles are
// bounded and deterministic, so a crash is reproducible from the artifact.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#include "jpdfium.h"

namespace {

constexpr size_t kMaxInputSize = 8 * 1024 * 1024;
constexpr int32_t kMaxPages = 64;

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

float unit(const uint8_t* data, size_t size, size_t offset) {
    return static_cast<float>(data[offset % size]) / 255.0f;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 16 || size > kMaxInputSize) return 0;
    ensureInit();

    int64_t doc = 0;
    if (jpdfium_doc_open_bytes(data, static_cast<int64_t>(size), &doc) != JPDFIUM_OK) return 0;

    int32_t pageCount = 0;
    if (jpdfium_doc_page_count(doc, &pageCount) != JPDFIUM_OK || pageCount <= 0) {
        jpdfium_doc_close(doc);
        return 0;
    }
    if (pageCount > kMaxPages) pageCount = kMaxPages;

    // Split / extract: one to four valid page indices. This exercises page
    // tree copying, shared resource handling, and output serialization.
    int32_t indices[4] = {0, 0, 0, 0};
    const int32_t requested = 1 + static_cast<int32_t>(data[0] % 4);
    for (int32_t i = 0; i < requested; ++i)
        indices[i] = static_cast<int32_t>(data[1 + static_cast<size_t>(i)] % pageCount);
    uint8_t* extracted = nullptr;
    int64_t extractedLen = 0;
    if (jpdfium_qpdf_extract_pages(data, static_cast<int64_t>(size), indices, requested, &extracted,
                                   &extractedLen) == JPDFIUM_OK) {
        // An empty success is an implementation bug. A non-empty output that
        // PDFium cannot reopen is not: for a damaged source (reconstructed
        // xref, corrupt object stream) qpdf recovery can legitimately write
        // a file whose catalog PDFium rejects, so only well-formed sources
        // carry the readable-output contract asserted by the unit tests.
        if (!extracted || extractedLen <= 0) abort();
        int64_t extractedDoc = 0;
        if (jpdfium_doc_open_bytes(extracted, extractedLen, &extractedDoc) == JPDFIUM_OK)
            jpdfium_doc_close(extractedDoc);
        freeBuffer(extracted);
    }

    // Merge: the same bytes twice is a valid adversarial input for object
    // renumbering and shared-resource deduplication, without needing a second
    // disk fixture.
    const uint8_t* inputs[2] = {data, data};
    const int64_t inputLens[2] = {static_cast<int64_t>(size), static_cast<int64_t>(size)};
    uint8_t* merged = nullptr;
    int64_t mergedLen = 0;
    if (jpdfium_qpdf_merge(inputs, inputLens, 2, &merged, &mergedLen) == JPDFIUM_OK)
        freeBuffer(merged);

    // Crop / hard content removal on the first page. The rectangle is derived
    // from the page box and input bytes, including partially off-page boxes.
    int64_t page = 0;
    if (jpdfium_page_open(doc, 0, &page) == JPDFIUM_OK) {
        float width = 0.0f;
        float height = 0.0f;
        if (jpdfium_page_info(page, &width, &height) == JPDFIUM_OK && std::isfinite(width) &&
            std::isfinite(height) && width > 0.0f && height > 0.0f) {
            const float x = unit(data, size, 2) * width;
            const float y = unit(data, size, 3) * height;
            const float w = (0.05f + 0.90f * unit(data, size, 4)) * width;
            const float h = (0.05f + 0.90f * unit(data, size, 5)) * height;
            jpdfium_crop_remove_content(page, x, y, w, h);
            const float margin = unit(data, size, 6) * 18.0f;
            jpdfium_crop_remove_content_ex(page, x, y, w, h, margin);
        }
        jpdfium_page_close(page);
    }

    // Sanitize is a separate structural entry point; flags come from the input
    // so every combination of metadata/JavaScript/attachment/form handling is
    // reachable. Experimental bits are bounded by the API itself.
    uint8_t* sanitized = nullptr;
    int64_t sanitizedLen = 0;
    const int32_t flags = static_cast<int32_t>(data[7] % 0x80);
    if (jpdfium_qpdf_sanitize(data, static_cast<int64_t>(size), &sanitized, &sanitizedLen, flags) ==
        JPDFIUM_OK)
        freeBuffer(sanitized);

    // Encryption/decryption and PDF/X preparation are document-level security
    // and conformance paths with separate qpdf/PDFium lifetimes.
    if (data[10] & 1) {
        uint8_t* encrypted = nullptr;
        int64_t encryptedLen = 0;
        const int32_t keyLength = (data[11] & 1) ? 256 : 128;
        if (jpdfium_qpdf_encrypt(data, static_cast<int64_t>(size), "user", "owner",
                                 JPDFIUM_PERM_ALL, keyLength, &encrypted,
                                 &encryptedLen) == JPDFIUM_OK) {
            uint8_t* decrypted = nullptr;
            int64_t decryptedLen = 0;
            if (jpdfium_qpdf_decrypt(encrypted, encryptedLen, "user", &decrypted, &decryptedLen) ==
                JPDFIUM_OK)
                freeBuffer(decrypted);
            freeBuffer(encrypted);
        }
    }
    if (data[12] & 1) {
        uint8_t* pdfx = nullptr;
        int64_t pdfxLen = 0;
        char message[256] = {0};
        static constexpr int32_t kPdfxLevels[] = {1, 3, 4, 6};
        const int32_t level = kPdfxLevels[data[13] % 4];
        const int32_t pdfxFlags = static_cast<int32_t>(data[14] & 0x1F);
        if (jpdfium_pdfx_prepare_bytes(data, static_cast<int64_t>(size), level, nullptr, 0,
                                       pdfxFlags, 75, &pdfx, &pdfxLen, message,
                                       sizeof(message)) == JPDFIUM_OK)
            freeBuffer(pdfx);
    }

    uint8_t* saved = nullptr;
    int64_t savedLen = 0;
    if (jpdfium_doc_save_bytes(doc, &saved, &savedLen) == JPDFIUM_OK) freeBuffer(saved);
    jpdfium_doc_close(doc);
    return 0;
}
