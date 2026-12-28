// jpdfium_document_ops_fuzz - libFuzzer harness for document structure edits.
//
// Covers the operations that are easy to forget in parser-oriented fuzzing:
//   - page extraction / split (qpdf_extract_pages)
//   - lossless document merge (qpdf_merge)
//   - hard crop / content removal, including the margin variant
//   - absolute and additive bulk page rotation
//   - qpdf sanitize over attacker-controlled flags
//
// The input is a complete PDF. Derived page indices and crop rectangles are
// bounded and deterministic, so a crash is reproducible from the artifact.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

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

std::string assemblePdf(const std::vector<std::string>& objects) {
    std::string body = "%PDF-1.4\n";
    std::vector<size_t> offsets;
    offsets.reserve(objects.size());
    for (size_t i = 0; i < objects.size(); ++i) {
        offsets.push_back(body.size());
        body += std::to_string(i + 1) + " 0 obj\n" + objects[i] + "\nendobj\n";
    }
    const size_t xrefOffset = body.size();
    body += "xref\n0 " + std::to_string(objects.size() + 1) + "\n0000000000 65535 f \n";
    char line[64];
    for (size_t offset : offsets) {
        std::snprintf(line, sizeof(line), "%010zu 00000 n \n", offset);
        body += line;
    }
    body += "trailer\n<< /Size " + std::to_string(objects.size() + 1) +
            " /Root 1 0 R >>\nstartxref\n" + std::to_string(xrefOffset) + "\n%%EOF\n";
    return body;
}

std::string makeManyWordsPdf(size_t wordCount) {
    std::string content = "BT /F1 6 Tf\n";
    for (size_t i = 0; i < wordCount; ++i) {
        const size_t col = i % 36;
        const size_t row = i / 36;
        const size_t x = 6 + col * 18;
        const size_t y = 20 + row * 12;
        content += "1 0 0 1 " + std::to_string(x) + " " + std::to_string(y) + " Tm (x) Tj\n";
    }
    content += "ET\n";
    const std::string pageBox =
        "0 0 " + std::to_string(720) + " " + std::to_string(20 + ((wordCount / 36) + 1) * 12 + 30);
    return assemblePdf({
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [" + pageBox +
            "] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
        "<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "endstream",
    });
}

void exerciseCropRegression(size_t wordCount) {
    const std::string pdf = makeManyWordsPdf(wordCount);
    int64_t doc = 0;
    if (jpdfium_doc_open_bytes(reinterpret_cast<const uint8_t*>(pdf.data()),
                               static_cast<int64_t>(pdf.size()), &doc) != JPDFIUM_OK)
        return;
    int64_t page = 0;
    if (jpdfium_page_open(doc, 0, &page) == JPDFIUM_OK) {
        if (jpdfium_crop_remove_content(page, 0.0f, 0.0f, 1.0f, 1.0f) != JPDFIUM_OK) abort();
        jpdfium_page_close(page);
    }
    uint8_t* saved = nullptr;
    int64_t savedLen = 0;
    if (jpdfium_doc_save_bytes(doc, &saved, &savedLen) != JPDFIUM_OK) abort();
    freeBuffer(saved);
    jpdfium_doc_close(doc);
}

std::string makeInlineImagePdf() {
    std::string content = "q 20 0 0 20 10 10 cm\nBI /W 2 /H 2 /CS /DeviceRGB /BPC 8 ID\n";
    static constexpr uint8_t kPixels[12] = {
        255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255,
    };
    content.append(reinterpret_cast<const char*>(kPixels), sizeof(kPixels));
    content += "\nEI Q\n";
    return assemblePdf({
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 64 64] "
        "/Resources << >> /Contents 4 0 R >>",
        "<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "endstream",
    });
}

void runSyntheticPdfxInlineRegression() {
    static bool done = false;
    if (done) return;
    done = true;
    const std::string pdf = makeInlineImagePdf();
    uint8_t* converted = nullptr;
    int64_t convertedLen = 0;
    char message[256] = {0};
    const int32_t rc = jpdfium_pdfx_prepare_bytes(
        reinterpret_cast<const uint8_t*>(pdf.data()), static_cast<int64_t>(pdf.size()), 3, nullptr,
        0, JPDFIUM_PDFX_CONVERT_COLOURS | JPDFIUM_PDFX_CONVERT_IMAGES, 75, &converted,
        &convertedLen, message, sizeof(message));
    if (rc == JPDFIUM_ERR_NOT_FOUND) return;
    if (rc != JPDFIUM_OK || !converted || convertedLen <= 0) abort();
    int64_t doc = 0;
    if (jpdfium_doc_open_bytes(converted, convertedLen, &doc) != JPDFIUM_OK) abort();
    freeBuffer(converted);
    int64_t page = 0;
    if (jpdfium_page_open(doc, 0, &page) != JPDFIUM_OK) abort();
    uint8_t* rgba = nullptr;
    int32_t width = 0;
    int32_t height = 0;
    if (jpdfium_render_page(page, 36, &rgba, &width, &height) != JPDFIUM_OK || !rgba) abort();
    bool sawNonWhite = false;
    for (int32_t i = 0; i < width * height; ++i) {
        const uint8_t* p = rgba + static_cast<size_t>(i) * 4;
        if (p[0] != 255 || p[1] != 255 || p[2] != 255) sawNonWhite = true;
    }
    jpdfium_free_buffer(rgba);
    jpdfium_page_close(page);
    jpdfium_doc_close(doc);
    if (!sawNonWhite) abort();
}

void runSyntheticCropRegressions() {
    static bool done = false;
    if (done) return;
    done = true;
    // 40 outside-crop words cross the 16-annotation batch boundary three times.
    exerciseCropRegression(40);
    // 540 isolated words exceed the 512-region cap and force the fission fallback.
    exerciseCropRegression(540);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 16 || size > kMaxInputSize) return 0;
    ensureInit();
    runSyntheticCropRegressions();
    runSyntheticPdfxInlineRegression();

    int64_t doc = 0;
    if (jpdfium_doc_open_bytes(data, static_cast<int64_t>(size), &doc) != JPDFIUM_OK) return 0;

    int32_t pageCount = 0;
    if (jpdfium_doc_page_count(doc, &pageCount) != JPDFIUM_OK || pageCount <= 0) {
        jpdfium_doc_close(doc);
        return 0;
    }
    if (pageCount > kMaxPages) pageCount = kMaxPages;

    // Batch JPEG page replacement + one-shot verification on a separate
    // copy (the main document stays untouched for the crop operations
    // below), with the verifying variant on another copy as oracle.
    // Success must agree, except batch-MUTATED + verified-OK: the
    // explicit verifier cannot skip when its temp file is unavailable,
    // so that direction is environmental, not a finding.
    {
        static constexpr uint8_t kTinyJpeg[] = {
            0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 0x4a, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00,
            0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0xff, 0xdb, 0x00, 0x43, 0x00, 0x03, 0x02, 0x02,
            0x03, 0x02, 0x02, 0x03, 0x03, 0x03, 0x03, 0x04, 0x03, 0x03, 0x04, 0x05, 0x08, 0x05,
            0x05, 0x04, 0x04, 0x05, 0x0a, 0x07, 0x07, 0x06, 0x08, 0x0c, 0x0a, 0x0c, 0x0c, 0x0b,
            0x0a, 0x0b, 0x0b, 0x0d, 0x0e, 0x12, 0x10, 0x0d, 0x0e, 0x11, 0x0e, 0x0b, 0x0b, 0x10,
            0x16, 0x10, 0x11, 0x13, 0x14, 0x15, 0x15, 0x15, 0x0c, 0x0f, 0x17, 0x18, 0x16, 0x14,
            0x18, 0x12, 0x14, 0x15, 0x14, 0xff, 0xdb, 0x00, 0x43, 0x01, 0x03, 0x04, 0x04, 0x05,
            0x04, 0x05, 0x09, 0x05, 0x05, 0x09, 0x14, 0x0d, 0x0b, 0x0d, 0x14, 0x14, 0x14, 0x14,
            0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14,
            0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14,
            0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14,
            0x14, 0x14, 0x14, 0x14, 0xff, 0xc0, 0x00, 0x11, 0x08, 0x00, 0x01, 0x00, 0x01, 0x03,
            0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01, 0xff, 0xc4, 0x00, 0x1f, 0x00,
            0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,
            0xff, 0xc4, 0x00, 0xb5, 0x10, 0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05,
            0x05, 0x04, 0x04, 0x00, 0x00, 0x01, 0x7d, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05,
            0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81,
            0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62,
            0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29,
            0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
            0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66,
            0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84,
            0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
            0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5,
            0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca,
            0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5,
            0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9,
            0xfa, 0xff, 0xc4, 0x00, 0x1f, 0x01, 0x00, 0x03, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
            0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05,
            0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0xff, 0xc4, 0x00, 0xb5, 0x11, 0x00, 0x02, 0x01,
            0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00, 0x01, 0x02, 0x77, 0x00,
            0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61,
            0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23,
            0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1,
            0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39,
            0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57,
            0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75,
            0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a,
            0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6,
            0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2,
            0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7,
            0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3,
            0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xff, 0xda, 0x00, 0x0c, 0x03, 0x01, 0x00,
            0x02, 0x11, 0x03, 0x11, 0x00, 0x3f, 0x00, 0xfd, 0x53, 0xa2, 0x8a, 0x28, 0x03, 0xff,
            0xd9};
        const int32_t replaceIndex = static_cast<int32_t>(data[14] % pageCount);
        int64_t batchDoc = 0;
        if (jpdfium_doc_open_bytes(data, static_cast<int64_t>(size), &batchDoc) == JPDFIUM_OK) {
            const int32_t rcNv = jpdfium_page_replace_with_jpeg_nv(
                batchDoc, replaceIndex, kTinyJpeg, static_cast<int64_t>(sizeof(kTinyJpeg)), 612.0f,
                792.0f);
            const int32_t rcBatch =
                rcNv == JPDFIUM_OK ? jpdfium_doc_verify_roundtrip(batchDoc) : rcNv;
            jpdfium_doc_close(batchDoc);
            int64_t oracleDoc = 0;
            if (jpdfium_doc_open_bytes(data, static_cast<int64_t>(size), &oracleDoc) ==
                JPDFIUM_OK) {
                const int32_t rcVerified = jpdfium_page_replace_with_jpeg(
                    oracleDoc, replaceIndex, kTinyJpeg, static_cast<int64_t>(sizeof(kTinyJpeg)),
                    612.0f, 792.0f);
                jpdfium_doc_close(oracleDoc);
                if (rcBatch == JPDFIUM_OK && rcVerified != JPDFIUM_OK) abort();
                if (rcBatch != JPDFIUM_OK && rcVerified == JPDFIUM_OK &&
                    rcBatch != JPDFIUM_ERR_CONTENT_MUTATED)
                    abort();
            }
        }
    }

    // Bulk page rotation on a separate copy: both absolute and additive modes
    // with a bounded turn count and clean document teardown.
    {
        int64_t rotateDoc = 0;
        if (jpdfium_doc_open_bytes(data, static_cast<int64_t>(size), &rotateDoc) == JPDFIUM_OK) {
            int32_t rotatePages = 0;
            if (jpdfium_doc_page_count(rotateDoc, &rotatePages) == JPDFIUM_OK && rotatePages > 0 &&
                rotatePages <= kMaxPages) {
                const uint8_t selector = data[14];
                const int32_t quarterTurns = static_cast<int32_t>(selector & 0x03);
                const int32_t additive = (selector & 0x04) != 0 ? 1 : 0;
                jpdfium_doc_rotate_pages(rotateDoc, quarterTurns, additive);
            }
            jpdfium_doc_close(rotateDoc);
        }
    }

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
        // A successful extraction must produce a readable document. Treat a
        // broken output as a fuzz finding instead of silently skipping it.
        if (!extracted || extractedLen <= 0) abort();
        int64_t extractedDoc = 0;
        if (jpdfium_doc_open_bytes(extracted, extractedLen, &extractedDoc) != JPDFIUM_OK) abort();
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
