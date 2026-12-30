// native_smoke - CTest smoke test for the bridge ABI.

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <csignal>
#endif

#include "jpdfium.h"

extern "C" int32_t jpdfium_doc_save_incremental_to_file(int64_t doc, const char* path,
                                                        int64_t max_bytes,
                                                        int64_t* out_bytes) noexcept;

namespace {

// Minimal valid one-page PDF (xref offsets generated programmatically).
const char kMinimalPdf[] =
    "%PDF-1.4\n"
    "1 0 obj\n"
    "<< /Type /Catalog /Pages 2 0 R >>\n"
    "endobj\n"
    "2 0 obj\n"
    "<< /Type /Pages /Kids [3 0 R] /Count 1 >>\n"
    "endobj\n"
    "3 0 obj\n"
    "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] >>\n"
    "endobj\n"
    "xref\n"
    "0 4\n"
    "0000000000 65535 f \n"
    "0000000009 00000 n \n"
    "0000000058 00000 n \n"
    "0000000115 00000 n \n"
    "trailer\n"
    "<< /Size 4 /Root 1 0 R >>\n"
    "startxref\n"
    "186\n"
    "%%EOF\n";

int g_failures = 0;

#define CHECK(cond, what)                                                                         \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            std::fprintf(stderr, "native_smoke: FAIL %s (line %d): %s\n", what, __LINE__, #cond); \
            ++g_failures;                                                                         \
        }                                                                                         \
    } while (0)

// One-page PDF with three text objects at known coordinates:
//   KEEP_ME     at x=100  (inside a left-half crop)
//   STRADDLING  at x=300  (straddles the x=306 crop boundary -> char fission)
//   DROP_ME     at x=400  (entirely outside -> removed)
// Xref offsets are computed programmatically so the buffer stays valid.
std::vector<uint8_t> makeCropPdf() {
    std::string objs[6];
    objs[1] = "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";
    objs[2] = "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n";
    objs[3] =
        "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
        "/Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>\nendobj\n";
    objs[4] = "4 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>\nendobj\n";
    std::string stream =
        "BT /F1 14 Tf 100 700 Td (KEEP_ME) Tj ET\n"
        "BT /F1 14 Tf 300 700 Td (STRADDLING) Tj ET\n"
        "BT /F1 14 Tf 400 700 Td (DROP_ME) Tj ET\n";
    char lenBuf[64];
    std::snprintf(lenBuf, sizeof(lenBuf), "%zu", stream.size());
    objs[5] = "5 0 obj\n<< /Length " + std::string(lenBuf) + " >>\nstream\n" + stream +
              "endstream\nendobj\n";

    std::string body = "%PDF-1.4\n";
    size_t offsets[6] = {};
    for (int i = 1; i <= 5; ++i) {
        offsets[i] = body.size();
        body += objs[i];
    }

    std::string xref = "xref\n0 6\n0000000000 65535 f \n";
    char line[128];
    for (int i = 1; i <= 5; ++i) {
        std::snprintf(line, sizeof(line), "%010zu 00000 n \n", offsets[i]);
        xref += line;
    }
    size_t xrefOff = body.size();
    body += xref;
    char tail[128];
    std::snprintf(tail, sizeof(tail), "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n%zu\n%%EOF\n",
                  xrefOff);
    body += tail;
    return std::vector<uint8_t>(body.begin(), body.end());
}

// Crop + redact + incremental save on the content-bearing fixture. On the
// real bridge this drives the full Object Fission engine (char-to-object
// mapping, arena containers, fragment materialisation, insert-at-index,
// removals, GenerateContent); under an ASan/UBSan build it is the memory
// safety gate for that path. The stub bridge accepts the same calls.
void runCropEngineChecks() {
    auto cropPdf = makeCropPdf();
    int64_t cdoc = 0;
    int32_t rc =
        jpdfium_doc_open_bytes(cropPdf.data(), static_cast<int64_t>(cropPdf.size()), &cdoc);
    CHECK(rc == JPDFIUM_OK, "open crop fixture");
    if (rc != JPDFIUM_OK) return;

    int64_t cpage = 0;
    rc = jpdfium_page_open(cdoc, 0, &cpage);
    CHECK(rc == JPDFIUM_OK, "open crop fixture page");
    if (rc != JPDFIUM_OK) {
        jpdfium_doc_close(cdoc);
        return;
    }

    // Left-half hard crop: removes DROP_ME, preserves the straddling word at
    // x=306 whole (crop no longer splits a word that touches the boundary).
    rc = jpdfium_crop_remove_content(cpage, 0.0f, 0.0f, 306.0f, 792.0f);
    CHECK(rc == JPDFIUM_OK, "crop left half");

    // Region redact on surviving text (paints a cover rect + removes objects).
    rc = jpdfium_redact_region(cpage, 90.0f, 690.0f, 30.0f, 20.0f, 0xFF000000, 1);
    CHECK(rc == JPDFIUM_OK, "redact region");

    // Full-page no-op crop (fast path: nothing outside -> no content rewrite).
    rc = jpdfium_crop_remove_content(cpage, 0.0f, 0.0f, 306.0f, 792.0f);
    CHECK(rc == JPDFIUM_OK, "crop fast path");

    uint8_t* incSaved = nullptr;
    int64_t incSavedLen = 0;
    int32_t incRc = jpdfium_doc_save_incremental(cdoc, &incSaved, &incSavedLen);
    CHECK(incRc == JPDFIUM_ERR_REDACTED_SAVE, "incremental save refused after redaction");

    uint8_t* saved = nullptr;
    int64_t savedLen = 0;
    rc = jpdfium_doc_save_bytes(cdoc, &saved, &savedLen);
    CHECK(rc == JPDFIUM_OK && saved && savedLen > 0, "full save after crop and redact");
    jpdfium_free_buffer(saved);

    jpdfium_page_close(cpage);
    jpdfium_doc_close(cdoc);
}

bool isRealBridge() {
    uint8_t* out = nullptr;
    int64_t outLen = 0;
    int32_t rc =
        jpdfium_rust_compress_pdf(reinterpret_cast<const uint8_t*>(kMinimalPdf),
                                  static_cast<int64_t>(sizeof(kMinimalPdf) - 1), &out, &outLen, 1);
    if (out) jpdfium_rust_free(out);
    // Stub returns JPDFIUM_ERR_NATIVE (-99) without touching out params.
    return rc != JPDFIUM_ERR_NATIVE;
}

void runColorChecks();

void runPositivePath() {
    int32_t rc = JPDFIUM_OK;
    int64_t doc = 0;
    rc = jpdfium_doc_open_bytes(reinterpret_cast<const uint8_t*>(kMinimalPdf),
                                static_cast<int64_t>(sizeof(kMinimalPdf) - 1), &doc);
    CHECK(rc == JPDFIUM_OK, "jpdfium_doc_open_bytes");

    int32_t count = 0;
    rc = jpdfium_doc_page_count(doc, &count);
    CHECK(rc == JPDFIUM_OK && count >= 1, "jpdfium_doc_page_count");

    int64_t page = 0;
    rc = jpdfium_page_open(doc, 0, &page);
    CHECK(rc == JPDFIUM_OK, "jpdfium_page_open");

    float w = 0, h = 0;
    rc = jpdfium_page_width(page, &w);
    CHECK(rc == JPDFIUM_OK && w > 0, "jpdfium_page_width");
    rc = jpdfium_page_height(page, &h);
    CHECK(rc == JPDFIUM_OK && h > 0, "jpdfium_page_height");

    uint8_t* rgba = nullptr;
    int32_t rw = 0, rh = 0;
    rc = jpdfium_render_page(page, 72, &rgba, &rw, &rh);
    CHECK(rc == JPDFIUM_OK && rgba && rw > 0 && rh > 0, "jpdfium_render_page");
    jpdfium_free_buffer(rgba);

    // Degenerate geometry (NaN/Inf/non-positive) must be rejected, never
    // silently misinterpreted: comparisons with NaN are all false, so a NaN
    // crop rect would otherwise remove everything (or nothing).
    CHECK(jpdfium_crop_remove_content(page, 0.0f, 0.0f, NAN, 10.0f) == JPDFIUM_ERR_INVALID,
          "crop NaN width");
    CHECK(jpdfium_crop_remove_content(page, 0.0f, 0.0f, INFINITY, 10.0f) == JPDFIUM_ERR_INVALID,
          "crop +Inf width");
    CHECK(jpdfium_crop_remove_content(page, 0.0f, 0.0f, 10.0f, -5.0f) == JPDFIUM_ERR_INVALID,
          "crop negative height");
    CHECK(jpdfium_crop_remove_content(page, 0.0f, 0.0f, 10.0f, 10.0f) == JPDFIUM_OK,
          "crop valid rect");
    CHECK(jpdfium_crop_remove_content_ex(page, 0.0f, 0.0f, 10.0f, 10.0f, 0.0f) == JPDFIUM_OK,
          "crop AUTO margin");
    CHECK(jpdfium_crop_remove_content_ex(page, 0.0f, 0.0f, 10.0f, 10.0f, 1.0f) == JPDFIUM_OK,
          "crop 1pt margin");
    CHECK(jpdfium_crop_remove_content_ex(page, 0.0f, 0.0f, 10.0f, 10.0f, -1.0f) ==
              JPDFIUM_ERR_INVALID,
          "crop negative margin");
    CHECK(
        jpdfium_crop_remove_content_ex(page, 0.0f, 0.0f, 10.0f, 10.0f, NAN) == JPDFIUM_ERR_INVALID,
        "crop NaN margin");
    CHECK(
        jpdfium_redact_region(page, NAN, 0.0f, 10.0f, 10.0f, 0xFF000000, 1) == JPDFIUM_ERR_INVALID,
        "redact_region NaN x");

    char* json = nullptr;
    rc = jpdfium_text_get_chars(page, &json);
    CHECK(rc == JPDFIUM_OK && json && json[0] == '[', "jpdfium_text_get_chars");
    jpdfium_free_string(json);

    uint8_t* out = nullptr;
    int64_t outLen = 0;
    rc = jpdfium_doc_save_bytes(doc, &out, &outLen);
    CHECK(rc == JPDFIUM_OK && out && outLen > 0, "jpdfium_doc_save_bytes");
    jpdfium_free_buffer(out);

    jpdfium_page_close(page);
    jpdfium_doc_close(doc);

    runCropEngineChecks();
    runColorChecks();
}

// DeviceCMYK pipeline: the capability probe must agree with the compiled-in
// backends; the stub reports none, so these checks are no-ops there.
void runColorChecks() {
    const uint32_t caps = jpdfium_color_capabilities();
    std::printf("native_smoke: colour capabilities = 0x%02x\n", caps);

    if ((caps & JPDFIUM_COLOR_CAP_CMYK_IMAGE) != 0u) {
        CHECK(jpdfium_has_rust() == 1, "cmyk image capability requires rust");
    }
    if (jpdfium_has_rust() == 1) {
        CHECK((caps & JPDFIUM_COLOR_CAP_CMYK_IMAGE) != 0u,
              "rust build must report cmyk image capability");
        // 2x2 RGB: red, green, blue, white.
        const uint8_t rgb[12] = {255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255};
        uint8_t* jpeg = nullptr;
        int64_t jpegLen = 0;
        const int32_t rc = jpdfium_color_samples_to_cmyk_jpeg(
            rgb, static_cast<int64_t>(sizeof(rgb)), 2, 2, 3, 90, 0, &jpeg, &jpegLen);
        CHECK(rc == JPDFIUM_OK, "jpdfium_color_samples_to_cmyk_jpeg");
        if (rc == JPDFIUM_OK && jpeg != nullptr && jpegLen > 4) {
            CHECK(jpeg[0] == 0xFF && jpeg[1] == 0xD8, "cmyk jpeg SOI marker");
            CHECK(jpeg[jpegLen - 2] == 0xFF && jpeg[jpegLen - 1] == 0xD9, "cmyk jpeg EOI marker");
        }
        jpdfium_free_buffer(jpeg);
    }

    // Output intents are injected with QPDF; the capability must track the ABI.
    if (jpdfium_abi_query(JPDFIUM_ABI_QUERY_HAS_QPDF) == 1) {
        CHECK((caps & JPDFIUM_COLOR_CAP_OUTPUT_INTENT) != 0u, "output intent capability");
    }
}

#if !defined(_WIN32)
// Both linearized and non-linearized writes go through the buffered fd
// pipeline. Both must report errors from the final flush, and linearized output
// must round-trip as a valid linearized PDF.
void runQpdfFileIoChecks() {
    char inPath[] = "/tmp/jpdfium-smoke-in-XXXXXX";
    char outPath[] = "/tmp/jpdfium-smoke-out-XXXXXX";
    const int inFd = ::mkstemp(inPath);
    const int outFd = ::mkstemp(outPath);
    if (inFd < 0 || outFd < 0) {
        if (inFd >= 0) ::close(inFd);
        if (outFd >= 0) ::close(outFd);
        CHECK(false, "create qpdf file smoke fixtures");
        return;
    }
    const char* pdf = kMinimalPdf;
    const size_t pdfLen = sizeof(kMinimalPdf) - 1;
    size_t written = 0;
    while (written < pdfLen) {
        const ssize_t n = ::write(inFd, pdf + written, pdfLen - written);
        if (n <= 0) break;
        written += static_cast<size_t>(n);
    }
    ::close(inFd);
    ::close(outFd);
    CHECK(written == pdfLen, "write qpdf file smoke input");

    int32_t rc =
        jpdfium_qpdf_optimize_ex_file(inPath, outPath, JPDFIUM_QPDF_LINEARIZE, -1, -1, -1, -1, -1);
    CHECK(rc == JPDFIUM_OK, "qpdf linearize file succeeds");
    {
        FILE* out = std::fopen(outPath, "rb");
        char header[1024] = {};
        const size_t got = out ? std::fread(header, 1, sizeof(header), out) : 0;
        if (out) std::fclose(out);
        CHECK(std::string(header, got).find("/Linearized") != std::string::npos,
              "linearized file carries /Linearized");
    }

    // Round trip through jpdfium_qpdf_optimize_file: the buffered fd pipeline
    // must produce a valid linearized PDF that QPDF validates and PDFium opens.
    {
        rc = jpdfium_qpdf_optimize_file(inPath, outPath, JPDFIUM_QPDF_LINEARIZE, -1, -1, -1);
        CHECK(rc == JPDFIUM_OK, "qpdf optimize_file linearize round trip succeeds");
        char* json = nullptr;
        if (jpdfium_qpdf_inspect_file(outPath, nullptr, &json) == JPDFIUM_OK && json) {
            const std::string info(json);
            CHECK(info.find("\"linearized\":true") != std::string::npos,
                  "round-trip linearized PDF reports linearized");
            CHECK(info.find("\"linearization_valid\":true") != std::string::npos,
                  "round-trip linearized PDF passes linearization check");
            jpdfium_free_string(json);
        } else {
            CHECK(false, "round-trip linearized PDF inspect succeeds");
        }
        int64_t doc = 0;
        rc = jpdfium_doc_open(outPath, &doc);
        CHECK(rc == JPDFIUM_OK && doc != 0, "round-trip linearized PDF opens in PDFium");
        if (rc == JPDFIUM_OK && doc != 0) {
            int32_t pages = 0;
            CHECK(jpdfium_doc_page_count(doc, &pages) == JPDFIUM_OK && pages >= 1,
                  "round-trip linearized PDF has a page");
            jpdfium_doc_close(doc);
        }
    }

    struct rlimit oldLimit;
    const bool haveLimit = ::getrlimit(RLIMIT_FSIZE, &oldLimit) == 0;
    struct sigaction oldAction;
    struct sigaction ignore;
    std::memset(&ignore, 0, sizeof(ignore));
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    const bool ignored = ::sigaction(SIGXFSZ, &ignore, &oldAction) == 0;
    bool ranFsizeChecks = false;
    if (haveLimit && ignored) {
        struct rlimit zero;
        zero.rlim_cur = 0;
        zero.rlim_max = oldLimit.rlim_max;
        if (::setrlimit(RLIMIT_FSIZE, &zero) == 0) {
            ranFsizeChecks = true;
            rc = jpdfium_qpdf_optimize_ex_file(inPath, outPath, JPDFIUM_QPDF_LINEARIZE, -1, -1, -1,
                                               -1, -1);
            CHECK(rc != JPDFIUM_OK, "linearized final write failure is reported");
            rc = jpdfium_qpdf_optimize_ex_file(inPath, outPath, 0, -1, -1, -1, -1, -1);
            CHECK(rc != JPDFIUM_OK, "buffered final write failure is reported");
            CHECK(::setrlimit(RLIMIT_FSIZE, &oldLimit) == 0, "restore RLIMIT_FSIZE");
        }
    }
    if (ignored) ::sigaction(SIGXFSZ, &oldAction, nullptr);
    if (!ranFsizeChecks) {
        std::fprintf(stderr,
                     "SKIP: RLIMIT_FSIZE write-failure injection unavailable "
                     "(haveLimit=%d ignored=%d)\n",
                     static_cast<int>(haveLimit), static_cast<int>(ignored));
    }

    // A readerless FIFO input must fail immediately, never block.
    char fifoPath[] = "/tmp/jpdfium-smoke-fifo-XXXXXX";
    const int fifoSeed = ::mkstemp(fifoPath);
    bool fifoReady = false;
    if (fifoSeed >= 0) {
        ::close(fifoSeed);
        ::unlink(fifoPath);
        fifoReady = ::mkfifo(fifoPath, 0600) == 0;
    }
    CHECK(fifoReady, "create qpdf FIFO input fixture");
    if (fifoReady) {
        rc = jpdfium_qpdf_optimize_file(fifoPath, outPath, 0, -1, -1, -1);
        CHECK(rc != JPDFIUM_OK, "qpdf optimize rejects readerless FIFO input without blocking");
        ::unlink(fifoPath);
    }

    // A failed write on corrupt input must leave an existing ordinary
    // destination byte-for-byte untouched.
    char corruptPath[] = "/tmp/jpdfium-smoke-corrupt-XXXXXX";
    char keepPath[] = "/tmp/jpdfium-smoke-keep-XXXXXX";
    const int corruptFd = ::mkstemp(corruptPath);
    const int keepFd = ::mkstemp(keepPath);
    if (corruptFd >= 0 && keepFd >= 0) {
        const char garbage[] = "this is not a PDF document";
        const char sentinel[] = "KEEP-DESTINATION-BYTES";
        const ssize_t gWrote = ::write(corruptFd, garbage, sizeof(garbage) - 1);
        const ssize_t kWrote = ::write(keepFd, sentinel, sizeof(sentinel) - 1);
        ::close(corruptFd);
        ::close(keepFd);
        CHECK(gWrote == static_cast<ssize_t>(sizeof(garbage) - 1),
              "write corrupt qpdf smoke input");
        CHECK(kWrote == static_cast<ssize_t>(sizeof(sentinel) - 1),
              "write existing destination sentinel");
        rc = jpdfium_qpdf_optimize_file(corruptPath, keepPath, 0, -1, -1, -1);
        CHECK(rc != JPDFIUM_OK, "qpdf optimize fails on corrupt input");
        FILE* keep = std::fopen(keepPath, "rb");
        char kept[128] = {};
        const size_t got = keep ? std::fread(kept, 1, sizeof(kept), keep) : 0;
        if (keep) std::fclose(keep);
        CHECK(std::string(kept, got) == std::string(sentinel, sizeof(sentinel) - 1),
              "failed qpdf file write leaves the existing destination untouched");
    } else {
        if (corruptFd >= 0) ::close(corruptFd);
        if (keepFd >= 0) ::close(keepFd);
        CHECK(false, "create qpdf corrupt-input fixtures");
    }
    ::unlink(corruptPath);
    ::unlink(keepPath);

    // Repair creating a brand-new output file must keep 0600 owner-only mode
    // even under umask 022 (while existing destinations retain their mode).
    {
        using RepairFileFn = int32_t (*)(const char*, const char*, int32_t);
        auto repairFile =
            reinterpret_cast<RepairFileFn>(::dlsym(RTLD_DEFAULT, "jpdfium_repair_pdf_file"));
        CHECK(repairFile != nullptr, "jpdfium_repair_pdf_file symbol present on real bridge");
        if (repairFile) {
            char repairOut[128];
            std::snprintf(repairOut, sizeof(repairOut), "/tmp/jpdfium-smoke-repair-%d.pdf",
                          static_cast<int>(::getpid()));
            ::unlink(repairOut);
            const mode_t savedMask = ::umask(0022);
            const int32_t repairRc = repairFile(inPath, repairOut, 0);
            ::umask(savedMask);
            CHECK(repairRc == JPDFIUM_REPAIR_CLEAN || repairRc == JPDFIUM_REPAIR_FIXED,
                  "jpdfium_repair_pdf_file succeeds on valid PDF");
            struct stat st;
            std::memset(&st, 0, sizeof(st));
            CHECK(::stat(repairOut, &st) == 0 && (st.st_mode & 0777) == 0600,
                  "new repair output preserves 0600 owner-only mode under umask 022");
            ::unlink(repairOut);
        }
    }

    ::unlink(inPath);
    ::unlink(outPath);
}
#endif

void runIncompleteRedactionRefusalChecks() {
    int64_t doc = 0;
    CHECK(jpdfium_doc_open_bytes(reinterpret_cast<const uint8_t*>(kMinimalPdf),
                                 static_cast<int64_t>(sizeof(kMinimalPdf) - 1), &doc) == JPDFIUM_OK,
          "open minimal PDF for incomplete redaction check");
    int64_t page = 0;
    CHECK(jpdfium_page_open(doc, 0, &page) == JPDFIUM_OK, "open page 0");
    CHECK(jpdfium_page_mark_redaction_incomplete(page) == JPDFIUM_OK,
          "mark page redaction incomplete");
    jpdfium_page_close(page);

    uint8_t* bytes = nullptr;
    int64_t len = 0;
    CHECK(jpdfium_doc_save_incremental(doc, &bytes, &len) == JPDFIUM_ERR_REDACT_INCOMPLETE,
          "save_incremental prioritizes ERR_REDACT_INCOMPLETE over ERR_REDACTED_SAVE");
    if (bytes) jpdfium_free_buffer(bytes);

    int64_t outBytes = 0;
    CHECK(jpdfium_doc_save_incremental_to_file(doc, "/tmp/jpdfium-smoke-inc-refused.pdf", 0,
                                               &outBytes) == JPDFIUM_ERR_REDACT_INCOMPLETE,
          "save_incremental_to_file prioritizes ERR_REDACT_INCOMPLETE over ERR_REDACTED_SAVE");
    jpdfium_doc_close(doc);
}

void runBoundaryChecks() {
    int64_t doc = 0;

    // Null data must be rejected, not dereferenced.
    CHECK(jpdfium_doc_open_bytes(nullptr, 10, &doc) == JPDFIUM_ERR_INVALID,
          "doc_open_bytes null data");

    // Zero/negative lengths must be rejected.
    CHECK(jpdfium_doc_open_bytes(reinterpret_cast<const uint8_t*>(kMinimalPdf), 0, &doc) ==
              JPDFIUM_ERR_INVALID,
          "doc_open_bytes zero length");
    CHECK(jpdfium_doc_open_bytes(reinterpret_cast<const uint8_t*>(kMinimalPdf), -5, &doc) ==
              JPDFIUM_ERR_INVALID,
          "doc_open_bytes negative length");

    // Garbage bytes must fail cleanly (translatePdfiumError path), not crash.
    const uint8_t garbage[] = {0xde, 0xad, 0xbe, 0xef};
    int32_t rc = jpdfium_doc_open_bytes(garbage, sizeof(garbage), &doc);
    CHECK(rc != JPDFIUM_OK, "doc_open_bytes garbage");
    if (rc == JPDFIUM_OK) jpdfium_doc_close(doc);

    // Null handles must be rejected.
    CHECK(jpdfium_doc_page_count(0, nullptr) != JPDFIUM_OK, "doc_page_count null args");
}

}  // namespace

int main() {
    // PDFium contract: FPDF_InitLibrary must run before any other FPDF_*
    // call (the bridge relies on this from the JVM side too).
    CHECK(jpdfium_init() == JPDFIUM_OK, "jpdfium_init");

    if (isRealBridge()) {
        std::puts("native_smoke: real bridge detected, running boundary checks too");
        runBoundaryChecks();
#if !defined(_WIN32)
        if (jpdfium_abi_query(JPDFIUM_ABI_QUERY_HAS_QPDF) == 1) runQpdfFileIoChecks();
#endif
    } else {
        std::puts("native_smoke: stub bridge detected");
    }
    runPositivePath();
    runIncompleteRedactionRefusalChecks();
    jpdfium_destroy();

    if (g_failures) {
        std::fprintf(stderr, "native_smoke: %d check(s) FAILED\n", g_failures);
        return 1;
    }
    std::puts("native_smoke: all checks passed");
    return 0;
}
