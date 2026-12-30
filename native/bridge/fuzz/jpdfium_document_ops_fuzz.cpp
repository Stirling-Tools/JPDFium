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

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "jpdfium.h"

extern "C" int32_t jpdfium_qpdf_reorder_pages(const uint8_t* input, int64_t inputLen,
                                              const int32_t* pageIndices, int32_t pageCount,
                                              uint8_t** output, int64_t* outputLen);
extern "C" int32_t jpdfium_qpdf_reorder_pages_file(const char* in_path, const int32_t* pageIndices,
                                                   int32_t pageCount, const char* out_path);
extern "C" int32_t jpdfium_doc_save_incremental_to_file(int64_t doc, const char* path,
                                                        int64_t max_bytes,
                                                        int64_t* out_bytes) noexcept;

#if !defined(_WIN32)
#include <unistd.h>

#include <cerrno>
#endif

namespace {

constexpr size_t kMaxInputSize = 8 * 1024 * 1024;
constexpr int32_t kMaxPages = 64;

bool g_initialized = false;

#if !defined(_WIN32)
struct TempFile {
    std::string path;
    ~TempFile() {
        if (!path.empty()) ::unlink(path.c_str());
    }
};

bool makeTempFile(const uint8_t* data, size_t size, TempFile* out) {
    const char* tmp = std::getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    std::string pattern = std::string(tmp) + "/jpdfium-fuzz-XXXXXX";
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    const int fd = ::mkstemp(name.data());
    if (fd < 0) return false;
    out->path.assign(name.data());
    size_t offset = 0;
    while (offset < size) {
        const ssize_t written = ::write(fd, data + offset, size - offset);
        if (written < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        if (written == 0) break;
        offset += static_cast<size_t>(written);
    }
    return ::close(fd) == 0;
}

bool makeTempPath(TempFile* out) {
    const char* tmp = std::getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    std::string pattern = std::string(tmp) + "/jpdfium-fuzz-out-XXXXXX";
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    const int fd = ::mkstemp(name.data());
    if (fd < 0) return false;
    ::close(fd);
    out->path.assign(name.data());
    return true;
}

struct TempDir {
    std::string path;
    ~TempDir() {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }
};

bool makeTempDir(TempDir* out) {
    const char* tmp = std::getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    std::string pattern = std::string(tmp) + "/jpdfium-fuzz-dir-XXXXXX";
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    char* created = ::mkdtemp(name.data());
    if (!created) return false;
    out->path.assign(created);
    return true;
}
#endif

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

    int32_t rawPageCount = 0;
    if (jpdfium_doc_page_count(doc, &rawPageCount) != JPDFIUM_OK || rawPageCount <= 0) {
        jpdfium_doc_close(doc);
        return 0;
    }
    const int32_t pageCount = rawPageCount > kMaxPages ? kMaxPages : rawPageCount;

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

    // Optimize exercises the qpdf writer paths (linearization, Flate
    // recompression, content normalization, object streams). Flags come from
    // the input but stay within the non-image-codec bits so runtime is bounded.
    uint8_t* optimized = nullptr;
    int64_t optimizedLen = 0;
    const int32_t memOptimizeFlags = static_cast<int32_t>(data[8] & 0x3F);
    const int32_t memCompressionLevel = 1 + static_cast<int32_t>(data[15] % 9);
    const int32_t memObjectStreamMode = static_cast<int32_t>(data[7] % 4) - 1;
    const int32_t memStreamDataMode = static_cast<int32_t>(data[15] % 4) - 1;
    const int32_t memDecodeLevel = static_cast<int32_t>(data[9] % 5) - 1;
    if (jpdfium_qpdf_optimize(data, static_cast<int64_t>(size), &optimized, &optimizedLen,
                              memOptimizeFlags, memCompressionLevel, memObjectStreamMode,
                              memStreamDataMode, memDecodeLevel) == JPDFIUM_OK)
        freeBuffer(optimized);

#if !defined(_WIN32)
    // File-backed QPDF entry points: write the input to an exclusive mkstemp
    // file and drive the same operations through the disk-based API.
    {
        TempFile inputFile;
        TempFile outputFile;
        if (makeTempFile(data, size, &inputFile) && makeTempPath(&outputFile)) {
            auto verifyOutputFile = [](const std::string& path, int32_t expectedPages) {
                int64_t checkDoc = 0;
                if (jpdfium_doc_open(path.c_str(), &checkDoc) != JPDFIUM_OK || checkDoc == 0) {
                    abort();
                }
                int32_t outPages = 0;
                const int32_t pcRc = jpdfium_doc_page_count(checkDoc, &outPages);
                jpdfium_doc_close(checkDoc);
                if (pcRc != JPDFIUM_OK || outPages < 0) abort();
                if (expectedPages > 0 && outPages != expectedPages) abort();
            };
            struct PageSig {
                bool hasInfo = false;
                float width = 0.0f;
                float height = 0.0f;
                bool hasText = false;
                std::string text;
            };
            auto collectPageSigs = [](int64_t d, int32_t count) {
                std::vector<PageSig> sigs(static_cast<size_t>(count));
                for (int32_t p = 0; p < count; ++p) {
                    int64_t pg = 0;
                    if (jpdfium_page_open(d, p, &pg) != JPDFIUM_OK || pg == 0) continue;
                    float w = 0.0f;
                    float h = 0.0f;
                    if (jpdfium_page_info(pg, &w, &h) == JPDFIUM_OK && std::isfinite(w) &&
                        std::isfinite(h)) {
                        sigs[static_cast<size_t>(p)].hasInfo = true;
                        sigs[static_cast<size_t>(p)].width = w;
                        sigs[static_cast<size_t>(p)].height = h;
                    }
                    char* txt = nullptr;
                    if (jpdfium_text_get_chars(pg, &txt) == JPDFIUM_OK && txt) {
                        sigs[static_cast<size_t>(p)].hasText = true;
                        sigs[static_cast<size_t>(p)].text.assign(txt);
                        jpdfium_free_string(txt);
                    }
                    jpdfium_page_close(pg);
                }
                return sigs;
            };
            auto verifyReorderedDoc = [&](int64_t checkDoc, const std::vector<int32_t>& perm,
                                          const std::vector<PageSig>& oracleSigs) {
                int32_t outPages = 0;
                if (jpdfium_doc_page_count(checkDoc, &outPages) != JPDFIUM_OK ||
                    outPages != static_cast<int32_t>(perm.size())) {
                    abort();
                }
                if (oracleSigs.size() != perm.size()) return;
                for (size_t i = 0; i < perm.size(); ++i) {
                    const PageSig& expected = oracleSigs[static_cast<size_t>(perm[i])];
                    int64_t pg = 0;
                    if (jpdfium_page_open(checkDoc, static_cast<int32_t>(i), &pg) != JPDFIUM_OK ||
                        pg == 0) {
                        continue;
                    }
                    if (expected.hasInfo) {
                        float w = 0.0f;
                        float h = 0.0f;
                        if (jpdfium_page_info(pg, &w, &h) == JPDFIUM_OK && std::isfinite(w) &&
                            std::isfinite(h)) {
                            if (std::fabs(w - expected.width) > 1.0f ||
                                std::fabs(h - expected.height) > 1.0f) {
                                jpdfium_page_close(pg);
                                abort();
                            }
                        }
                    }
                    if (expected.hasText) {
                        char* txt = nullptr;
                        if (jpdfium_text_get_chars(pg, &txt) == JPDFIUM_OK && txt) {
                            const bool match = expected.text == txt;
                            jpdfium_free_string(txt);
                            if (!match) {
                                jpdfium_page_close(pg);
                                abort();
                            }
                        }
                    }
                    jpdfium_page_close(pg);
                }
            };
            const int32_t optimizeFlags = static_cast<int32_t>(data[8] & 0xFF);
            const int32_t compressionLevel =
                (data[9] & 1) ? 1 + static_cast<int32_t>(data[10] % 9) : -1;
            const int32_t objectStreamMode = static_cast<int32_t>(data[11] % 4) - 1;
            const int32_t streamDataMode = static_cast<int32_t>(data[12] % 4) - 1;
            const int32_t decodeLevel = static_cast<int32_t>(data[13] % 5) - 1;
            const int32_t jpegQuality = (data[9] & 2) ? static_cast<int32_t>(data[14] % 101) : -1;
            if (jpdfium_qpdf_optimize_file(inputFile.path.c_str(), outputFile.path.c_str(),
                                           optimizeFlags, objectStreamMode, streamDataMode,
                                           decodeLevel) == JPDFIUM_OK) {
                verifyOutputFile(outputFile.path, 0);
            }
            if (jpdfium_qpdf_optimize_ex_file(
                    inputFile.path.c_str(), outputFile.path.c_str(),
                    optimizeFlags | JPDFIUM_QPDF_RECOMPRESS_FLATE | JPDFIUM_QPDF_COMPRESS_STREAMS,
                    compressionLevel, objectStreamMode, streamDataMode, decodeLevel,
                    jpegQuality) == JPDFIUM_OK) {
                verifyOutputFile(outputFile.path, 0);
            }
            if (jpdfium_qpdf_sanitize_file(inputFile.path.c_str(), outputFile.path.c_str(),
                                           flags) == JPDFIUM_OK) {
                verifyOutputFile(outputFile.path, 0);
            }
            const char* mergePaths[3] = {inputFile.path.c_str(), inputFile.path.c_str(),
                                         inputFile.path.c_str()};
            if (jpdfium_qpdf_merge_files(mergePaths, 3, outputFile.path.c_str()) == JPDFIUM_OK) {
                verifyOutputFile(outputFile.path, 0);
            }
            if (jpdfium_qpdf_extract_pages_file(inputFile.path.c_str(), indices, requested,
                                                outputFile.path.c_str()) == JPDFIUM_OK) {
                verifyOutputFile(outputFile.path, requested);
            }
            // In-place QPDF page reorder (both memory and file entry points)
            // with a bounded deterministic permutation of all pages. Build
            // per-page reference signatures via an identity QPDF reorder so
            // both oracle and permuted outputs share identical QPDF recovery
            // semantics while verifying requested page order.
            if (rawPageCount <= kMaxPages) {
                std::vector<int32_t> identity(static_cast<size_t>(rawPageCount));
                std::vector<int32_t> perm(static_cast<size_t>(rawPageCount));
                for (int32_t i = 0; i < rawPageCount; ++i) {
                    identity[static_cast<size_t>(i)] = i;
                    perm[static_cast<size_t>(i)] = i;
                }
                for (int32_t i = rawPageCount - 1; i > 0; --i) {
                    const int32_t j =
                        static_cast<int32_t>(data[static_cast<size_t>(i) % size] % (i + 1));
                    std::swap(perm[static_cast<size_t>(i)], perm[static_cast<size_t>(j)]);
                }
                std::vector<PageSig> oracleSigs;
                {
                    uint8_t* idOut = nullptr;
                    int64_t idLen = 0;
                    if (jpdfium_qpdf_reorder_pages(data, static_cast<int64_t>(size),
                                                   identity.data(), rawPageCount, &idOut,
                                                   &idLen) == JPDFIUM_OK &&
                        idOut && idLen > 0) {
                        int64_t idDoc = 0;
                        if (jpdfium_doc_open_bytes(idOut, idLen, &idDoc) == JPDFIUM_OK &&
                            idDoc != 0) {
                            int32_t idPages = 0;
                            if (jpdfium_doc_page_count(idDoc, &idPages) == JPDFIUM_OK &&
                                idPages == rawPageCount) {
                                oracleSigs = collectPageSigs(idDoc, rawPageCount);
                            }
                            jpdfium_doc_close(idDoc);
                        }
                        freeBuffer(idOut);
                    }
                }
                uint8_t* reordered = nullptr;
                int64_t reorderedLen = 0;
                if (jpdfium_qpdf_reorder_pages(data, static_cast<int64_t>(size), perm.data(),
                                               rawPageCount, &reordered,
                                               &reorderedLen) == JPDFIUM_OK) {
                    if (!reordered || reorderedLen <= 0) abort();
                    int64_t checkDoc = 0;
                    if (jpdfium_doc_open_bytes(reordered, reorderedLen, &checkDoc) != JPDFIUM_OK ||
                        checkDoc == 0) {
                        freeBuffer(reordered);
                        abort();
                    }
                    verifyReorderedDoc(checkDoc, perm, oracleSigs);
                    jpdfium_doc_close(checkDoc);
                    freeBuffer(reordered);
                }
                if (jpdfium_qpdf_reorder_pages_file(inputFile.path.c_str(), perm.data(),
                                                    rawPageCount,
                                                    outputFile.path.c_str()) == JPDFIUM_OK) {
                    int64_t checkDoc = 0;
                    if (jpdfium_doc_open(outputFile.path.c_str(), &checkDoc) != JPDFIUM_OK ||
                        checkDoc == 0) {
                        abort();
                    }
                    verifyReorderedDoc(checkDoc, perm, oracleSigs);
                    jpdfium_doc_close(checkDoc);
                }
            }
            // Exercise multi-range extraction across both serial (2 ranges) and
            // parallel (8 absent destinations in a private temp dir) paths.
            TempDir rangeDir;
            if (makeTempDir(&rangeDir)) {
                const int32_t rangeCount = (data[14] & 1) ? 8 : 2;
                std::string rangeOutStrings[8];
                int32_t firsts[8] = {};
                int32_t lasts[8] = {};
                const char* rangePaths[8] = {};
                for (int32_t r = 0; r < rangeCount; ++r) {
                    rangeOutStrings[r] = rangeDir.path + "/part-" + std::to_string(r) + ".pdf";
                    const int32_t pIdx = pageCount > 0 ? (r % pageCount) : 0;
                    firsts[r] = pIdx;
                    lasts[r] = pIdx;
                    rangePaths[r] = rangeOutStrings[r].c_str();
                }
                const int32_t rangeWritten = jpdfium_qpdf_extract_ranges_files(
                    inputFile.path.c_str(), firsts, lasts, rangeCount, rangePaths);
                for (int32_t r = 0; r < rangeWritten && r < rangeCount; ++r) {
                    verifyOutputFile(rangeOutStrings[r], lasts[r] - firsts[r] + 1);
                }
            }
            // Streaming incremental save to file (both uncapped and byte-capped).
            {
                TempFile incOut;
                if (makeTempPath(&incOut)) {
                    int64_t incFileBytes = 0;
                    const int64_t cap =
                        (data[13] & 1) ? static_cast<int64_t>(64 + (data[12] & 0x7F)) : 0;
                    const int32_t incRc = jpdfium_doc_save_incremental_to_file(
                        doc, incOut.path.c_str(), cap, &incFileBytes);
                    if (incRc == JPDFIUM_OK) {
                        if (incFileBytes <= 0 || (cap > 0 && incFileBytes > cap)) abort();
                        verifyOutputFile(incOut.path, rawPageCount);
                    }
                }
            }
        }
    }
#endif

    // Incremental save path on an unredacted document.
    {
        uint8_t* inc = nullptr;
        int64_t incLen = 0;
        if (jpdfium_doc_save_incremental(doc, &inc, &incLen) == JPDFIUM_OK) {
            freeBuffer(inc);
        }
    }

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
