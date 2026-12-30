#pragma once
#include <fpdf_annot.h>
#include <fpdf_edit.h>
#include <fpdf_save.h>
#include <fpdf_text.h>
#include <fpdfview.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "jpdfium_io.h"
#include "jpdfium_registry.h"

// True when regenerating content on `doc` cannot make PDFium enumerate a
// branch dictionary as a flat page: its traversal treats any kid without
// /Kids as a page, and the CPDF_Page constructor CHECK-fails (SIGTRAP) on
// /Type /Pages dictionaries. Checked on a serialized copy via QPDF and
// fails closed on any serialize/parse failure (see jpdfium_redact.cpp).
struct DocCore;
bool pageTreeGenerateSafe(DocCore* core);

struct TransparentStringHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
};

struct TransparentStringEqual {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept {
        return a == b;
    }
};

#define JPDFIUM_OK (0)
#define JPDFIUM_ERR_INVALID (-1)
#define JPDFIUM_ERR_IO (-2)
#define JPDFIUM_ERR_PASSWORD (-3)
#define JPDFIUM_ERR_NOT_FOUND (-4)
#define JPDFIUM_ERR_REDACTED_SAVE (-5)        // incremental save refused after redaction
#define JPDFIUM_ERR_UNCOMMITTED_MARKS (-6)    // save refused: uncommitted REDACT annotations
#define JPDFIUM_ERR_REDACT_INCOMPLETE (-7)    // post-redaction audit found remaining text
#define JPDFIUM_ERR_REDACT_UNVERIFIABLE (-8)  // redaction could not run/verify (no silent degrade)
#ifndef JPDFIUM_ERR_TOO_LARGE
#define JPDFIUM_ERR_TOO_LARGE (-9)  // save aborted: output exceeded the byte budget
#endif
#define JPDFIUM_ERR_CONTENT_MUTATED (-10)  // operation modified content, then failed
#define JPDFIUM_ERR_NATIVE (-99)

inline int translatePdfiumError() {
    switch (FPDF_GetLastError()) {
        case FPDF_ERR_SUCCESS:
            return JPDFIUM_OK;
        case FPDF_ERR_FILE:
            return JPDFIUM_ERR_IO;
        case FPDF_ERR_FORMAT:
            return JPDFIUM_ERR_INVALID;
        case FPDF_ERR_PASSWORD:
            return JPDFIUM_ERR_PASSWORD;
        case FPDF_ERR_PAGE:
            return JPDFIUM_ERR_NOT_FOUND;
        default:
            return JPDFIUM_ERR_NATIVE;
    }
}

struct RedactZone {
    int32_t pageIndex = -1;
    float left = 0, bottom = 0, right = 0, top = 0;
};

// Covers past this MCID are artifacts, so a crafted MCID cannot grow the
// page's ParentTree array without bound at save time.
constexpr int kMaxRedactionCoverMcid = 1 << 16;

// Largest serialized document an in-memory FPDF save may buffer. Reloading the
// bytes goes through FPDF_LoadMemDocument, which takes an int length, and bytes
// returned to Java land in a byte[], so nothing larger than INT32_MAX is usable.
// Fuzz builds cap lower so a single input cannot exhaust the fuzzer's RSS limit.
#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
constexpr size_t kMaxInMemorySaveBytes = 256u * 1024u * 1024u;  // 256 MiB
#else
constexpr size_t kMaxInMemorySaveBytes = static_cast<size_t>(INT32_MAX);
#endif

// Overflow-safe: true when appending `more` bytes to `buffered` stays within
// kMaxInMemorySaveBytes.
constexpr bool inMemorySaveFits(size_t buffered, size_t more) {
    return more <= kMaxInMemorySaveBytes && buffered <= kMaxInMemorySaveBytes - more;
}

namespace jpdfium_io {

// Shared in-memory FPDF serialization. Returns JPDFIUM_OK,
// JPDFIUM_ERR_TOO_LARGE when the output exceeds |maxBytes| (or the process-wide
// in-memory cap), or JPDFIUM_ERR_IO on a save failure.
inline int32_t SavePdfToMemory(FPDF_DOCUMENT doc, std::vector<uint8_t>& out,
                               FPDF_DWORD flags = FPDF_NO_INCREMENTAL,
                               uint64_t maxBytes = kMaxInMemorySaveBytes) {
    struct Writer : FPDF_FILEWRITE {
        std::vector<uint8_t>* out = nullptr;
        uint64_t maxBytes = 0;
        bool overflowed = false;
        static int Write(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
            auto* w = static_cast<Writer*>(self);
            if (!w || !w->out) return 0;
            if (size == 0) return 1;
            if (!data) {
                w->overflowed = true;
                return 0;
            }
            const uint64_t used = static_cast<uint64_t>(w->out->size());
            if (!inMemorySaveFits(static_cast<size_t>(used), size) || used >= w->maxBytes ||
                static_cast<uint64_t>(size) > w->maxBytes - used) {
                w->overflowed = true;
                return 0;
            }
            try {
                const auto* src = static_cast<const uint8_t*>(data);
                w->out->insert(w->out->end(), src, src + size);
                return 1;
            } catch (...) {
                return 0;  // never let exceptions cross the C callback
            }
        }
    } writer;
    writer.out = &out;
    writer.maxBytes = maxBytes;
    writer.version = 1;
    writer.WriteBlock = Writer::Write;
    const bool ok = FPDF_SaveAsCopy(doc, &writer, flags) != 0;
    if (writer.overflowed) return JPDFIUM_ERR_TOO_LARGE;
    if (!ok) return JPDFIUM_ERR_IO;
    return JPDFIUM_OK;
}

struct FileWriteContext : FPDF_FILEWRITE {
    FILE* file = nullptr;
    uint64_t bytes_written = 0;
    uint64_t max_bytes = 0;  // 0 = unlimited
    int write_errno = 0;
    bool failed = false;
    // True when the failure was the byte budget rather than the filesystem, so
    // callers can report "output too large" instead of "I/O error".
    bool budget_exceeded = false;

    // Named Write, not WriteBlock: a member function with the same name as the
    // inherited FPDF_FILEWRITE field would hide that field, and the assignment
    // `ctx.WriteBlock = FileWriteContext::WriteBlock` would then try to assign
    // a function to itself instead of to the inherited pointer.
    static int Write(FPDF_FILEWRITE* writer, const void* data, unsigned long size) {
        auto* ctx = static_cast<FileWriteContext*>(writer);
        if (!ctx || ctx->failed || !ctx->file) return 0;
        // A zero-length block is legal and is not an error; PDFium may emit one
        // at the end of a stream.
        if (size == 0) return 1;
        if (!data) {
            ctx->failed = true;
            return 0;
        }
        if (ctx->max_bytes > 0) {
            // Subtraction form: never computes bytes_written + size, so the
            // cumulative total cannot overflow uint64_t.
            if (ctx->bytes_written >= ctx->max_bytes ||
                static_cast<uint64_t>(size) > ctx->max_bytes - ctx->bytes_written) {
                ctx->failed = true;
                ctx->budget_exceeded = true;
                return 0;
            }
        }
        const size_t written = std::fwrite(data, 1, size, ctx->file);
        if (written != size) {
            // Partial write: the destination now holds a prefix that is not a
            // valid PDF. Marking failed makes the caller discard the file
            // rather than publish it.
            ctx->failed = true;
            ctx->write_errno = errno;
            return 0;
        }
        ctx->bytes_written += size;
        return 1;
    }
};

// Streams PDFium's serialization into an already-open FILE* without closing it.
// On success |bytesWritten| is its size and the stream has been flushed. On
// failure returns the error category; the caller owns |f| either way.
inline int32_t SavePdfToOpenFileNoClose(FPDF_DOCUMENT doc, FILE* f, int64_t maxBytes,
                                        int64_t& bytesWritten,
                                        FPDF_DWORD flags = FPDF_NO_INCREMENTAL) {
    if (!f) return JPDFIUM_ERR_IO;
    FileWriteContext ctx;
    ctx.version = 1;
    ctx.WriteBlock = FileWriteContext::Write;
    ctx.file = f;
    ctx.max_bytes = maxBytes > 0 ? static_cast<uint64_t>(maxBytes) : 0;

    // PDFium's own outcome and the sink's are recorded separately: a save can
    // return true while the sink failed, or fail while everything written so
    // far was fine. Reporting only one of them would misattribute the cause.
    const int pdfium_ok = FPDF_SaveAsCopy(doc, &ctx, flags);
    const int flushRc = std::fflush(f);
    ctx.file = nullptr;

    if (!pdfium_ok || ctx.failed || flushRc != 0 || std::ferror(f)) {
        if (ctx.budget_exceeded) return JPDFIUM_ERR_TOO_LARGE;
        return JPDFIUM_ERR_IO;
    }
    // An empty result is not a valid PDF, so treat it as a failure rather than
    // reporting a zero-byte success.
    if (ctx.bytes_written == 0) return JPDFIUM_ERR_IO;
    bytesWritten = static_cast<int64_t>(ctx.bytes_written);
    return JPDFIUM_OK;
}

// Streams PDFium's serialization into |f| and takes ownership of it via
// fflush + fclose. Returns JPDFIUM_OK / JPDFIUM_ERR_TOO_LARGE /
// JPDFIUM_ERR_IO.
inline int32_t SavePdfToOpenFile(FPDF_DOCUMENT doc, FILE* f, int64_t maxBytes,
                                 int64_t& bytesWritten, FPDF_DWORD flags = FPDF_NO_INCREMENTAL) {
    if (!f) return JPDFIUM_ERR_IO;
    const int32_t rc = SavePdfToOpenFileNoClose(doc, f, maxBytes, bytesWritten, flags);
    const int closeRc = std::fclose(f);
    if (rc != JPDFIUM_OK) return rc;
    if (closeRc != 0) return JPDFIUM_ERR_IO;
    return JPDFIUM_OK;
}

#if !defined(_WIN32)
// Streams PDFium's serialization directly into a POSIX fd through the shared
// lock-free BufferedFdWriter. The caller owns |fd|; on success the buffered
// bytes have been flushed. Returns JPDFIUM_OK, JPDFIUM_ERR_TOO_LARGE when the
// byte budget is exceeded, or JPDFIUM_ERR_IO on any write/save failure.
inline int32_t SavePdfToFd(FPDF_DOCUMENT doc, int fd, int64_t maxBytes, int64_t& bytesWritten,
                           FPDF_DWORD flags = FPDF_NO_INCREMENTAL) {
    if (fd < 0) return JPDFIUM_ERR_IO;
    struct FdWriteContext : FPDF_FILEWRITE {
        jpdfium_io::BufferedFdWriter* writer = nullptr;
        static int Write(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
            auto* ctx = static_cast<FdWriteContext*>(self);
            if (!ctx || !ctx->writer) return 0;
            if (size == 0) return 1;
            return ctx->writer->write(data, static_cast<size_t>(size)) ? 1 : 0;
        }
    } ctx;
    ctx.version = 1;
    ctx.WriteBlock = FdWriteContext::Write;
    jpdfium_io::BufferedFdWriter writer(fd, maxBytes > 0 ? static_cast<uint64_t>(maxBytes) : 0);
    ctx.writer = &writer;
    const int pdfiumOk = FPDF_SaveAsCopy(doc, &ctx, flags);
    const bool flushed = writer.flush();
    ctx.writer = nullptr;
    if (writer.budgetExceeded()) return JPDFIUM_ERR_TOO_LARGE;
    if (!pdfiumOk || !flushed || writer.failed() || writer.bytesWritten() == 0) {
        return JPDFIUM_ERR_IO;
    }
    bytesWritten = static_cast<int64_t>(writer.bytesWritten());
    return JPDFIUM_OK;
}
#endif

}  // namespace jpdfium_io

struct RedactionCoverTag {
    int mcid = -1;
    int anchorMcid = -1;
    float top = 0, left = 0;
};

// Reusable raster frame: the bitmap owns its pixels and the geometry it was
// allocated for travels with it, so reuse and byte accounting cannot drift.
class RasterFrame {
   public:
    RasterFrame() = default;
    RasterFrame(const RasterFrame&) = delete;
    RasterFrame& operator=(const RasterFrame&) = delete;
    ~RasterFrame() {
        reset();
    }

    // Returns a frame of exactly w x h, reallocating only when the size differs.
    FPDF_BITMAP acquire(int32_t w, int32_t h) {
        if (bitmap_ && (width_ != w || height_ != h)) reset();
        if (!bitmap_) {
            bitmap_ = FPDFBitmap_Create(w, h, 0 /*no alpha*/);
            width_ = bitmap_ ? w : 0;
            height_ = bitmap_ ? h : 0;
        }
        return bitmap_;
    }

    // Drops the frame unless it is small enough to keep for the next render.
    void trimTo(size_t retain_bytes) {
        if (bitmap_ && pixelBytes() > static_cast<int64_t>(retain_bytes)) reset();
    }

    [[nodiscard]] int64_t pixelBytes() const {
        return static_cast<int64_t>(width_) * static_cast<int64_t>(height_) * 4;
    }

   private:
    void reset() {
        if (bitmap_) FPDFBitmap_Destroy(bitmap_);
        bitmap_ = nullptr;
        width_ = 0;
        height_ = 0;
    }

    FPDF_BITMAP bitmap_ = nullptr;
    int32_t width_ = 0;
    int32_t height_ = 0;
};

// A gray image a redaction erase stored. SetBitmap can only write gray as
// 8-bit /Indexed over a 256-entry gray ramp, so the save stage
// (compactErasedGrayImages) finds each one again by size and the hash of its
// samples and rewrites it as /DeviceGray: 1 bit per pixel when only black and
// white remain (a scan), else 8.
struct ErasedGrayImage {
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t hash = 0;  // FNV-1a over the row-packed samples
};

// The area a redaction covered: its rect, and its quads when the mark had them
// (rotated or wrapped text), which then bound the area more tightly.
struct RedactArea {
    FS_RECTF rect{};
    std::vector<FS_QUADPOINTSF> quads;
};

// Buffered pread() reader backing FPDF_LoadCustomDocument on POSIX. The owning
// DocCore keeps it alive until after FPDF_CloseDocument; the shared
// PreadBlockCache owns the file descriptor and the four 64 KiB LRU slots.
class BufferedPreadReader {
   public:
    static constexpr size_t kBlockSize = jpdfium_io::PreadBlockCache::kBlockSize;
    static constexpr size_t kSlotCount = jpdfium_io::PreadBlockCache::kSlotCount;
    static constexpr uint64_t kNoBlock = jpdfium_io::PreadBlockCache::kNoBlock;

    BufferedPreadReader(int fd, uint64_t fileLen) noexcept : cache_(fd, fileLen) {
        access_.m_FileLen = static_cast<unsigned long>(fileLen);
        access_.m_GetBlock = &BufferedPreadReader::GetBlock;
        access_.m_Param = this;
    }
    ~BufferedPreadReader() = default;
    BufferedPreadReader(const BufferedPreadReader&) = delete;
    BufferedPreadReader& operator=(const BufferedPreadReader&) = delete;

    FPDF_FILEACCESS* fileAccess() noexcept {
        return &access_;
    }
    static int GetBlock(void* param, unsigned long position, unsigned char* pBuf,
                        unsigned long size) noexcept {
        auto* self = static_cast<BufferedPreadReader*>(param);
        if (!self) return 0;
        return self->cache_.readExact(static_cast<uint64_t>(position), pBuf,
                                      static_cast<size_t>(size))
                   ? 1
                   : 0;
    }

   private:
    jpdfium_io::PreadBlockCache cache_;
    FPDF_FILEACCESS access_{};
};

// Shared document state.
struct DocCore {
    FPDF_DOCUMENT doc = nullptr;
    // Must be destroyed only after FPDF_CloseDocument: the shared_ptr deleter in
    // makeDocCore closes doc before delete calls this destructor.
    std::unique_ptr<BufferedPreadReader> preadReader{};
    bool contentRedacted = false;
    bool formContentRedacted = false;
    bool sanitizeOnSave = false;
    // Pages on which a redaction mutated content and then stopped
    // (JPDFIUM_ERR_REDACT_INCOMPLETE), with the areas those redactions covered:
    // the applied boxes already removed content while the rest of the match is
    // still extractable, so every save path refuses while this is not empty. A
    // later successful commit on the SAME page removes the entry only once no
    // recorded area there still holds text, so neither a commit on another page
    // nor an unrelated commit on this one can clear the failure.
    std::map<int32_t, std::vector<RedactArea>> incompleteRedactPages{};
    // Pages whose strict-crop audit failed. Unlike incompleteRedactPages, a
    // later redaction commit cannot clear this: only a full strict-crop audit
    // that passes on the same page may remove the entry.
    std::set<int32_t> strictCropIncompletePages{};
    int32_t unappliedRedactMarksCount = 0;
    // Structural generation: bumped whenever native state is freed and
    // replaced (document reload, page raster replacement). Pages capture it
    // at open; a mismatch means their FPDF_PAGE outlived its document.
    int64_t generation = 0;
    // Cached per-page verdicts for whether FPDFPage_GenerateContent is safe
    // on the page dict (page-tree leaf), for generateContentVerdictGeneration.
    std::optional<std::vector<bool>> generateContentLeafVerdicts;
    int64_t generateContentVerdictGeneration = -1;
    // Cached pageTreeGenerateSafe verdict: PDFium page edits only add real
    // leaves, so it is recomputed only when the generation changes.
    int64_t pageTreeVerdictGeneration = -1;
    bool pageTreeVerdict = false;
    // Monotonic metadata mutation counter. XMP snapshots carry the value they
    // observed so a candidate cannot be committed after /Info was stripped.
    int64_t metadataRevision = 0;

    std::unordered_set<std::string, TransparentStringHash, TransparentStringEqual>
        redactedLiteralsSet{};
    std::vector<std::string> redactedLiterals{};
    std::vector<RedactZone> redactZones{};
    std::unordered_set<std::string, TransparentStringHash, TransparentStringEqual>
        touchedFontsSet{};
    std::vector<std::string> touchedFontNames{};
    std::string sanitizeReport{};
    std::vector<FPDF_FONT> loadedFonts{};
    std::vector<ErasedGrayImage> erasedGrayImages{};
    std::map<unsigned int, std::set<int>> redactedMcids{};
    std::map<unsigned int, std::vector<RedactionCoverTag>> coverTags{};
    std::map<unsigned int, int> nextCoverMcid{};

    // Filesystem path this document was opened from, or empty for in-memory
    // documents. Retained only so save can refuse to write over its own input:
    // O_TRUNC on the source would destroy the bytes PDFium is still reading.
    // Never a general-purpose ownership handle.
    std::string sourcePath{};
    // Temp file backing a document loaded from disk after a qpdf rewrite.
    // Removed when the document is replaced or freed.
    std::string ownedPath{};

    void* redactPatternCache = nullptr;
    void (*redactPatternDeleter)(void*) = nullptr;

    // One scratch render frame per document, borrowed by the per-page and the
    // whole-document flatten paths so they can never hold two frames at once.
    // The borrow is exclusive because callers serialize on the PDFium domain.
    RasterFrame rasterFrame{};

    // NOLINTNEXTLINE(bugprone-exception-escape)
    ~DocCore() {
        clearRedactPatternCache();
        if (!ownedPath.empty()) {
            std::error_code ec;
            std::filesystem::remove(
                std::filesystem::path(std::u8string(
                    reinterpret_cast<const char8_t*>(ownedPath.data()),
                    reinterpret_cast<const char8_t*>(ownedPath.data()) + ownedPath.size())),
                ec);
        }
    }

    void clearRedactPatternCache() {
        if (redactPatternCache && redactPatternDeleter) {
            redactPatternDeleter(redactPatternCache);
            redactPatternCache = nullptr;
        }
    }

    bool hasUnappliedRedactMarks() const {
        return unappliedRedactMarksCount > 0;
    }

    // True while any page still has a redaction that stopped half-way and was
    // not resolved by a later successful commit on that same page - see
    // incompleteRedactPages.
    bool hasIncompleteRedaction() const {
        return !incompleteRedactPages.empty() || !strictCropIncompletePages.empty();
    }

    void addRedactLiteral(const char* s) {
        if (!s || !*s) return;
        std::string_view sv(s);
        if (redactedLiteralsSet.find(sv) != redactedLiteralsSet.end()) return;
        std::string lit(s);
        redactedLiteralsSet.insert(lit);
        redactedLiterals.push_back(std::move(lit));
    }
    void addRedactZone(int32_t pageIndex, float l, float b, float r, float t) {
        redactZones.push_back(RedactZone{pageIndex, l, b, r, t});
    }
    void addTouchedFont(const char* name) {
        if (!name || !*name) return;
        std::string_view sv(name);
        if (touchedFontsSet.find(sv) != touchedFontsSet.end()) return;
        std::string fn(name);
        touchedFontsSet.insert(fn);
        touchedFontNames.push_back(std::move(fn));
    }

    uint8_t* buf = nullptr;
    int64_t blen = 0;
};

inline std::shared_ptr<DocCore> makeDocCore(FPDF_DOCUMENT doc, uint8_t* buf = nullptr,
                                            int64_t blen = 0, const char* sourcePath = nullptr,
                                            std::unique_ptr<BufferedPreadReader> reader = nullptr) {
    // Own the document and buffer until DocCore takes them: `new DocCore()` and
    // the shared_ptr construction below can both throw, and the caller has no
    // handle to clean up with at that point.
    struct PendingDoc {
        FPDF_DOCUMENT doc;
        uint8_t* buf;
        std::unique_ptr<BufferedPreadReader> reader;
        PendingDoc(FPDF_DOCUMENT d, uint8_t* b, std::unique_ptr<BufferedPreadReader> r)
            : doc(d), buf(b), reader(std::move(r)) {}
        PendingDoc(const PendingDoc&) = delete;
        PendingDoc& operator=(const PendingDoc&) = delete;
        ~PendingDoc() {
            if (doc) FPDF_CloseDocument(doc);
            reader.reset();
            free(buf);
        }
    } pending{doc, buf, std::move(reader)};

    auto* core = new DocCore();
    core->doc = pending.doc;
    core->buf = pending.buf;
    core->blen = blen;
    if (sourcePath) core->sourcePath = sourcePath;
    core->preadReader = std::move(pending.reader);
    pending.doc = nullptr;
    pending.buf = nullptr;
    return std::shared_ptr<DocCore>(core, [](DocCore* c) {
        for (FPDF_FONT f : c->loadedFonts) {
            FPDFFont_Close(f);
        }
        if (c->doc) {
            FPDF_CloseDocument(c->doc);
            c->doc = nullptr;
        }
        if (c->buf) {
            free(c->buf);
            c->buf = nullptr;
        }
        delete c;
    });
}

struct DocWrapper {
    std::shared_ptr<DocCore> core;

    DocWrapper() = default;
    DocWrapper(const DocWrapper&) = delete;
    DocWrapper& operator=(const DocWrapper&) = delete;
};

struct PageWrapper {
    FPDF_PAGE page = nullptr;
    FPDF_DOCUMENT doc = nullptr;  // non-owning reference; needed by page-level APIs that also
                                  // require the document
    int32_t pageIndex = -1;
    std::shared_ptr<DocCore> core;  // keeps the document (and bookkeeping) alive
    // DocCore generation at open. A mismatch means the document was freed and
    // replaced after this page was created, so page points into dead state.
    int64_t generation = 0;

    PageWrapper(FPDF_PAGE p, FPDF_DOCUMENT d, int32_t idx, std::shared_ptr<DocCore> o)
        : page(p), doc(d), pageIndex(idx), core(std::move(o)) {
        // Read back through the moved-to member: o itself is empty after move.
        generation = core->generation;
    }
    PageWrapper(FPDF_PAGE p, FPDF_DOCUMENT d, std::shared_ptr<DocCore> o)
        : page(p), doc(d), pageIndex(-1), core(std::move(o)) {
        generation = core->generation;
    }

    bool stale() const noexcept {
        return !core || !page || generation != core->generation;
    }

    ~PageWrapper() {
        // Never close a page whose document was already freed and replaced;
        // FPDF_ClosePage on it would be a use-after-free. The wrapper itself
        // is still destroyed, so only a few dozen bytes leak on misuse.
        if (page && !stale()) {
            FPDF_ClosePage(page);
            page = nullptr;
        }
    }
};

// Registry of live bridge-owned handles.
//
// CONTRACT: membership validation does NOT pin lifetime. A handle that validates
// may be freed by another thread the instant the atomics are read. This
// registry rejects forged, unknown and retired handles; it does not make
// concurrent use safe. Safe operations serialize validation through use and
// destruction in one execution domain (see PdfiumRuntime). Raw C ABI callers
// must serialize themselves or use a scoped operation.
//
// Handle validity lives in HandleRegistry (see jpdfium_registry.h), shared
// with the cost harness so its exactness checks run against production.

class PageHandleRegistry {
   public:
    static PageHandleRegistry& instance() {
        static PageHandleRegistry r;
        return r;
    }
    void add(const PageWrapper* w) {
        registry().add(w);
    }
    void remove(const PageWrapper* w) {
        registry().remove(w);
    }
    bool contains(const PageWrapper* w) const {
        return registry().contains(w);
    }
    void snapshot(std::vector<const void*>& out) const {
        registry().snapshot(out);
    }

   private:
    // Separate table from documents: a live PageWrapper* must never validate
    // as a DocWrapper* and vice versa. Sharing one table made cross-type
    // confusion pass membership and then dereference the wrong layout.
    static HandleRegistry& registry() {
        static HandleRegistry r;
        return r;
    }
};

// True when a decoded page handle was issued by this bridge and is still live
// for its document generation. Validation order is load-bearing: registry
// membership first, because that reads no page memory, and only then the
// generation check, which dereferences pw->core.
inline bool pageAlive(PageWrapper* pw) {
    if (!pw) return false;
    if (!PageHandleRegistry::instance().contains(pw)) return false;
    return !pw->stale();
}

// Typed aliases keep the call sites self-documenting: a DocWrapper* cannot be
// passed where a PageWrapper* is expected.
class DocHandleRegistry {
   public:
    static DocHandleRegistry& instance() {
        static DocHandleRegistry r;
        return r;
    }
    void add(const DocWrapper* w) {
        registry().add(w);
    }
    void remove(const DocWrapper* w) {
        registry().remove(w);
    }
    bool contains(const DocWrapper* w) const {
        return registry().contains(w);
    }

   private:
    // Separate table from pages; see PageHandleRegistry above.
    static HandleRegistry& registry() {
        static HandleRegistry r;
        return r;
    }
};

// Auxiliary handles carry a kind tag so membership also establishes type:
// a valid FlashText handle must not validate as PCRE2 and vice versa.
class Pcre2HandleRegistry {
   public:
    static Pcre2HandleRegistry& instance() {
        static Pcre2HandleRegistry r;
        return r;
    }
    void add(const void* w) {
        registry().add(w);
    }
    void remove(const void* w) {
        registry().remove(w);
    }
    bool contains(const void* w) const {
        return registry().contains(w);
    }

   private:
    static HandleRegistry& registry() {
        static HandleRegistry r;
        return r;
    }
};

class FlashTextHandleRegistry {
   public:
    static FlashTextHandleRegistry& instance() {
        static FlashTextHandleRegistry r;
        return r;
    }
    void add(const void* w) {
        registry().add(w);
    }
    void remove(const void* w) {
        registry().remove(w);
    }
    bool contains(const void* w) const {
        return registry().contains(w);
    }

   private:
    static HandleRegistry& registry() {
        static HandleRegistry r;
        return r;
    }
};

// Backwards-compatible alias for call sites that only need "aux, not doc/page".
// New code uses the kind-specific registries above.
class AuxHandleRegistry {
   public:
    static AuxHandleRegistry& instance() {
        static AuxHandleRegistry r;
        return r;
    }
    void add(const void* w) {
        registry().add(w);
    }
    void remove(const void* w) {
        registry().remove(w);
    }
    bool contains(const void* w) const {
        return registry().contains(w);
    }

   private:
    static HandleRegistry& registry() {
        static HandleRegistry r;
        return r;
    }
};

// Renderer selected at library init (0 = AGG, 1 = Skia). Skia is only
// selectable when the PDFium build includes it (JPDFIUM_HAS_SKIA); the
// render paths read this to pick the bitmap format and draw call.
extern bool g_jpdfiumUseSkia;

// Shared PDFium library init so every entry point that lazily initializes
// uses the same renderer configuration. Returns JPDFIUM_OK, or
// JPDFIUM_ERR_INVALID when Skia is requested from a non-Skia build.
int jpdfium_init_library(int renderer);

// Initialize once, preserving whatever renderer was already selected.
void jpdfium_ensure_library();

// Mandatory qpdf sanitize stage for redacted saves (jpdfium_sanitize.cpp).
// Returns 0 and fills out/reportJson on success; -1 on failure.
int sanitizeRedactedPdf(const uint8_t* input, size_t inputLen, const DocCore& core,
                        std::vector<uint8_t>& out, std::string& reportJson);

// File-backed form of the same stage. The caller owns |output|; on anything
// but Rewritten it is incomplete and must be discarded.
enum class StructurePrune : std::uint8_t { Unchanged, Rewritten, Failed };
StructurePrune dropUnusedStructureFormsFile(const char* inputPath, std::FILE* output);

// Save stage for DocCore::erasedGrayImages (jpdfium_redact_image.cpp): a qpdf
// pass that rewrites those images in place, losslessly. Returns true when it
// replaced |bytes|; false leaves them as PDFium wrote them (nothing matched,
// qpdf unavailable, or the pass failed), which is still a complete redaction.
bool compactErasedGrayImages(const DocCore& core, std::vector<uint8_t>& bytes);

bool rewriteRedactedStructure(const DocCore& core, std::vector<uint8_t>& bytes);

// File-backed form of the same stage: reads |inputPath| and, when an image is
// rewritten, writes the complete PDF to |output|. The caller owns |output| and
// closes it; false means |output| is incomplete and must be discarded. No
// document-sized buffer is held: qpdf streams from the input file and writes
// straight to the output file.
bool compactErasedGrayImagesFile(const DocCore& core, const char* inputPath, std::FILE* output);

// Abandon a pending progressive render for a raw FPDF_PAGE without reporting
// (jpdfium_render.cpp). Called when the owning page is closed while a session
// is still pending so the map never retains a dangling page identity.
void jpdfium_render_abandon_progressive(void* fpdf_page) noexcept;

// Forget a pending progressive render without touching PDFium page state
// (jpdfium_render.cpp). Called when the page is stale, its document was freed
// and replaced, so FPDF_RenderPage_Close would be a use-after-free. Drops the
// map entry and destroys only the caller-owned bitmap.
void jpdfium_render_forget_progressive(void* fpdf_page) noexcept;

// Encode heap pointers as int64_t handles for the Java-visible ABI.
// The pointer stays alive until the matching close function deletes it.
//
// Returns nullptr for a handle that was never issued, has already been closed,
// or is simply garbage. Callers already null-check the result, so a rejected
// handle surfaces as JPDFIUM_ERR_INVALID instead of a crash.
inline DocWrapper* decodeDoc(int64_t h) {
    if (h <= 0) return nullptr;
    auto* w = reinterpret_cast<DocWrapper*>(static_cast<uintptr_t>(h));
    return DocHandleRegistry::instance().contains(w) ? w : nullptr;
}

// Decode a page handle, rejecting one whose document was freed and replaced.
// Returning nullptr here makes every handle-based entry point refuse a stale
// page (they all null-check the decoded pointer) instead of dereferencing
// freed PDFium state. jpdfium_page_close still deletes the wrapper, so the
// stale check must not be duplicated there.
inline PageWrapper* decodePage(int64_t h) {
    PageWrapper* pw = reinterpret_cast<PageWrapper*>(static_cast<uintptr_t>(h));
    return pageAlive(pw) ? pw : nullptr;
}

inline int64_t encodeHandle(void* p) {
    return static_cast<int64_t>(reinterpret_cast<uintptr_t>(p));
}

// RAII owners for PDFium handles and temporaries.
//
// Every acquisition below establishes its owner immediately, so a throwing
// operation between acquire and release cannot leak. Exception translation is a
// separate concern: jpdfium_guarded (below) converts a throw into a return code
// at the C boundary, and it is only correct on top of code whose resources
// already clean themselves up.
struct PageCloser {
    void operator()(FPDF_PAGE p) const noexcept {
        if (p) FPDF_ClosePage(p);
    }
};
struct TextPageCloser {
    void operator()(FPDF_TEXTPAGE p) const noexcept {
        if (p) FPDFText_ClosePage(p);
    }
};
struct SchCloser {
    void operator()(FPDF_SCHHANDLE s) const noexcept {
        if (s) FPDFText_FindClose(s);
    }
};
struct BitmapCloser {
    void operator()(FPDF_BITMAP b) const noexcept {
        if (b) FPDFBitmap_Destroy(b);
    }
};
struct PageObjectCloser {
    void operator()(FPDF_PAGEOBJECT o) const noexcept {
        if (o) FPDFPageObj_Destroy(o);
    }
};
struct AnnotCloser {
    void operator()(FPDF_ANNOTATION a) const noexcept {
        if (a) FPDFPage_CloseAnnot(a);
    }
};
struct FileCloser {
    void operator()(std::FILE* f) const noexcept {
        if (f) std::fclose(f);
    }
};

using UniquePage = std::unique_ptr<std::remove_pointer_t<FPDF_PAGE>, PageCloser>;
using UniqueTextPage = std::unique_ptr<std::remove_pointer_t<FPDF_TEXTPAGE>, TextPageCloser>;
using UniqueSch = std::unique_ptr<std::remove_pointer_t<FPDF_SCHHANDLE>, SchCloser>;
using UniqueBitmap = std::unique_ptr<std::remove_pointer_t<FPDF_BITMAP>, BitmapCloser>;
using UniquePageObject = std::unique_ptr<std::remove_pointer_t<FPDF_PAGEOBJECT>, PageObjectCloser>;
using UniqueAnnot = std::unique_ptr<std::remove_pointer_t<FPDF_ANNOTATION>, AnnotCloser>;
using UniqueFile = std::unique_ptr<std::FILE, FileCloser>;

// Scoped unlink for repair temp files. Untrusted input is written to these
// paths, so they must not survive the call - on success, on error, or on an
// exception thrown between creation and release.
class ScopedUnlink {
   public:
    explicit ScopedUnlink(const char* path) : path_(path) {}
    ~ScopedUnlink() {
        if (path_) std::remove(path_);
    }
    ScopedUnlink(const ScopedUnlink&) = delete;
    ScopedUnlink& operator=(const ScopedUnlink&) = delete;

    // Give up ownership (the file was already removed deliberately).
    void release() noexcept {
        path_ = nullptr;
    }

   private:
    const char* path_;
};

template <typename Fn>
inline int32_t jpdfium_guarded(Fn&& fn) noexcept {
    try {
        return fn();
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

inline uint8_t* allocRgbaChecked(int w, int h) {
    if (w <= 0 || h <= 0) return nullptr;
    size_t uw = static_cast<size_t>(w);
    size_t uh = static_cast<size_t>(h);
    if (uw > SIZE_MAX / uh / 4) return nullptr;
    return static_cast<uint8_t*>(malloc(uw * uh * 4));
}

// Image placement position (matches JPDFIUM_POSITION_* constants in jpdfium.h)
enum Position : std::uint8_t {
    POSITION_TOP_LEFT = 0,
    POSITION_TOP_CENTER = 1,
    POSITION_TOP_RIGHT = 2,
    POSITION_MIDDLE_LEFT = 3,
    POSITION_CENTER = 4,
    POSITION_MIDDLE_RIGHT = 5,
    POSITION_BOTTOM_LEFT = 6,
    POSITION_BOTTOM_CENTER = 7,
    POSITION_BOTTOM_RIGHT = 8
};
