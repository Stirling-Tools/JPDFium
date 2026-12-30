#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

// Stub bridge implementation for tests without native library dependencies.

#include "jpdfium.h"

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <regex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

// Stub page text - words and PII so the pipeline has real data to chew on.
constexpr std::string_view STUB_TEXT =
    "Hello World Confidential DRAFT Dummy Redaction\n"
    "Introduction Bold item Gradient Row brown fox\n"
    "Contact: test@example.com Phone: (555) 123-4567\n"
    "SSN: 123-45-6789 987-65-4321 Size 10 Languages Rot Scale 6789\n"
    "Card: 4111-1111-1111-1111 Consider Employ VM\n"
    "John Smith works at Acme Corp custom certificat";

// RAII handles

struct FileCloser {
    void operator()(std::FILE* f) const noexcept {
        if (f) std::fclose(f);
    }
};
using FilePtr = std::unique_ptr<std::FILE, FileCloser>;

// Overwrite for caller-created outputs (Java staging files): the file is
// known to exist as a regular file, so O_TRUNC is correct - but O_NOFOLLOW
// still refuses a planted symlink swapped in after creation.
static FilePtr safe_fopen_write(const char* path) {
#if defined(_WIN32)
    return FilePtr(std::fopen(path, "wb"));
#else
    int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0) return FilePtr(nullptr);
    FILE* f = ::fdopen(fd, "wb");
    if (!f) ::close(fd);
    return FilePtr(f);
#endif
}

// Exclusive, no-follow creation for stub-generated sibling staging files:
// same rationale as the real bridge (see jpdfium_document.cpp) - a
// predictable sibling name must never truncate through a planted symlink.
static FilePtr safe_fopen_exclusive(const char* path) {
#if defined(_WIN32)
    // _O_BINARY is required: the CRT default is text mode and _fdopen's "wb"
    // does not switch an already-open descriptor, so every LF written gained a
    // CR and every offset after the first stream newline shifted.
    int fd = -1;
    if (::_sopen_s(&fd, path, _O_WRONLY | _O_CREAT | _O_EXCL | _O_NOINHERIT | _O_BINARY, _SH_DENYRW,
                   _S_IREAD | _S_IWRITE) != 0) {
        return FilePtr(nullptr);
    }
    FILE* f = ::_fdopen(fd, "wb");
    if (!f) ::_close(fd);
    return FilePtr(f);
#else
    int fd = ::open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_TRUNC, 0600);
    if (fd < 0) return FilePtr(nullptr);
    FILE* f = ::fdopen(fd, "wb");
    if (!f) ::close(fd);
    return FilePtr(f);
#endif
}

// FFI-safe allocators
//
// The JVM frees every buffer via jpdfium_free_string / jpdfium_free_buffer
// (free()), so anything returned across the boundary MUST come from malloc.

[[nodiscard]] char* dup_cstring(std::string_view sv) noexcept {
    char* p = static_cast<char*>(std::malloc(sv.size() + 1));
    if (!p) return nullptr;
    std::memcpy(p, sv.data(), sv.size());
    p[sv.size()] = '\0';
    return p;
}

[[nodiscard]] uint8_t* dup_bytes(const void* src, std::size_t len) noexcept {
    auto* p = static_cast<uint8_t*>(std::malloc(len));
    if (!p) return nullptr;
    std::memcpy(p, src, len);
    return p;
}

[[nodiscard]] uint8_t* alloc_zeroed(std::size_t len) noexcept {
    return static_cast<uint8_t*>(std::calloc(len, 1));
}

// A stub document is openable only when it looks like a PDF. Real PDFium
// rejects anything without the header; a mock that accepts arbitrary bytes
// would let failure-path tests pass vacuously instead of proving rejection.
bool stub_is_pdf(const uint8_t* data, int64_t len) {
    return data && len >= 5 && std::memcmp(data, "%PDF-", 5) == 0;
}

// Effective page count using the same rule as doc_page_count: a parsed
// /Count wins, otherwise the 3-page fallback. Merge and extract use this so
// their outputs verify against sums of Java-observed counts.
int32_t stub_effective_pages(const uint8_t* data, int64_t len) {
    if (!stub_is_pdf(data, len)) return 0;
    std::string_view sv(reinterpret_cast<const char*>(data), static_cast<std::size_t>(len));
    if (sv.find("/Type /Pages") != std::string_view::npos) {
        if (auto countPos = sv.find("/Count "); countPos != std::string_view::npos) {
            // Saturate instead of overflowing: a long digit run would wrap a
            // signed int, which is undefined behaviour and halts UBSan.
            int64_t parsed = 0;
            for (const char* p = sv.data() + countPos + 7;
                 p < sv.data() + sv.size() && *p >= '0' && *p <= '9'; ++p) {
                parsed = parsed * 10 + (*p - '0');
                if (parsed > INT32_MAX) return 0;
            }
            if (parsed > 0) return static_cast<int32_t>(parsed);
        }
    }
    return 3;
}

// Minimal valid N-page PDF: correct header, /Count, and xref offsets so the
// output reopens anywhere a real PDF does. Pages are empty; only the count
// is meaningful from stub structural operations, and tests asserting content
// must run against real natives.
std::string stub_pdf_with_n_pages(int32_t n) {
    if (n <= 0) return {};
    std::string out = "%PDF-1.4\n";
    std::vector<std::size_t> offsets;
    offsets.push_back(0);
    offsets.push_back(out.size());
    out += "1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj\n";
    offsets.push_back(out.size());
    std::string kids;
    for (int32_t i = 0; i < n; ++i) {
        if (i) kids += ' ';
        kids += std::to_string(3 + i) + " 0 R";
    }
    out += "2 0 obj<</Type /Pages/Kids[" + kids + "]/Count " + std::to_string(n) + ">>endobj\n";
    for (int32_t i = 0; i < n; ++i) {
        offsets.push_back(out.size());
        out += std::to_string(3 + i) +
               " 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 612 792]>>endobj\n";
    }
    const std::size_t xref_at = out.size();
    const int32_t total = 3 + n;
    out += "xref\n0 " + std::to_string(total) + "\n";
    char line[32];
    std::snprintf(line, sizeof(line), "%010u 65535 f \n", 0u);
    out += line;
    for (int32_t i = 1; i < total; ++i) {
        std::snprintf(line, sizeof(line), "%010zu 00000 n \n",
                      offsets[static_cast<std::size_t>(i)]);
        out += line;
    }
    out += "trailer<</Size " + std::to_string(total) + "/Root 1 0 R>>\nstartxref\n" +
           std::to_string(xref_at) + "\n%%EOF";
    return out;
}

// JsonBuf
//
// Backed by std::string with std::to_chars for numerics: no iostream, no
// locale, no format-string parsing. Numbers render shortest-round-trip; the
// JVM reads them through Double/Float.parseFloat (which accepts scientific
// notation), so output is safe across libstdc++/libc++/MSVC float-to-chars
// differences.

class JsonBuf {
    std::string s_;

   public:
    explicit JsonBuf(std::size_t reserve = 256) {
        s_.reserve(reserve);
    }

    JsonBuf& operator<<(std::string_view v) {
        s_ += v;
        return *this;
    }
    JsonBuf& operator<<(char c) {
        s_.push_back(c);
        return *this;
    }

    template <std::integral T>
    JsonBuf& operator<<(T v) {
        append(v);
        return *this;
    }
    template <std::floating_point T>
    JsonBuf& operator<<(T v) {
        append(v);
        return *this;
    }

    // Hand the built JSON to the JVM as a malloc'd, NUL-terminated C string.
    [[nodiscard]] char* release() {
        // std::string::data() is NUL-terminated since C++11 - copy once.
        const auto len = s_.size() + 1;
        char* out = static_cast<char*>(std::malloc(len));
        if (out) std::memcpy(out, s_.data(), len);
        return out;
    }

   private:
    template <std::integral T>
    void append(T v) {
        std::array<char, 24> buf{};
        auto [end, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), v);
        if (ec == std::errc{}) s_.append(buf.data(), static_cast<std::size_t>(end - buf.data()));
    }
    template <std::floating_point T>
    void append(T v) {
        std::array<char, 32> buf{};
        auto [end, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), v);
        if (ec == std::errc{}) s_.append(buf.data(), static_cast<std::size_t>(end - buf.data()));
    }
};

// Escape a string for inclusion inside a JSON string literal.
[[nodiscard]] std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '"' || c == '\\') out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

// Count non-overlapping occurrences of needle in haystack.
int count_occurrences(std::string_view haystack, std::string_view needle, bool case_sensitive) {
    if (needle.empty()) return 0;
    if (case_sensitive) {
        int count = 0;
        for (std::size_t pos = 0; (pos = haystack.find(needle, pos)) != std::string_view::npos;
             pos += needle.size())
            ++count;
        return count;
    }
    auto lower = [](std::string_view s) {
        std::string out(s);
        std::ranges::transform(out, out.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return out;
    };
    const std::string h = lower(haystack);
    const std::string n = lower(needle);
    int count = 0;
    for (std::size_t pos = 0; (pos = h.find(n, pos)) != std::string::npos; pos += n.size()) ++count;
    return count;
}

// Common "native feature not compiled in" sentinel for byte-out functions.
[[nodiscard]] int32_t fail_native_bytes(uint8_t** out_ptr, int64_t* out_len) noexcept {
    if (out_ptr) *out_ptr = nullptr;
    if (out_len) *out_len = 0;
    return JPDFIUM_ERR_NATIVE;
}

struct StubDoc {
    std::string path;
    std::vector<uint8_t> bytes;
    bool hasMutatedRedaction = false;
    std::set<int64_t> incompleteRedactionPages;
    bool sanitizeOnSave = false;
    int32_t unappliedRedactMarksCount = 0;
    std::unordered_map<int32_t, int> pagePendingMarks;
    // Logical page -> REDACT rects, restored into the handle-keyed map on page reopen.
    std::unordered_map<int32_t, std::vector<std::array<float, 4>>> pageRedactRects;
    std::string sanitizeReport;
    int32_t pageCount = 3;

    int32_t unappliedMarks() const {
        return unappliedRedactMarksCount;
    }

    bool hasIncompleteRedaction() const {
        return !incompleteRedactionPages.empty();
    }
};

struct StubPattern {
    std::string regex;
};

struct StubFlashText {
    std::vector<std::pair<std::string, std::string>> keywords;
};

std::unordered_map<int64_t, StubDoc> g_docs;
std::unordered_map<int64_t, std::string> g_page_text;
std::unordered_map<int64_t, int> g_page_annots;  // page -> pending REDACT count
// page -> created rects, parallel to g_page_annots (same invariant: size == count)
std::unordered_map<int64_t, std::vector<std::array<float, 4>>> g_page_redact_rects;
std::unordered_map<int64_t, int64_t> g_page_doc;  // page -> owning doc handle
std::unordered_map<int64_t, int32_t> g_page_idx;  // page -> page index in doc
std::unordered_map<int64_t, StubPattern> g_pcre;
std::unordered_map<int64_t, StubFlashText> g_flash;

int64_t g_next_doc = 12345;
int64_t g_next_page = 99000;
int64_t g_next_pcre = 77001;
int64_t g_next_flash = 88001;

}  // namespace

// Core Document Functions

int32_t jpdfium_init_ex(int32_t) noexcept {
    return 0;
}

uint32_t jpdfium_abi_version() JPDFIUM_NOEXCEPT {
    return JPDFIUM_ABI_VERSION;
}

int64_t jpdfium_abi_query(int32_t query) JPDFIUM_NOEXCEPT {
    // The stub links no PDFium headers; these mirror FS_RECTF
    // {float left, top, right, bottom}, FS_MATRIX {a,b,c,d,e,f}, and
    // FPDF_FILEWRITE {version + WriteBlock} geometry exactly enough for the
    // Java handshake to distinguish stub from real builds.
    switch (query) {
        case JPDFIUM_ABI_QUERY_PTR_SIZE:
            return static_cast<int64_t>(sizeof(void*));
        case JPDFIUM_ABI_QUERY_RECTF_SIZE:
            return 16;
        case JPDFIUM_ABI_QUERY_RECTF_RIGHT_OFFSET:
            return 8;
        case JPDFIUM_ABI_QUERY_ULONG_SIZE:
            return static_cast<int64_t>(sizeof(unsigned long));
        case JPDFIUM_ABI_QUERY_RECTF_LEFT_OFFSET:
            return 0;
        case JPDFIUM_ABI_QUERY_RECTF_BOTTOM_OFFSET:
            return 12;
        case JPDFIUM_ABI_QUERY_RECTF_TOP_OFFSET:
            return 4;
        case JPDFIUM_ABI_QUERY_MATRIX_SIZE:
            return 24;
        case JPDFIUM_ABI_QUERY_FILEWRITE_SIZE:
            // version(int) + padding + function pointer. Cast the operand, not
            // the product: sizeof yields size_t, and casting the widened
            // product to int64_t is a misplaced widening cast.
            return static_cast<int64_t>(sizeof(void*)) * 2;
        case JPDFIUM_ABI_QUERY_FILEWRITE_VERSION:
            return 1;
        case JPDFIUM_ABI_QUERY_HAS_SKIA:
        case JPDFIUM_ABI_QUERY_HAS_QPDF:
            return 0;
        default:
            return -1;
    }
}
int32_t jpdfium_active_renderer() noexcept {
    return 0;
}
int32_t jpdfium_init() noexcept {
    return JPDFIUM_OK;
}
void jpdfium_destroy() noexcept {}

int32_t jpdfium_doc_create(int64_t* handle) {
    if (!handle) return JPDFIUM_ERR_INVALID;
    *handle = g_next_doc++;
    StubDoc doc;
    g_docs[*handle] = std::move(doc);
    return JPDFIUM_OK;
}

int32_t jpdfium_doc_open(const char* path, int64_t* handle) {
    if (!path || !*path || !handle) return JPDFIUM_ERR_INVALID;
    // Read the file to sniff the page count, so path-opened documents report
    // the same counts as byte-opened ones. Content itself is not retained;
    // saves re-read the path like the byte path keeps its copy.
    FilePtr f(std::fopen(path, "rb"));
    if (!f) return JPDFIUM_ERR_IO;
    std::fseek(f.get(), 0, SEEK_END);
    const long sz = std::ftell(f.get());
    if (sz < 0) return JPDFIUM_ERR_IO;
    std::vector<uint8_t> bytes(static_cast<std::size_t>(sz));
    std::fseek(f.get(), 0, SEEK_SET);
    if (!bytes.empty() && std::fread(bytes.data(), 1, bytes.size(), f.get()) != bytes.size()) {
        return JPDFIUM_ERR_IO;
    }
    if (!stub_is_pdf(bytes.data(), static_cast<int64_t>(bytes.size()))) return JPDFIUM_ERR_INVALID;
    *handle = g_next_doc++;
    StubDoc doc;
    doc.path = path;
    const int32_t sniffed = stub_effective_pages(bytes.data(), static_cast<int64_t>(bytes.size()));
    if (sniffed > 0) doc.pageCount = sniffed;
    g_docs[*handle] = std::move(doc);
    return JPDFIUM_OK;
}

int32_t jpdfium_doc_open_bytes(const uint8_t* data, int64_t len, int64_t* handle) {
    if (!data || !handle || len <= 0) return JPDFIUM_ERR_INVALID;
    if (!stub_is_pdf(data, len)) return JPDFIUM_ERR_INVALID;
    *handle = g_next_doc++;
    StubDoc doc;
    doc.bytes.assign(data, data + len);

    // Sniff page count if present in PDF (/Count N or /Type /Page)
    std::string_view sv(reinterpret_cast<const char*>(data), static_cast<std::size_t>(len));
    if (sv.find("/Type /Pages") != std::string_view::npos) {
        auto countPos = sv.find("/Count ");
        if (countPos != std::string_view::npos) {
            // Saturate like stub_effective_pages: a long digit run would wrap
            // a signed int, which is undefined behaviour and halts UBSan.
            int64_t parsedCount = 0;
            const char* p = sv.data() + countPos + 7;
            while (p < sv.data() + sv.size() && *p >= '0' && *p <= '9') {
                parsedCount = parsedCount * 10 + (*p - '0');
                if (parsedCount > INT32_MAX) break;
                ++p;
            }
            if (parsedCount > 0 && parsedCount <= INT32_MAX) {
                doc.pageCount = static_cast<int32_t>(parsedCount);
            }
        }
    }
    int64_t newHandle = *handle;
    g_docs[newHandle] = std::move(doc);
    // Empty-page shortcut: a single empty stream must not mark a multi-page
    // document empty (populated pages would report zero chars). Only apply
    // when the fixture shows no text content at all (no BT/Tj operators).
    bool hasEmptyStream = sv.find("stream\nendstream") != std::string_view::npos ||
                          sv.find("stream\r\nendstream") != std::string_view::npos ||
                          sv.find("/Length 0") != std::string_view::npos;
    bool hasTextOps = sv.find("BT") != std::string_view::npos ||
                      sv.find("Tj") != std::string_view::npos ||
                      sv.find("TJ") != std::string_view::npos;
    if (hasEmptyStream && !hasTextOps) {
        g_page_text[newHandle] = "";
    }
    return JPDFIUM_OK;
}

int32_t jpdfium_doc_open_bytes_protected(const uint8_t* data, int64_t len, const char*,
                                         int64_t* handle) {
    return jpdfium_doc_open_bytes(data, len, handle);
}

int32_t jpdfium_doc_open_protected(const char* path, const char*, int64_t* handle) {
    return jpdfium_doc_open(path, handle);
}

int32_t jpdfium_doc_page_count(int64_t handle, int32_t* count) {
    if (!count) return JPDFIUM_ERR_INVALID;
    auto it = g_docs.find(handle);
    if (it == g_docs.end()) return JPDFIUM_ERR_INVALID;
    *count = it->second.pageCount > 0 ? it->second.pageCount : 3;
    return JPDFIUM_OK;
}

// Process id, per platform. Windows has no getpid(); _getpid() is the MSVC and
// MinGW spelling and lives in <process.h>.
long stub_pid() {
#if defined(_WIN32)
    return static_cast<long>(_getpid());
#else
    return static_cast<long>(::getpid());
#endif
}

// Sibling staging + rename publish, mirroring the real bridge: a refused save
// must never remove or truncate a file that already exists at the destination.
bool stub_publish_staged(const char* staging, const char* destination) {
    if (std::rename(staging, destination) == 0) return true;
    std::remove(staging);
    return false;
}

int32_t jpdfium_doc_save(int64_t handle, const char* output_path) {
    auto it = g_docs.find(handle);
    if (it == g_docs.end()) return JPDFIUM_OK;
    const auto& doc = it->second;
    if (doc.hasIncompleteRedaction()) return JPDFIUM_ERR_REDACT_INCOMPLETE;
    if (doc.unappliedMarks() > 0) return JPDFIUM_ERR_UNCOMMITTED_MARKS;
    // Alias protection, same as the real bridge: writing over the document's
    // own backing file would destroy the input it is still reading from. The
    // stub tracks sourcePath, so it can express this.
    if (!doc.path.empty() && output_path &&
        doc.path == std::filesystem::absolute(output_path).lexically_normal().string()) {
        return JPDFIUM_ERR_INVALID;
    }

    if (it->second.hasMutatedRedaction && it->second.sanitizeOnSave) {
        it->second.sanitizeReport =
            "{\"annots_removed\":1,\"fields_blanked\":0,\"outlines_blanked\":0,"
            "\"info_removed\":true,\"xmp_scrubbed\":true,\"tounicode_filtered\":0,\"fonts_subset\":"
            "0}";
    }

    // Serialize into a sibling staging file and publish by rename so a refused
    // save leaves an existing destination untouched, as the real bridge does.
    // Sized read, like every other copy in this stub: a chunked read loop
    // leaves the analyzer unable to prove the stream position stays valid.
    std::vector<uint8_t> payload;
    if (!doc.path.empty()) {
        FilePtr in(std::fopen(doc.path.c_str(), "rb"));
        if (in) {
            std::fseek(in.get(), 0, SEEK_END);
            const long sz = std::ftell(in.get());
            std::fseek(in.get(), 0, SEEK_SET);
            if (sz < 0) return JPDFIUM_ERR_IO;
            payload.resize(static_cast<std::size_t>(sz));
            if (!payload.empty() &&
                std::fread(payload.data(), 1, payload.size(), in.get()) != payload.size()) {
                return JPDFIUM_ERR_IO;
            }
        }
    } else if (!doc.bytes.empty()) {
        payload.assign(doc.bytes.begin(), doc.bytes.end());
    }
    // Unique per attempt: a fixed suffix would let two concurrent saves to
    // the same destination clobber each other's staging file and then rename
    // it away. Exclusive creation turns a planted entry into a retry with a
    // fresh suffix instead of a truncation through it; persistent contention
    // still fails closed below.
    static std::atomic<unsigned> counter{0};
    std::string staging;
    if (!payload.empty()) {
        FilePtr out;
        for (int attempt = 0; attempt < 32 && !out; ++attempt) {
            const unsigned seq = counter.fetch_add(1, std::memory_order_relaxed);
            staging = std::string(output_path) + ".jpdfium-save-" + std::to_string(stub_pid()) +
                      "-" + std::to_string(seq) + ".tmp";
            out = safe_fopen_exclusive(staging.c_str());
            if (!out && errno != EEXIST) break;
        }
        if (!out) return JPDFIUM_ERR_IO;
        if (std::fwrite(payload.data(), 1, payload.size(), out.get()) != payload.size()) {
            out.reset();
            std::remove(staging.c_str());
            return JPDFIUM_ERR_IO;
        }
        out.reset();
    }
    if (!stub_publish_staged(staging.c_str(), output_path)) return JPDFIUM_ERR_IO;
    return JPDFIUM_OK;
}

int32_t jpdfium_doc_save_bytes(int64_t handle, uint8_t** data, int64_t* len) {
    constexpr std::string_view stub = "%PDF-1.4 stub";
    auto return_stub = [&]() -> int32_t {
        *len = static_cast<int64_t>(stub.size());
        *data = dup_bytes(stub.data(), stub.size());
        return JPDFIUM_OK;
    };

    auto it = g_docs.find(handle);
    if (it == g_docs.end()) return return_stub();
    const auto& doc = it->second;
    if (doc.hasIncompleteRedaction()) return JPDFIUM_ERR_REDACT_INCOMPLETE;
    if (doc.unappliedMarks() > 0) return JPDFIUM_ERR_UNCOMMITTED_MARKS;

    if (it->second.hasMutatedRedaction && it->second.sanitizeOnSave) {
        it->second.sanitizeReport =
            "{\"annots_removed\":1,\"fields_blanked\":0,\"outlines_blanked\":0,"
            "\"info_removed\":true,\"xmp_scrubbed\":true,\"tounicode_filtered\":0,\"fonts_subset\":"
            "0}";
    }

    if (!doc.bytes.empty()) {
        *len = static_cast<int64_t>(doc.bytes.size());
        *data = dup_bytes(doc.bytes.data(), doc.bytes.size());
        return *data ? JPDFIUM_OK : JPDFIUM_ERR_NATIVE;
    }
    if (!doc.path.empty()) {
        if (FilePtr in(std::fopen(doc.path.c_str(), "rb")); in) {
            std::fseek(in.get(), 0, SEEK_END);
            const long sz = std::ftell(in.get());
            std::fseek(in.get(), 0, SEEK_SET);
            if (sz >= 0) {
                auto* p = static_cast<uint8_t*>(std::malloc(static_cast<std::size_t>(sz)));
                if (p) {
                    const std::size_t n = std::fread(p, 1, static_cast<std::size_t>(sz), in.get());
                    *data = p;
                    *len = static_cast<int64_t>(n);
                    return JPDFIUM_OK;
                }
            }
        }
    }
    return return_stub();
}

int32_t jpdfium_doc_save_to_file(int64_t handle, const char* path, int64_t max_bytes,
                                 int64_t* out_bytes) {
    if (out_bytes) *out_bytes = 0;
    if (!path || !*path) return JPDFIUM_ERR_INVALID;
    if (max_bytes < 0) return JPDFIUM_ERR_INVALID;
    auto it = g_docs.find(handle);
    if (it == g_docs.end()) return JPDFIUM_OK;
    const auto& doc = it->second;

    // Enforce the budget before publishing, exactly like the real bridge: a
    // refused save must leave the destination untouched, not remove it.
    int64_t size = 0;
    if (!doc.path.empty()) {
        FilePtr in(std::fopen(doc.path.c_str(), "rb"));
        if (in) {
            std::fseek(in.get(), 0, SEEK_END);
            const long sz = std::ftell(in.get());
            if (sz < 0) return JPDFIUM_ERR_IO;
            size = sz;
        }
    } else if (!doc.bytes.empty()) {
        size = static_cast<int64_t>(doc.bytes.size());
    }
    if (max_bytes > 0 && size > max_bytes) return JPDFIUM_ERR_TOO_LARGE;

    int32_t rc = jpdfium_doc_save(handle, path);
    if (rc != JPDFIUM_OK) return rc;
    if (FilePtr in = FilePtr(std::fopen(path, "rb")); in) {
        if (out_bytes) {
            std::fseek(in.get(), 0, SEEK_END);
            const long sz = std::ftell(in.get());
            if (sz > 0) *out_bytes = static_cast<int64_t>(sz);
        }
        return JPDFIUM_OK;
    }
    // jpdfium_doc_save stub may succeed without writing (unknown handle);
    // report success with zero bytes only when the file truly exists.
    return JPDFIUM_ERR_IO;
}

void jpdfium_doc_close(int64_t handle) noexcept {
    // Per-page rectangles belong to their pages: they survive document
    // close (pages stay usable) and die at page close. The per-document
    // store dies here; page ownership entries stay.
    g_docs.erase(handle);
}

// Page Functions

int32_t jpdfium_doc_rotate_pages(int64_t, int32_t, int32_t) noexcept {
    return JPDFIUM_OK;
}

int32_t jpdfium_page_open(int64_t doc, int32_t idx, int64_t* handle) {
    if (!handle) return JPDFIUM_ERR_INVALID;
    auto dit = g_docs.find(doc);
    if (dit == g_docs.end()) return JPDFIUM_ERR_INVALID;
    const int32_t count = dit->second.pageCount > 0 ? dit->second.pageCount : 3;
    if (idx < 0 || idx >= count) return JPDFIUM_ERR_NOT_FOUND;
    *handle = g_next_page++;
    g_page_doc[*handle] = doc;  // remember owning doc for page_doc_raw_handle
    g_page_idx[*handle] = idx;
    {
        auto pit = dit->second.pagePendingMarks.find(idx);
        if (pit != dit->second.pagePendingMarks.end()) {
            g_page_annots[*handle] = pit->second;
        }
        auto rit = dit->second.pageRedactRects.find(idx);
        if (rit != dit->second.pageRedactRects.end()) {
            g_page_redact_rects[*handle] = rit->second;
            dit->second.pageRedactRects.erase(rit);
        }
    }
    if (auto tit = g_page_text.find(doc); tit != g_page_text.end()) {
        g_page_text[*handle] = tit->second;
    }
    return JPDFIUM_OK;
}

int32_t jpdfium_page_width(int64_t page, float* w) {
    if (!w || g_page_doc.find(page) == g_page_doc.end()) return JPDFIUM_ERR_INVALID;
    *w = 595.0f;
    return JPDFIUM_OK;
}
int32_t jpdfium_page_height(int64_t page, float* h) {
    if (!h || g_page_doc.find(page) == g_page_doc.end()) return JPDFIUM_ERR_INVALID;
    *h = 842.0f;
    return JPDFIUM_OK;
}
int32_t jpdfium_page_info(int64_t page, float* w, float* h) {
    if (!w || !h || g_page_doc.find(page) == g_page_doc.end()) return JPDFIUM_ERR_INVALID;
    *w = 595.0f;
    *h = 842.0f;
    return JPDFIUM_OK;
}

void jpdfium_page_close(int64_t handle) noexcept {
    if (auto dit = g_page_doc.find(handle); dit != g_page_doc.end()) {
        if (auto pit = g_page_idx.find(handle); pit != g_page_idx.end()) {
            if (auto ait = g_page_annots.find(handle); ait != g_page_annots.end()) {
                // find(), not operator[]: this close path is noexcept, and
                // inserting into a map could throw and terminate the process.
                auto docIt = g_docs.find(dit->second);
                if (docIt != g_docs.end()) {
                    auto pendingIt = docIt->second.pagePendingMarks.find(pit->second);
                    if (pendingIt != docIt->second.pagePendingMarks.end()) {
                        pendingIt->second = ait->second;
                    }
                }
            }
        }
    }
    // Park rectangles in the owning document so a reopen restores them and
    // doc close releases them, instead of leaking per closed handle.
    if (auto dit = g_page_doc.find(handle); dit != g_page_doc.end()) {
        if (auto pit = g_page_idx.find(handle); pit != g_page_idx.end()) {
            if (auto rit = g_page_redact_rects.find(handle); rit != g_page_redact_rects.end()) {
                try {
                    if (auto docIt = g_docs.find(dit->second); docIt != g_docs.end()) {
                        docIt->second.pageRedactRects[pit->second] = rit->second;
                    }
                } catch (...) {
                    // Allocation failure on a noexcept close path: drop
                    // the rects instead of parking them in the doc store.
                    g_page_redact_rects.erase(handle);
                }
            }
        }
    }
    g_page_redact_rects.erase(handle);
    g_page_text.erase(handle);
    g_page_annots.erase(handle);
    g_page_doc.erase(handle);
    g_page_idx.erase(handle);
}

int32_t jpdfium_render_page(int64_t, int32_t dpi, uint8_t** rgba, int32_t* w, int32_t* h) {
    if (!rgba || !w || !h || dpi == INT32_MIN) return JPDFIUM_ERR_INVALID;
    int32_t target_dpi = dpi < 0 ? -dpi : (dpi > 0 ? dpi : 72);
    int32_t width = static_cast<int32_t>(595.0f * static_cast<float>(target_dpi) / 72.0f);
    int32_t height = static_cast<int32_t>(842.0f * static_cast<float>(target_dpi) / 72.0f);
    if (width <= 0) width = 1;
    if (height <= 0) height = 1;
    *w = width;
    *h = height;
    *rgba = alloc_zeroed(static_cast<std::size_t>(width) * height * 4);
    return *rgba ? JPDFIUM_OK : JPDFIUM_ERR_NATIVE;
}

int32_t jpdfium_render_page_flags(int64_t page, int32_t dpi, int32_t /*flags*/, uint8_t** rgba,
                                  int32_t* w, int32_t* h) JPDFIUM_NOEXCEPT {
    return jpdfium_render_page(page, dpi, rgba, w, h);
}

static bool stubRenderArgsValid(uint8_t* target, uint64_t target_capacity, int32_t width,
                                int32_t height, int32_t stride, uint64_t* requiredOut) {
    if (!target || width <= 0 || height <= 0 || stride <= 0) return false;
    int64_t minStride = static_cast<int64_t>(width) * 4;
    if (minStride > INT32_MAX || static_cast<int64_t>(stride) < minStride) return false;
    uint64_t required =
        static_cast<uint64_t>(static_cast<int64_t>(stride)) * static_cast<uint64_t>(height);
    if (requiredOut) *requiredOut = required;
    return target_capacity >= required;
}

int32_t jpdfium_render_page_into(void*, uint8_t* target, uint64_t target_capacity, int32_t width,
                                 int32_t height, int32_t stride, int32_t) {
    uint64_t required = 0;
    if (!stubRenderArgsValid(target, target_capacity, width, height, stride, &required))
        return JPDFIUM_ERR_INVALID;
    std::memset(target, 0xFF, static_cast<std::size_t>(required));
    return JPDFIUM_OK;
}

int32_t jpdfium_render_page_form_into(void* page, void*, uint8_t* target, uint64_t target_capacity,
                                      int32_t width, int32_t height, int32_t stride,
                                      int32_t flags) {
    return jpdfium_render_page_into(page, target, target_capacity, width, height, stride, flags);
}

int32_t jpdfium_render_page_progressive_start(void*, uint8_t* target, uint64_t target_capacity,
                                              int32_t width, int32_t height, int32_t stride,
                                              int32_t, void* cancel_flag) JPDFIUM_NOEXCEPT {
    uint64_t required = 0;
    if (!stubRenderArgsValid(target, target_capacity, width, height, stride, &required))
        return JPDFIUM_ERR_INVALID;
    std::memset(target, 0xFF, static_cast<std::size_t>(required));
    if (cancel_flag && *static_cast<const int32_t*>(cancel_flag) != 0) {
        return JPDFIUM_RENDER_TOBECONTINUED;
    }
    return JPDFIUM_RENDER_DONE;
}

int32_t jpdfium_render_page_progressive_continue(void*, void* cancel_flag) JPDFIUM_NOEXCEPT {
    if (cancel_flag && *static_cast<const int32_t*>(cancel_flag) != 0) {
        return JPDFIUM_RENDER_TOBECONTINUED;
    }
    return JPDFIUM_RENDER_DONE;
}

void jpdfium_render_page_progressive_close(void*) JPDFIUM_NOEXCEPT {}

void jpdfium_free_buffer(uint8_t* buf) noexcept {
    std::free(buf);
}

// Text Extraction

// The fake text JSON depends only on STUB_TEXT, never on the page handle, so
// build it once and hand out copies. Rebuilding ~40 KB of JSON per call made
// the extractTextJson JMH benchmark measure repeated fake serialisation work
// instead of the Java call path, and added allocator-sensitive runner noise.
const std::string& stub_text_json() {
    static const std::string json = [] {
        JsonBuf j(STUB_TEXT.size() * 4);
        j << '[';
        float x = 10.0f, y = 800.0f;
        bool first = true;
        int idx = 0;
        for (unsigned char c : STUB_TEXT) {
            if (c == '\n') {
                y -= 15.0f;
                x = 10.0f;
                continue;
            }
            if (!first) j << ',';
            first = false;
            j << "{\"i\":" << idx++ << ",\"u\":" << static_cast<int>(c) << ",\"x\":" << x
              << ",\"y\":" << y << ",\"w\":7.0,\"h\":12.0,\"font\":\"Helvetica\",\"size\":12.0}";
            x += 7.0f;
        }
        j << ']';
        char* cstr = j.release();
        std::string s(cstr);
        std::free(cstr);
        return s;
    }();
    return json;
}

int32_t jpdfium_text_get_chars(int64_t page, char** json) {
    g_page_text[page] = STUB_TEXT;
    const std::string& s = stub_text_json();
    char* out = static_cast<char*>(std::malloc(s.size() + 1));
    if (!out) return JPDFIUM_ERR_NATIVE;
    std::memcpy(out, s.c_str(), s.size() + 1);
    *json = out;
    return JPDFIUM_OK;
}

int32_t jpdfium_text_find(int64_t, const char*, char** json) {
    *json = dup_cstring("[]");
    return JPDFIUM_OK;
}

void jpdfium_free_string(char* s) noexcept {
    std::free(s);
}

// Redaction

// Stub must reject the same degenerate geometry the real bridge rejects so
// native_smoke can validate the contract against either build variant.
namespace {
// Owning document for a page, or nullptr when the document is closed (or
// the page is unknown). Never inserts: a page that survives its document
// must not resurrect a closed document entry.
StubDoc* stubDocForPage(int64_t page) noexcept {
    auto dit = g_page_doc.find(page);
    if (dit == g_page_doc.end()) return nullptr;
    auto docIt = g_docs.find(dit->second);
    return docIt == g_docs.end() ? nullptr : &docIt->second;
}
}  // namespace

namespace {
bool stub_rect_invalid(float x, float y, float w, float h) {
    return !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h) ||
           w <= 0.0f || h <= 0.0f;
}
}  // namespace

// NOLINTNEXTLINE(bugprone-exception-escape)
int32_t jpdfium_redact_region(int64_t page, float x, float y, float w, float h, uint32_t,
                              int32_t remove_content) noexcept {
    if (remove_content == 0 || stub_rect_invalid(x, y, w, h))
        return JPDFIUM_ERR_INVALID;  // visual-only cover is banned
    if (StubDoc* doc = stubDocForPage(page)) doc->hasMutatedRedaction = true;
    return JPDFIUM_OK;
}
int32_t jpdfium_crop_remove_content(int64_t, float x, float y, float w, float h) noexcept {
    return stub_rect_invalid(x, y, w, h) ? JPDFIUM_ERR_INVALID : JPDFIUM_OK;
}
int32_t jpdfium_crop_remove_content_ex(int64_t, float x, float y, float w, float h,
                                       float margin) noexcept {
    return (!std::isfinite(margin) || margin < 0.0f || stub_rect_invalid(x, y, w, h))
               ? JPDFIUM_ERR_INVALID
               : JPDFIUM_OK;
}
int32_t jpdfium_page_mark_redacted(int64_t page) noexcept {
    try {
        if (StubDoc* doc = stubDocForPage(page)) doc->hasMutatedRedaction = true;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
    return JPDFIUM_OK;
}
int32_t jpdfium_page_mark_redaction_incomplete(int64_t page) noexcept {
    try {
        if (StubDoc* doc = stubDocForPage(page)) {
            doc->hasMutatedRedaction = true;
            doc->incompleteRedactionPages.insert(g_page_idx.at(page));
        }
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
    return JPDFIUM_OK;
}
int32_t jpdfium_page_clear_strict_crop_incomplete(int64_t page) noexcept {
    try {
        if (StubDoc* doc = stubDocForPage(page)) {
            doc->incompleteRedactionPages.erase(g_page_idx.at(page));
        }
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
    return JPDFIUM_OK;
}
// NOLINTNEXTLINE(bugprone-exception-escape)
int32_t jpdfium_redact_pattern(int64_t page, const char*, uint32_t,
                               int32_t remove_content) noexcept {
    if (remove_content == 0) return JPDFIUM_ERR_INVALID;  // visual-only cover is banned
    if (StubDoc* doc = stubDocForPage(page)) doc->hasMutatedRedaction = true;
    return JPDFIUM_OK;
}
// NOLINTNEXTLINE(bugprone-exception-escape)
int32_t jpdfium_redact_words(int64_t page, const char**, int32_t, uint32_t, float, int32_t, int32_t,
                             int32_t remove_content) noexcept {
    if (remove_content == 0) return JPDFIUM_ERR_INVALID;  // visual-only cover is banned
    if (StubDoc* doc = stubDocForPage(page)) doc->hasMutatedRedaction = true;
    return JPDFIUM_OK;
}

// NOLINTNEXTLINE(bugprone-exception-escape)
int32_t jpdfium_redact_words_ex(int64_t page, const char** words, int32_t word_count, uint32_t,
                                float, int32_t, int32_t, int32_t remove_content,
                                int32_t case_sensitive, int32_t* match_count) noexcept {
    if (remove_content == 0) return JPDFIUM_ERR_INVALID;  // visual-only cover is banned
    if (StubDoc* doc = stubDocForPage(page)) doc->hasMutatedRedaction = true;
    int matches = 0;
    std::string_view text = STUB_TEXT;
    if (auto it = g_page_text.find(page); it != g_page_text.end()) text = it->second;
    if (words) {
        for (int i = 0; i < word_count; ++i)
            if (words[i]) matches += count_occurrences(text, words[i], case_sensitive != 0);
    }
    if (match_count) *match_count = matches;
    return JPDFIUM_OK;
}

int32_t jpdfium_page_flatten(int64_t page) noexcept {
    return g_page_doc.find(page) == g_page_doc.end() ? JPDFIUM_ERR_INVALID : JPDFIUM_OK;
}
int32_t jpdfium_page_flatten_display(int64_t page) noexcept {
    return g_page_doc.find(page) == g_page_doc.end() ? JPDFIUM_ERR_INVALID : JPDFIUM_OK;
}
int32_t jpdfium_page_to_image(int64_t, int32_t, int32_t) {
    return JPDFIUM_OK;
}
int32_t jpdfium_page_to_image_nv(int64_t, int32_t, int32_t) {
    return JPDFIUM_OK;
}
int32_t jpdfium_doc_rebuild_clean(int64_t) JPDFIUM_NOEXCEPT {
    return JPDFIUM_OK;
}
int32_t jpdfium_page_replace_with_jpeg(int64_t, int32_t, const uint8_t*, int64_t, float,
                                       float) JPDFIUM_NOEXCEPT {
    return JPDFIUM_OK;
}
int32_t jpdfium_page_replace_with_jpeg_nv(int64_t, int32_t, const uint8_t*, int64_t, float,
                                          float) JPDFIUM_NOEXCEPT {
    return JPDFIUM_OK;
}
int32_t jpdfium_doc_verify_roundtrip(int64_t) JPDFIUM_NOEXCEPT {
    return JPDFIUM_OK;
}

int32_t jpdfium_doc_flatten_annotations(int64_t) noexcept {
    return JPDFIUM_OK;
}
int32_t jpdfium_doc_flatten_annotations_display(int64_t) noexcept {
    return JPDFIUM_OK;
}

int32_t jpdfium_doc_flatten_to_images(int64_t, int32_t) noexcept {
    return JPDFIUM_OK;
}

int32_t jpdfium_text_get_char_positions(int64_t page, char** json) {
    g_page_text[page] = STUB_TEXT;
    JsonBuf j(STUB_TEXT.size() * 4);
    j << '[';
    float x = 10.0f, y = 800.0f;
    bool first = true;
    int idx = 0;
    for (unsigned char c : STUB_TEXT) {
        if (c == '\n') {
            y -= 15.0f;
            x = 10.0f;
            continue;
        }
        if (!first) j << ',';
        first = false;
        j << "{\"i\":" << idx++ << ",\"u\":" << static_cast<int>(c) << ",\"ox\":" << x
          << ",\"oy\":" << y << ",\"l\":" << x << ",\"r\":" << (x + 7.0f)
          << ",\"b\":" << (y - 12.0f) << ",\"t\":" << y << "}";
        x += 7.0f;
    }
    j << ']';
    *json = j.release();
    return JPDFIUM_OK;
}

// PCRE2 Pattern Engine (std::regex stand-in)

int32_t jpdfium_pcre2_compile(const char* pattern, uint32_t, int64_t* handle) {
    *handle = g_next_pcre++;
    g_pcre[*handle] = {pattern ? pattern : ""};
    return JPDFIUM_OK;
}

int32_t jpdfium_pcre2_match_all(int64_t handle, const char* text, char** json_result) {
    auto it = g_pcre.find(handle);
    if (it == g_pcre.end() || !text || !*text) {
        *json_result = dup_cstring("[]");
        return JPDFIUM_OK;
    }
    try {
        std::regex re(it->second.regex, std::regex_constants::ECMAScript);
        std::string input(text);
        JsonBuf j(input.size() * 2);
        j << '[';
        bool first = true;
        for (auto mi = std::sregex_iterator(input.begin(), input.end(), re);
             mi != std::sregex_iterator(); ++mi) {
            if (!first) j << ',';
            first = false;
            j << "{\"start\":" << mi->position() << ",\"end\":" << (mi->position() + mi->length())
              << ",\"match\":\"" << json_escape(mi->str()) << "\"}";
        }
        j << ']';
        *json_result = j.release();
    } catch (...) {
        *json_result = dup_cstring("[]");
    }
    return JPDFIUM_OK;
}

void jpdfium_pcre2_free(int64_t handle) noexcept {
    g_pcre.erase(handle);
}

// Luhn

int32_t jpdfium_luhn_validate(const char* number) {
    if (!number) return 0;
    std::string_view sv(number);
    // Count digits first so the doubling parity is computed from the right.
    int n = 0;
    for (char c : sv)
        if (c >= '0' && c <= '9') ++n;
    if (n < 2) return 0;

    int sum = 0, seen = 0;
    for (char c : sv) {
        if (c < '0' || c > '9') continue;
        int d = c - '0';
        // Double every second digit counting from the rightmost (check) digit.
        if (((n - 1 - seen) & 1) != 0) {
            d *= 2;
            if (d > 9) d -= 9;
        }
        sum += d;
        ++seen;
    }
    return (sum % 10 == 0) ? 1 : 0;
}

// FlashText Dictionary NER

int32_t jpdfium_flashtext_create(int64_t* handle) {
    *handle = g_next_flash++;
    g_flash[*handle] = {};
    return JPDFIUM_OK;
}

int32_t jpdfium_flashtext_add_keyword(int64_t handle, const char* keyword, const char* label) {
    if (auto it = g_flash.find(handle); it != g_flash.end() && keyword && label)
        it->second.keywords.emplace_back(keyword, label);
    return JPDFIUM_OK;
}

int32_t jpdfium_flashtext_add_keywords_json(int64_t, const char*) {
    return JPDFIUM_OK;
}

int32_t jpdfium_flashtext_find(int64_t handle, const char* text, char** json_result) {
    if (!json_result) return JPDFIUM_ERR_INVALID;
    auto it = g_flash.find(handle);
    if (it == g_flash.end() || !text || !*text) {
        *json_result = dup_cstring("[]");
        return JPDFIUM_OK;
    }
    std::string_view input(text);
    JsonBuf j(input.size() * 2);
    j << '[';
    bool first = true;
    for (const auto& [kw, label] : it->second.keywords) {
        for (std::size_t pos = 0; (pos = input.find(kw, pos)) != std::string_view::npos;
             pos += kw.size()) {
            if (!first) j << ',';
            first = false;
            j << "{\"start\":" << static_cast<int64_t>(pos)
              << ",\"end\":" << (static_cast<int64_t>(pos) + static_cast<int64_t>(kw.size()))
              << ",\"keyword\":\"" << json_escape(kw) << "\",\"label\":\"" << json_escape(label)
              << "\"}";
        }
    }
    j << ']';
    *json_result = j.release();
    return JPDFIUM_OK;
}

void jpdfium_flashtext_free(int64_t handle) noexcept {
    g_flash.erase(handle);
}

// Font Normalization Pipeline stubs

int32_t jpdfium_font_get_data(int64_t, int32_t, uint8_t** data, int64_t* len) {
    if (!data || !len) return JPDFIUM_ERR_INVALID;
    *len = 4;
    *data = alloc_zeroed(4);
    return JPDFIUM_OK;
}

int32_t jpdfium_font_classify(const uint8_t*, int64_t, char** json) {
    if (!json) return JPDFIUM_ERR_INVALID;
    *json = dup_cstring(
        "{\"type\":\"TrueType\",\"sfnt\":true,\"has_cmap\":true,"
        "\"num_glyphs\":245,\"units_per_em\":2048,\"has_kerning\":false,"
        "\"is_subset\":false}");
    return JPDFIUM_OK;
}

int32_t jpdfium_font_fix_tounicode(int64_t, int32_t, int32_t* fonts_fixed) {
    if (fonts_fixed) *fonts_fixed = 0;
    return JPDFIUM_OK;
}

int32_t jpdfium_font_repair_widths(int64_t, int32_t, int32_t* fonts_fixed) {
    if (fonts_fixed) *fonts_fixed = 0;
    return JPDFIUM_OK;
}

int32_t jpdfium_font_normalize_page(int64_t, int32_t, char** json) {
    if (!json) return JPDFIUM_ERR_INVALID;
    *json = dup_cstring(
        "{\"fonts_processed\":0,\"tounicode_fixed\":0,"
        "\"widths_repaired\":0,\"type1_converted\":0,\"resubset\":0}");
    return JPDFIUM_OK;
}

int32_t jpdfium_font_subset(const uint8_t* font_data, int64_t font_len, const uint32_t*, int32_t,
                            int32_t, uint8_t** out_data, int64_t* out_len) {
    if (!font_data || font_len <= 0) {
        if (out_data) *out_data = nullptr;
        if (out_len) *out_len = 0;
        return JPDFIUM_OK;
    }
    *out_len = font_len;
    *out_data = dup_bytes(font_data, static_cast<std::size_t>(font_len));
    return *out_data ? JPDFIUM_OK : JPDFIUM_ERR_NATIVE;
}

int32_t jpdfium_font_covers_text(const uint8_t*, int64_t, const int32_t*, int32_t count,
                                 uint8_t* out_covered) {
    if (!out_covered || count <= 0) return JPDFIUM_ERR_INVALID;
    std::memset(out_covered, 1, static_cast<std::size_t>(count));
    return JPDFIUM_OK;
}

int32_t jpdfium_text_shape(const uint8_t*, int64_t, const char*, float, char** json) {
    if (!json) return JPDFIUM_ERR_INVALID;
    *json = dup_cstring("[]");
    return JPDFIUM_OK;
}

// Glyph-Level Redaction stub

int32_t jpdfium_redact_glyph_aware(int64_t, const char**, int32_t, uint32_t, float, uint32_t,
                                   int32_t* match_count, char** result_json) {
    if (match_count) *match_count = 0;
    *result_json = dup_cstring("[]");
    return JPDFIUM_OK;
}

// XMP Metadata Redaction stubs

int32_t jpdfium_xmp_redact_patterns(int64_t, const char**, int32_t, int32_t* fields_redacted) {
    if (fields_redacted) *fields_redacted = 0;
    return JPDFIUM_OK;
}

int32_t jpdfium_xmp_redact_snapshot(int64_t, char** path, int64_t* mutation_revision) {
    if (!path || !mutation_revision) return JPDFIUM_ERR_INVALID;
    *path = nullptr;
    *mutation_revision = 0;
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
    if (ec) return JPDFIUM_ERR_IO;
    static std::atomic<uint64_t> sequence{0};
    for (uint64_t attempt = 0; attempt < 32; ++attempt) {
        const std::filesystem::path candidate =
            dir / ("jpdfium-stub-xmp-" + std::to_string(sequence.fetch_add(1)) + ".pdf");
        if (std::filesystem::exists(candidate, ec)) continue;
        std::ofstream file(candidate, std::ios::binary | std::ios::trunc);
        if (!file) continue;
        file.close();
        *path = dup_cstring(candidate.string());
        return *path ? JPDFIUM_OK : JPDFIUM_ERR_ALLOC;
    }
    return JPDFIUM_ERR_IO;
}

int32_t jpdfium_xmp_redact_file(const char*, const char**, int32_t, char** output_path,
                                int32_t* fields_redacted) {
    if (output_path) *output_path = nullptr;
    if (fields_redacted) *fields_redacted = 0;
    return JPDFIUM_OK;
}

int32_t jpdfium_xmp_redact_commit(int64_t, const char*, int64_t, int32_t* fields_redacted) {
    if (fields_redacted) *fields_redacted = 0;
    return JPDFIUM_OK;
}

int32_t jpdfium_metadata_strip(int64_t, const char**, int32_t) {
    return JPDFIUM_OK;
}

int32_t jpdfium_metadata_strip_all(int64_t) {
    return JPDFIUM_OK;
}

int32_t jpdfium_strip_fonts(int64_t, int32_t* fonts_removed) {
    if (fonts_removed) *fonts_removed = 0;
    return JPDFIUM_OK;
}

// ICU4C stubs

int32_t jpdfium_icu_normalize_nfc(const char* text, char** result) {
    *result = dup_cstring(text ? text : "");
    return JPDFIUM_OK;
}

int32_t jpdfium_icu_break_sentences(const char* text, char** json_result) {
    if (!text || !*text) {
        *json_result = dup_cstring("[]");
        return JPDFIUM_OK;
    }
    std::string_view sv(text);
    JsonBuf j(sv.size() * 2 + 64);
    j << "[{\"start\":0,\"end\":" << static_cast<int64_t>(sv.size()) << ",\"text\":\""
      << json_escape(sv) << "\"}]";
    *json_result = j.release();
    return JPDFIUM_OK;
}

int32_t jpdfium_icu_bidi_reorder(const char* text, char** result) {
    *result = dup_cstring(text ? text : "");
    return JPDFIUM_OK;
}

// Annotation-Based Redaction (Mark -> Commit)

// NOLINTNEXTLINE(bugprone-exception-escape)
int32_t jpdfium_annot_create_redact(int64_t page, float x, float y, float w, float h, uint32_t,
                                    int32_t* annot_index) noexcept {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h))
        return JPDFIUM_ERR_INVALID;
    int idx = g_page_annots[page]++;
    g_page_redact_rects[page].push_back({x, y, w, h});
    if (annot_index) *annot_index = idx;
    if (StubDoc* doc = stubDocForPage(page)) {
        doc->unappliedRedactMarksCount++;
        if (auto pit = g_page_idx.find(page); pit != g_page_idx.end()) {
            doc->pagePendingMarks[pit->second] = g_page_annots[page];
        }
    }
    return JPDFIUM_OK;
}

// NOLINTNEXTLINE(bugprone-exception-escape)
int32_t jpdfium_redact_mark_words(int64_t page, const char** words, int32_t word_count, float,
                                  int32_t, int32_t, int32_t case_sensitive, uint32_t,
                                  int32_t* match_count) noexcept {
    int matches = 0;
    std::string_view text = STUB_TEXT;
    if (auto it = g_page_text.find(page); it != g_page_text.end()) text = it->second;
    if (words) {
        for (int i = 0; i < word_count; ++i)
            if (words[i]) matches += count_occurrences(text, words[i], case_sensitive != 0);
    }
    g_page_annots[page] += matches;
    for (int i = 0; i < matches; ++i) g_page_redact_rects[page].push_back({0.f, 0.f, 0.f, 0.f});
    if (match_count) *match_count = matches;
    if (StubDoc* doc = stubDocForPage(page)) {
        doc->unappliedRedactMarksCount += matches;
        if (auto pit = g_page_idx.find(page); pit != g_page_idx.end()) {
            doc->pagePendingMarks[pit->second] = g_page_annots[page];
        }
    }
    return JPDFIUM_OK;
}

int32_t jpdfium_annot_count_redacts(int64_t page, int32_t* count) noexcept {
    if (count) {
        if (auto it = g_page_annots.find(page); it != g_page_annots.end())
            *count = it->second;
        else
            *count = 0;
    }
    return JPDFIUM_OK;
}

int32_t jpdfium_annot_get_redacts_json(int64_t page, char** json) noexcept {
    std::string out = "[";
    bool first = true;
    if (auto it = g_page_redact_rects.find(page); it != g_page_redact_rects.end()) {
        char buf[160];
        for (size_t i = 0; i < it->second.size(); ++i) {
            const auto& r = it->second[i];
            std::snprintf(buf, sizeof(buf), "%s{\"idx\":%zu,\"x\":%g,\"y\":%g,\"w\":%g,\"h\":%g}",
                          first ? "" : ",", i, static_cast<double>(r[0]), static_cast<double>(r[1]),
                          static_cast<double>(r[2]), static_cast<double>(r[3]));
            out += buf;
            first = false;
        }
    }
    out += "]";
    *json = dup_cstring(out);
    return JPDFIUM_OK;
}

// NOLINTNEXTLINE(bugprone-exception-escape)
int32_t jpdfium_annot_remove_redact(int64_t page, int32_t annot_index) noexcept {
    // Reject out-of-range indices before touching either store, matching the
    // real implementation; decrementing the count alone desyncs the two.
    auto rit = g_page_redact_rects.find(page);
    if (rit == g_page_redact_rects.end() || annot_index < 0 ||
        static_cast<size_t>(annot_index) >= rit->second.size()) {
        return JPDFIUM_ERR_NOT_FOUND;
    }
    rit->second.erase(rit->second.begin() + annot_index);
    if (auto it = g_page_annots.find(page); it != g_page_annots.end() && it->second > 0) {
        --it->second;
        if (StubDoc* doc = stubDocForPage(page)) {
            doc->unappliedRedactMarksCount = std::max(0, doc->unappliedRedactMarksCount - 1);
            if (auto pit = g_page_idx.find(page); pit != g_page_idx.end()) {
                doc->pagePendingMarks[pit->second] = it->second;
            }
        }
    }
    return JPDFIUM_OK;
}

// NOLINTNEXTLINE(bugprone-exception-escape)
int32_t jpdfium_annot_clear_redacts(int64_t page) noexcept {
    int count = 0;
    if (auto it = g_page_annots.find(page); it != g_page_annots.end()) {
        count = it->second;
        g_page_annots.erase(it);
    }
    g_page_redact_rects.erase(page);
    if (StubDoc* doc = stubDocForPage(page)) {
        doc->unappliedRedactMarksCount = std::max(0, doc->unappliedRedactMarksCount - count);
        if (auto pit = g_page_idx.find(page); pit != g_page_idx.end()) {
            doc->pagePendingMarks.erase(pit->second);
            doc->pageRedactRects.erase(pit->second);
        }
        if (count > 0) doc->hasMutatedRedaction = true;
    }
    return JPDFIUM_OK;
}

// NOLINTNEXTLINE(bugprone-exception-escape)
int32_t jpdfium_redact_commit(int64_t page, uint32_t, int32_t remove_content,
                              int32_t* commit_count) noexcept {
    if (remove_content == 0) return JPDFIUM_ERR_INVALID;  // visual-only cover is banned
    int pending = 0;
    if (auto it = g_page_annots.find(page); it != g_page_annots.end()) {
        pending = it->second;
        g_page_annots.erase(it);
    }
    g_page_redact_rects.erase(page);
    if (StubDoc* doc = stubDocForPage(page)) {
        doc->unappliedRedactMarksCount = std::max(0, doc->unappliedRedactMarksCount - pending);
        if (auto pit = g_page_idx.find(page); pit != g_page_idx.end()) {
            doc->pagePendingMarks.erase(pit->second);
            doc->pageRedactRects.erase(pit->second);
        }
        doc->hasMutatedRedaction = true;
    }
    if (commit_count) *commit_count = pending;
    return JPDFIUM_OK;
}

void jpdfium_set_image_decoder(jpdfium_image_decoder_fn) noexcept {}

int32_t jpdfium_doc_sanitize_report(int64_t doc, char** json) noexcept {
    auto it = g_docs.find(doc);
    if (it == g_docs.end() || !json) return JPDFIUM_ERR_INVALID;
    const std::string& rep = it->second.sanitizeReport;
    char* out = static_cast<char*>(std::malloc(rep.size() + 1));
    if (!out) return JPDFIUM_ERR_NATIVE;
    std::memcpy(out, rep.data(), rep.size());
    out[rep.size()] = 0;
    *json = out;
    return JPDFIUM_OK;
}

int32_t jpdfium_doc_set_sanitize_on_save(int64_t doc, int32_t enable) noexcept {
    auto it = g_docs.find(doc);
    if (it != g_docs.end()) {
        it->second.sanitizeOnSave = (enable != 0);
    }
    return JPDFIUM_OK;
}

// NOLINTNEXTLINE(bugprone-exception-escape)
int32_t jpdfium_doc_save_incremental(int64_t handle, uint8_t** data, int64_t* len) noexcept {
    auto it = g_docs.find(handle);
    if (it != g_docs.end()) {
        if (!it->second.incompleteRedactionPages.empty()) return JPDFIUM_ERR_REDACT_INCOMPLETE;
        if (it->second.hasMutatedRedaction) return JPDFIUM_ERR_REDACTED_SAVE;
        if (it->second.unappliedMarks() > 0) return JPDFIUM_ERR_UNCOMMITTED_MARKS;
    }
    return jpdfium_doc_save_bytes(handle, data, len);
}

extern "C" JPDFIUM_EXPORT int32_t jpdfium_doc_save_incremental_to_file(
    int64_t handle, const char* path, int64_t max_bytes, int64_t* out_bytes) noexcept {
    try {
        auto it = g_docs.find(handle);
        if (it != g_docs.end()) {
            if (!it->second.incompleteRedactionPages.empty()) return JPDFIUM_ERR_REDACT_INCOMPLETE;
            if (it->second.hasMutatedRedaction) return JPDFIUM_ERR_REDACTED_SAVE;
            if (it->second.unappliedMarks() > 0) return JPDFIUM_ERR_UNCOMMITTED_MARKS;
        }
        return jpdfium_doc_save_to_file(handle, path, max_bytes, out_bytes);
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

extern "C" JPDFIUM_EXPORT int32_t jpdfium_qpdf_reorder_pages(const uint8_t*, int64_t,
                                                             const int32_t*, int32_t, uint8_t**,
                                                             int64_t*) noexcept {
    return -1;
}

extern "C" JPDFIUM_EXPORT int32_t jpdfium_qpdf_reorder_pages_file(const char*, const int32_t*,
                                                                  int32_t, const char*) noexcept {
    return -1;
}

extern "C" JPDFIUM_EXPORT int32_t jpdfium_qpdf_extract_ranges_files_ex(const char*, const int32_t*,
                                                                       const int32_t*, int32_t,
                                                                       const char* const*,
                                                                       int32_t) noexcept {
    return -1;
}

static uint64_t g_stub_raw_doc = 0;

int64_t jpdfium_doc_raw_handle(int64_t) noexcept {
    return static_cast<int64_t>(reinterpret_cast<uintptr_t>(&g_stub_raw_doc));
}

int64_t jpdfium_page_raw_handle(int64_t page) noexcept {
    return page;
}

int64_t jpdfium_page_doc_raw_handle(int64_t) noexcept {
    return static_cast<int64_t>(reinterpret_cast<uintptr_t>(&g_stub_raw_doc));
}

int32_t jpdfium_has_rust(void) {
    return 0;
}

int32_t jpdfium_rust_compress_pdf(const uint8_t*, int64_t, uint8_t** out_ptr, int64_t* out_len,
                                  int32_t) {
    return fail_native_bytes(out_ptr, out_len);
}

int32_t jpdfium_rust_repair_lopdf(const uint8_t*, int64_t, uint8_t** out_ptr, int64_t* out_len) {
    return fail_native_bytes(out_ptr, out_len);
}

int32_t jpdfium_rust_resize_pixels(const uint8_t*, int64_t, int32_t, int32_t, int32_t, int32_t,
                                   int32_t, uint8_t** out_ptr, int64_t* out_len) {
    return fail_native_bytes(out_ptr, out_len);
}

int32_t jpdfium_rust_unpack_pixels(const uint8_t*, int32_t, int32_t, int64_t, int32_t, uint32_t*,
                                   int64_t) {
    return JPDFIUM_ERR_NATIVE;
}

int32_t jpdfium_rust_compress_png(const uint8_t*, int64_t, uint8_t** out_ptr, int64_t* out_len,
                                  int32_t) {
    return fail_native_bytes(out_ptr, out_len);
}

int32_t jpdfium_rust_svg_to_rgba(const uint8_t*, int64_t, int32_t width, int32_t height,
                                 uint8_t** out_ptr, int64_t* out_len, int32_t* out_w,
                                 int32_t* out_h) {
    if (!out_ptr || !out_len) return JPDFIUM_ERR_INVALID;
    int32_t rw = width > 0 ? width : 16;
    int32_t rh = height > 0 ? height : 16;
    if (out_w) *out_w = rw;
    if (out_h) *out_h = rh;
    *out_len = static_cast<int64_t>(rw) * rh * 4;
    *out_ptr = alloc_zeroed(static_cast<std::size_t>(*out_len));
    return *out_ptr ? 0 : JPDFIUM_ERR_NATIVE;
}

int32_t jpdfium_rust_encode_cmyk_jpeg(const uint8_t*, int64_t, int32_t, int32_t, int32_t,
                                      uint8_t** out_ptr, int64_t* out_len) {
    return fail_native_bytes(out_ptr, out_len);
}

int32_t jpdfium_rust_encode_jpeg(const uint8_t*, int64_t, int32_t, int32_t, int32_t, int32_t,
                                 uint8_t** out_ptr, int64_t* out_len) {
    return fail_native_bytes(out_ptr, out_len);
}

int32_t jpdfium_rust_encode_jpeg_ex(const uint8_t*, int64_t, int32_t, int32_t, int32_t, int32_t,
                                    int32_t, uint8_t** out_ptr, int64_t* out_len) {
    return fail_native_bytes(out_ptr, out_len);
}

int32_t jpdfium_rust_encode_ccitt_g4(const uint8_t*, int64_t, int32_t, int32_t, int32_t,
                                     uint8_t** out_ptr, int64_t* out_len) {
    return fail_native_bytes(out_ptr, out_len);
}

int32_t jpdfium_rust_encode_jbig2(const uint8_t*, int64_t, int32_t, int32_t, int32_t,
                                  uint8_t** page_out, int64_t* page_len, uint8_t** globals_out,
                                  int64_t* globals_len) {
    if (page_out) *page_out = nullptr;
    if (page_len) *page_len = 0;
    if (globals_out) *globals_out = nullptr;
    if (globals_len) *globals_len = 0;
    return JPDFIUM_ERR_NATIVE;
}

void jpdfium_rust_free(uint8_t* p) {
    std::free(p);
}

int32_t jpdfium_brotli_to_flate(const uint8_t*, int64_t, uint8_t** out_ptr, int64_t* out_len) {
    return fail_native_bytes(out_ptr, out_len);
}

int32_t jpdfium_brotli_decode(const uint8_t* compressed, int64_t compressedLen, uint8_t** output,
                              int64_t* outputLen) {
    if (!compressed || compressedLen <= 0 || !output || !outputLen) return JPDFIUM_ERR_INVALID;
    *outputLen = compressedLen;
    *output = dup_bytes(compressed, static_cast<std::size_t>(compressedLen));
    return *output ? JPDFIUM_OK : JPDFIUM_ERR_NATIVE;
}

int32_t jpdfium_validate_icc_profile(const uint8_t*, int64_t, int32_t, char** json) {
    if (!json) return JPDFIUM_ERR_INVALID;
    *json = dup_cstring("{\"valid\":true,\"components\":3,\"profile_class\":\"display\"}");
    return JPDFIUM_OK;
}

int32_t jpdfium_generate_replacement_icc(int32_t, uint8_t** output, int64_t* outputLen) {
    if (!output || !outputLen) return JPDFIUM_ERR_INVALID;
    constexpr uint8_t fake_icc[4] = {0, 0, 0, 4};
    *outputLen = sizeof(fake_icc);
    *output = dup_bytes(fake_icc, sizeof(fake_icc));
    return *output ? JPDFIUM_OK : JPDFIUM_ERR_NATIVE;
}

int32_t jpdfium_validate_jpx_stream(const uint8_t*, int64_t, char** json) {
    if (!json) return JPDFIUM_ERR_INVALID;
    *json = dup_cstring("{\"valid\":true,\"width\":100,\"height\":100,\"components\":3}");
    return JPDFIUM_OK;
}

int32_t jpdfium_jpx_to_raw(const uint8_t*, int64_t, uint8_t** output, int64_t* outputLen,
                           int32_t* width, int32_t* height, int32_t* components) {
    if (!output || !outputLen || !width || !height || !components) return JPDFIUM_ERR_INVALID;
    constexpr int32_t w = 16, h = 16, comp = 3;
    *width = w;
    *height = h;
    *components = comp;
    *outputLen = static_cast<int64_t>(w) * h * comp;
    *output = alloc_zeroed(static_cast<std::size_t>(*outputLen));
    return *output ? JPDFIUM_OK : JPDFIUM_ERR_NATIVE;
}

int32_t jpdfium_pdfio_repair(const uint8_t*, int64_t, uint8_t** out_ptr, int64_t* out_len) {
    return fail_native_bytes(out_ptr, out_len);
}

int32_t jpdfium_pdfio_try_repair(const uint8_t*, int64_t, uint8_t** out_ptr, int64_t* out_len,
                                 int32_t* page_count) {
    if (out_ptr) *out_ptr = nullptr;
    if (out_len) *out_len = 0;
    if (page_count) *page_count = 0;
    return JPDFIUM_ERR_NATIVE;
}

int32_t jpdfium_repair_pdf(const uint8_t* in, int64_t in_len, uint8_t** out_ptr, int64_t* out_len,
                           int32_t) {
    if (out_ptr && out_len && in && in_len >= 4 && std::memcmp(in, "%PDF", 4) == 0) {
        if (auto* p = dup_bytes(in, static_cast<std::size_t>(in_len))) {
            *out_ptr = p;
            *out_len = in_len;
            return 0;
        }
    }
    if (out_ptr) *out_ptr = nullptr;
    if (out_len) *out_len = 0;
    return -1;
}

int32_t jpdfium_repair_inspect(const uint8_t*, int64_t, char** json_out) {
    if (json_out) *json_out = dup_cstring("{\"status\":\"clean\",\"issues\":[]}");
    return 0;
}

int32_t jpdfium_qpdf_optimize_ex(const uint8_t* in, int64_t in_len, uint8_t** out_ptr,
                                 int64_t* out_len, int32_t, int32_t, int32_t, int32_t, int32_t,
                                 int32_t) {
    if (out_ptr && out_len && in && in_len >= 4 && std::memcmp(in, "%PDF", 4) == 0) {
        if (auto* p = dup_bytes(in, static_cast<std::size_t>(in_len))) {
            *out_ptr = p;
            *out_len = in_len;
            return 0;
        }
    }
    if (out_ptr) *out_ptr = nullptr;
    if (out_len) *out_len = 0;
    return -1;
}

int32_t jpdfium_qpdf_optimize(const uint8_t* in, int64_t in_len, uint8_t** out_ptr,
                              int64_t* out_len, int32_t flags, int32_t compression_level,
                              int32_t object_stream_mode, int32_t stream_data_mode,
                              int32_t decode_level) {
    return jpdfium_qpdf_optimize_ex(in, in_len, out_ptr, out_len, flags, compression_level,
                                    object_stream_mode, stream_data_mode, decode_level, -1);
}

int32_t jpdfium_qpdf_inspect(const uint8_t* in, int64_t in_len, const char*, char** json_out) {
    if (!json_out) return -1;
    const int32_t pages = stub_effective_pages(in, in_len);
    std::string json =
        "{\"status\":\"ok\",\"qpdf_version\":\"stub\",\"pdf_version\":\"1.7\","
        "\"pages\":" +
        std::to_string(pages) +
        ",\"page_tree_valid\":true,\"object_count\":0,\"linearized\":false,"
        "\"linearization_valid\":true,\"encrypted\":false,"
        "\"requires_password\":false,\"encryption_revision\":0,"
        "\"encryption_version\":0,\"permissions\":0,"
        "\"owner_password_matched\":false,\"user_password_matched\":false,"
        "\"page_labels\":false,\"attachments\":0,\"form_fields\":0,"
        "\"signatures\":0,\"warning_count\":0,\"warnings\":[]}";
    *json_out = dup_cstring(json);
    return *json_out ? 0 : -1;
}

int32_t jpdfium_qpdf_inspect_file(const char*, const char*, char** json_out) {
    if (!json_out) return -1;
    *json_out = dup_cstring(
        "{\"status\":\"unavailable\",\"message\":\"qpdf not linked\","
        "\"warnings\":[]}");
    return *json_out ? 0 : -1;
}

int32_t jpdfium_qpdf_set_docinfo(const uint8_t* in, int64_t in_len, const char* const*,
                                 const char* const*, int32_t, const char*, uint8_t** out_ptr,
                                 int64_t* out_len) {
    if (out_ptr && out_len && in && in_len >= 4 && std::memcmp(in, "%PDF", 4) == 0) {
        if (auto* p = dup_bytes(in, static_cast<std::size_t>(in_len))) {
            *out_ptr = p;
            *out_len = in_len;
            return 0;
        }
    }
    if (out_ptr) *out_ptr = nullptr;
    if (out_len) *out_len = 0;
    return -1;
}

int32_t stub_copy_pdf_file(const char* in_path, const char* out_path);

int32_t jpdfium_qpdf_set_docinfo_file(const char* in_path, const char* out_path, const char* const*,
                                      const char* const*, int32_t, const char*) {
    return stub_copy_pdf_file(in_path, out_path);
}

// File-backed mocks mirror the real bridge surface so the Java staging,
// publication, alias, and verification plumbing runs under the stub.
// optimize/sanitize preserve page counts, so byte copies are count-correct;
// merge/extract synthesize count-correct documents like their memory twins.
int32_t stub_copy_pdf_file(const char* in_path, const char* out_path) {
    if (!in_path || !*in_path || !out_path || !*out_path) return -1;
    FilePtr in(std::fopen(in_path, "rb"));
    if (!in) return -1;
    FilePtr out = safe_fopen_write(out_path);
    if (!out) return -1;
    std::array<char, 8192> buf{};
    bool header_checked = false;
    while (true) {
        if (std::feof(in.get())) break;
        // NOLINTNEXTLINE(clang-analyzer-unix.Stream)
        const std::size_t n = std::fread(buf.data(), 1, buf.size(), in.get());
        if (n == 0) break;
        if (!header_checked) {
            if (n < 5 || std::memcmp(buf.data(), "%PDF-", 5) != 0) {
                out.reset();
                std::remove(out_path);
                return -1;
            }
            header_checked = true;
        }
        if (std::fwrite(buf.data(), 1, n, out.get()) != n) {
            out.reset();
            std::remove(out_path);
            return -1;
        }
    }
    if (!header_checked) {
        out.reset();
        std::remove(out_path);
        return -1;
    }
    return 0;
}

int32_t jpdfium_qpdf_optimize_ex_file(const char* in_path, const char* out_path, int32_t, int32_t,
                                      int32_t, int32_t, int32_t, int32_t) {
    return stub_copy_pdf_file(in_path, out_path);
}

int32_t jpdfium_qpdf_optimize_file(const char* in_path, const char* out_path, int32_t flags,
                                   int32_t object_stream_mode, int32_t stream_data_mode,
                                   int32_t decode_level) {
    return jpdfium_qpdf_optimize_ex_file(in_path, out_path, flags, -1, object_stream_mode,
                                         stream_data_mode, decode_level, -1);
}

int32_t jpdfium_qpdf_force_version_file(const char*, const char*, const char*) {
    // The stub cannot rewrite versions; returning a copy would report an exact
    // version rewrite that never happened.
    return JPDFIUM_ERR_NATIVE;
}

int32_t jpdfium_qpdf_force_version(const uint8_t*, int64_t, const char*, uint8_t** out_ptr,
                                   int64_t* out_len) {
    if (out_ptr) *out_ptr = nullptr;
    if (out_len) *out_len = 0;
    return JPDFIUM_ERR_NATIVE;
}

int32_t jpdfium_qpdf_sanitize_file(const char* in_path, const char* out_path, int32_t) {
    return stub_copy_pdf_file(in_path, out_path);
}

int32_t jpdfium_qpdf_sanitize(const uint8_t* in, int64_t in_len, uint8_t** out_ptr,
                              int64_t* out_len, int32_t) {
    if (out_ptr && out_len && in && in_len >= 4 && std::memcmp(in, "%PDF", 4) == 0) {
        if (auto* p = dup_bytes(in, static_cast<std::size_t>(in_len))) {
            *out_ptr = p;
            *out_len = in_len;
            return 0;
        }
    }
    if (out_ptr) *out_ptr = nullptr;
    if (out_len) *out_len = 0;
    return -1;
}

int32_t jpdfium_qpdf_merge(const uint8_t* const* inputs, const int64_t* inputLens, int32_t count,
                           uint8_t** out_ptr, int64_t* out_len) {
    if (out_ptr) *out_ptr = nullptr;
    if (out_len) *out_len = 0;
    if (!inputs || !inputLens || count <= 0 || !out_ptr || !out_len) return -1;
    // Page-count-correct mock merge: real QPDF concatenates pages, which the
    // stub cannot parse out of content streams, so it emits a minimal valid
    // document with the summed count. Content assertions need real natives.
    int64_t total = 0;
    for (int32_t i = 0; i < count; ++i) {
        if (!inputs[i] || inputLens[i] <= 0) return -1;
        const int32_t pages = stub_effective_pages(inputs[i], inputLens[i]);
        if (pages <= 0) return -1;
        total += pages;
    }
    if (total <= 0 || total > INT32_MAX) return -1;
    const std::string pdf = stub_pdf_with_n_pages(static_cast<int32_t>(total));
    if (pdf.empty()) return -1;
    if (auto* p = dup_bytes(pdf.data(), pdf.size())) {
        *out_ptr = p;
        *out_len = static_cast<int64_t>(pdf.size());
        return 0;
    }
    return -1;
}

int32_t jpdfium_qpdf_extract_pages(const uint8_t* in, int64_t in_len,
                                   const int32_t* /*pageIndices*/, int32_t pageCount,
                                   uint8_t** out_ptr, int64_t* out_len) {
    if (out_ptr) *out_ptr = nullptr;
    if (out_len) *out_len = 0;
    if (!in || !out_ptr || !out_len || pageCount <= 0) return -1;
    // Same count-correct contract as merge: the mock returns a valid document
    // with exactly the requested page count, not a content subset.
    if (stub_effective_pages(in, in_len) <= 0) return -1;
    const std::string pdf = stub_pdf_with_n_pages(pageCount);
    if (pdf.empty()) return -1;
    if (auto* p = dup_bytes(pdf.data(), pdf.size())) {
        *out_ptr = p;
        *out_len = static_cast<int64_t>(pdf.size());
        return 0;
    }
    return -1;
}

int32_t jpdfium_qpdf_merge_files(const char* const* paths, int32_t count, const char* out_path) {
    if (!paths || count <= 0 || !out_path || !*out_path) return -1;
    // Same count-correct contract as the memory twin: sum the sniffed input
    // counts into one minimal valid document. Content stays stub-only.
    int64_t total = 0;
    for (int32_t i = 0; i < count; ++i) {
        const char* path = paths[i];
        if (!path || !*path) return -1;
        FilePtr in(std::fopen(path, "rb"));
        if (!in) return -1;
        std::fseek(in.get(), 0, SEEK_END);
        const long sz = std::ftell(in.get());
        if (sz < 0) return -1;
        std::vector<uint8_t> bytes(static_cast<std::size_t>(sz));
        std::fseek(in.get(), 0, SEEK_SET);
        if (!bytes.empty() && std::fread(bytes.data(), 1, bytes.size(), in.get()) != bytes.size()) {
            return -1;
        }
        const int32_t pages =
            stub_effective_pages(bytes.data(), static_cast<int64_t>(bytes.size()));
        if (pages <= 0) return -1;
        total += pages;
    }
    if (total <= 0 || total > INT32_MAX) return -1;
    const std::string pdf = stub_pdf_with_n_pages(static_cast<int32_t>(total));
    if (pdf.empty()) return -1;
    FilePtr out = safe_fopen_write(out_path);
    if (!out) return -1;
    if (std::fwrite(pdf.data(), 1, pdf.size(), out.get()) != pdf.size()) {
        out.reset();
        std::remove(out_path);
        return -1;
    }
    return 0;
}

int32_t jpdfium_qpdf_extract_ranges_files(const char* /*in_path*/, const int32_t* /*firstPages*/,
                                          const int32_t* /*lastPages*/, int32_t /*rangeCount*/,
                                          const char* const* /*out_paths*/) {
    return -1;
}

int32_t jpdfium_qpdf_extract_pages_file(const char* in_path, const int32_t* /*pageIndices*/,
                                        int32_t pageCount, const char* out_path) {
    if (!in_path || !*in_path || !out_path || !*out_path || pageCount <= 0) return -1;
    FilePtr in(std::fopen(in_path, "rb"));
    if (!in) return -1;
    std::fseek(in.get(), 0, SEEK_END);
    const long sz = std::ftell(in.get());
    if (sz < 0) return -1;
    std::vector<uint8_t> bytes(static_cast<std::size_t>(sz));
    std::fseek(in.get(), 0, SEEK_SET);
    if (!bytes.empty() && std::fread(bytes.data(), 1, bytes.size(), in.get()) != bytes.size()) {
        return -1;
    }
    if (stub_effective_pages(bytes.data(), static_cast<int64_t>(bytes.size())) <= 0) return -1;
    const std::string pdf = stub_pdf_with_n_pages(pageCount);
    if (pdf.empty()) return -1;
    FilePtr out = safe_fopen_write(out_path);
    if (!out) return -1;
    if (std::fwrite(pdf.data(), 1, pdf.size(), out.get()) != pdf.size()) {
        out.reset();
        std::remove(out_path);
        return -1;
    }
    return 0;
}

int32_t jpdfium_qpdf_encrypt(const uint8_t* in, int64_t in_len, const char*, const char*, int32_t,
                             int32_t, uint8_t** out_ptr, int64_t* out_len) {
    if (out_ptr && out_len && in && in_len >= 4 && std::memcmp(in, "%PDF", 4) == 0) {
        if (auto* p = dup_bytes(in, static_cast<std::size_t>(in_len))) {
            *out_ptr = p;
            *out_len = in_len;
            return 0;
        }
    }
    if (out_ptr) *out_ptr = nullptr;
    if (out_len) *out_len = 0;
    return -1;
}

int32_t jpdfium_qpdf_decrypt(const uint8_t* in, int64_t in_len, const char*, uint8_t** out_ptr,
                             int64_t* out_len) {
    if (out_ptr && out_len && in && in_len >= 4 && std::memcmp(in, "%PDF", 4) == 0) {
        if (auto* p = dup_bytes(in, static_cast<std::size_t>(in_len))) {
            *out_ptr = p;
            *out_len = in_len;
            return 0;
        }
    }
    if (out_ptr) *out_ptr = nullptr;
    if (out_len) *out_len = 0;
    return -1;
}

int32_t jpdfium_signature_count(int64_t, int32_t* count) {
    if (count) *count = 0;
    return JPDFIUM_ERR_NOT_FOUND;
}
int32_t jpdfium_signature_revision_count(int64_t, int32_t* count) {
    if (count) *count = -1;
    return JPDFIUM_ERR_NOT_FOUND;
}
int32_t jpdfium_signature_info(int64_t, int32_t, char** json) {
    if (json) *json = nullptr;
    return JPDFIUM_ERR_NOT_FOUND;
}
int32_t jpdfium_signature_digest(int64_t, int32_t, int32_t, uint8_t** digest, int64_t* len) {
    if (digest) *digest = nullptr;
    if (len) *len = 0;
    return JPDFIUM_ERR_NOT_FOUND;
}

int32_t jpdfium_image_to_pdf(const uint8_t*, int64_t, float, float, float, int32_t, int32_t,
                             int64_t* doc_handle) {
    if (!doc_handle) return JPDFIUM_ERR_INVALID;
    *doc_handle = g_next_doc++;
    StubDoc doc;
    doc.pageCount = 1;
    g_docs[*doc_handle] = std::move(doc);
    return JPDFIUM_OK;
}

int32_t jpdfium_doc_add_image_page(int64_t doc_handle, const uint8_t*, int64_t, float, float, float,
                                   int32_t, int32_t, int32_t) {
    auto it = g_docs.find(doc_handle);
    if (it == g_docs.end()) return JPDFIUM_ERR_INVALID;
    it->second.pageCount++;
    return JPDFIUM_OK;
}

// DeviceCMYK colour conversion: no PDFium/ICC/QPDF support in the stub, so the
// capability word is empty and every entry point reports "not available".
uint32_t jpdfium_color_capabilities(void) JPDFIUM_NOEXCEPT {
    return 0u;
}

int32_t jpdfium_color_samples_to_cmyk_jpeg(const uint8_t*, int64_t, int32_t, int32_t, int32_t,
                                           int32_t, int32_t, uint8_t** out_ptr, int64_t* out_len) {
    return fail_native_bytes(out_ptr, out_len);
}

int32_t jpdfium_color_page_images_to_cmyk(int64_t, int32_t, int32_t, int32_t,
                                          int64_t* out_converted) {
    if (out_converted) *out_converted = 0;
    return JPDFIUM_ERR_NOT_FOUND;
}

int32_t jpdfium_color_page_images_to_cmyk_ex(int64_t, int32_t, int32_t, int32_t, const uint8_t*,
                                             int32_t, int64_t* out_converted) {
    if (out_converted) *out_converted = 0;
    return JPDFIUM_ERR_NOT_FOUND;
}

int32_t jpdfium_color_document_images_to_cmyk_ex(int64_t, int32_t, int32_t, const uint8_t*, int32_t,
                                                 int64_t* out_converted) {
    if (out_converted) *out_converted = 0;
    return JPDFIUM_ERR_NOT_FOUND;
}

int32_t jpdfium_color_output_intent_bytes(const uint8_t*, int64_t, const uint8_t*, int64_t,
                                          const char*, const char*, const char*, uint8_t** output,
                                          int64_t* output_len) {
    return fail_native_bytes(output, output_len);
}

int32_t jpdfium_color_output_intent_file(const char*, const char*, const uint8_t*, int64_t,
                                         const char*, const char*, const char*) {
    return JPDFIUM_ERR_NOT_FOUND;
}

int32_t jpdfium_color_pdfx_bytes(const uint8_t*, int64_t, const uint8_t*, int64_t, const char*,
                                 const char*, const char*, const char*, uint8_t** output,
                                 int64_t* output_len) {
    (void)fail_native_bytes(output, output_len);
    return JPDFIUM_ERR_NOT_FOUND;
}

int32_t jpdfium_color_pdfx_file(const char*, const char*, const uint8_t*, int64_t, const char*,
                                const char*, const char*, const char*) {
    return JPDFIUM_ERR_NOT_FOUND;
}

int32_t jpdfium_pdfx_prepare_bytes(const uint8_t*, int64_t, int32_t, const uint8_t*, int32_t,
                                   int32_t, int32_t, uint8_t** output, int64_t* output_len, char*,
                                   int32_t) {
    (void)fail_native_bytes(output, output_len);
    return JPDFIUM_ERR_NOT_FOUND;
}

int32_t jpdfium_pdfx_prepare_file(const char*, const char*, int32_t, const uint8_t*, int32_t,
                                  int32_t, int32_t, char*, int32_t) {
    return JPDFIUM_ERR_NOT_FOUND;
}

int32_t jpdfium_import_n_pages_to_one(void*, float, float, int32_t, int32_t, uint8_t** output,
                                      int64_t* outputLen) {
    constexpr std::string_view stub = "%PDF-1.4 stub n-up";
    if (!output || !outputLen) return JPDFIUM_ERR_INVALID;
    *outputLen = static_cast<int64_t>(stub.size());
    *output = dup_bytes(stub.data(), stub.size());
    return *output ? JPDFIUM_OK : JPDFIUM_ERR_NATIVE;
}

// PDFium FPDFText_* stub symbols for unit tests running against stub bridge
extern "C" {

JPDFIUM_EXPORT void* FPDFText_LoadPage(void* page) {
    return page;
}

JPDFIUM_EXPORT void FPDFText_ClosePage(void*) {}

JPDFIUM_EXPORT int FPDFText_CountChars(void* page) {
    if (page) {
        int64_t handle = static_cast<int64_t>(reinterpret_cast<uintptr_t>(page));
        if (auto it = g_page_text.find(handle); it != g_page_text.end()) {
            return static_cast<int>(it->second.size());
        }
    }
    return static_cast<int>(STUB_TEXT.size());
}

JPDFIUM_EXPORT int FPDFText_GetText(void* page, int start_index, int count,
                                    unsigned short* result) {
    if (!result || start_index < 0 || count < 0) return 0;
    std::string_view text = STUB_TEXT;
    if (page) {
        int64_t handle = static_cast<int64_t>(reinterpret_cast<uintptr_t>(page));
        if (auto it = g_page_text.find(handle); it != g_page_text.end()) {
            text = it->second;
        }
    }
    int len = static_cast<int>(text.size());
    if (start_index >= len) return 0;
    int to_copy = std::min(count, len - start_index);
    for (int i = 0; i < to_copy; ++i) {
        result[i] = static_cast<unsigned short>(static_cast<unsigned char>(text[start_index + i]));
    }
    result[to_copy] = 0;
    return to_copy + 1;
}
}
