// jpdfium_document.cpp - Library lifecycle, document and page management.

#include <epdf_view.h>
#include <fpdf_doc.h>
#include <fpdf_edit.h>
#include <fpdf_ppo.h>
#include <fpdf_save.h>
#include <fpdfview.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <new>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "jpdfium.h"
#include "jpdfium_internal.h"

#if defined(_WIN32)
BufferedPreadReader::BufferedPreadReader(int fd, uint64_t fileLen) noexcept : fileLen_(fileLen) {
    (void)fd;
}
BufferedPreadReader::~BufferedPreadReader() = default;
bool BufferedPreadReader::readAt(uint64_t, void*, size_t) noexcept {
    return false;
}
bool BufferedPreadReader::fillSlot(size_t, uint64_t) noexcept {
    return false;
}
int BufferedPreadReader::GetBlock(void*, unsigned long, unsigned char*, unsigned long) noexcept {
    return 0;
}
#else
BufferedPreadReader::BufferedPreadReader(int fd, uint64_t fileLen) noexcept
    : fd_(fd), fileLen_(fileLen) {
    access_.m_FileLen = static_cast<unsigned long>(fileLen);
    access_.m_GetBlock = &BufferedPreadReader::GetBlock;
    access_.m_Param = this;
}

BufferedPreadReader::~BufferedPreadReader() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
}

bool BufferedPreadReader::readAt(uint64_t pos, void* dst, size_t size) noexcept {
    auto* out = static_cast<unsigned char*>(dst);
    size_t done = 0;
    while (done < size) {
        const ssize_t n = ::pread(fd_, out + done, size - done, static_cast<off_t>(pos + done));
        if (n > 0) {
            done += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

bool BufferedPreadReader::fillSlot(size_t slot, uint64_t alignedPos) noexcept {
    slots_[slot].blockPos = kNoBlock;
    slots_[slot].validBytes = 0;
    const uint64_t remaining = fileLen_ - alignedPos;
    const size_t want = remaining < kBlockSize ? static_cast<size_t>(remaining) : kBlockSize;
    if (want == 0) return false;
    if (slots_[slot].capacity < want) {
        const size_t allocSize = fileLen_ < kBlockSize ? static_cast<size_t>(fileLen_) : kBlockSize;
        unsigned char* raw = new (std::nothrow) unsigned char[allocSize];
        if (!raw) return false;
        slots_[slot].data.reset(raw);
        slots_[slot].capacity = allocSize;
    }
    if (!readAt(alignedPos, slots_[slot].data.get(), want)) return false;
    slots_[slot].blockPos = alignedPos;
    slots_[slot].validBytes = want;
    slots_[slot].lastUse = ++tick_;
    return true;
}

int BufferedPreadReader::GetBlock(void* param, unsigned long position, unsigned char* pBuf,
                                  unsigned long size) noexcept {
    auto* self = static_cast<BufferedPreadReader*>(param);
    if (!self || self->fd_ < 0) return 0;
    if (size == 0) return 1;
    if (!pBuf) return 0;
    const uint64_t pos = static_cast<uint64_t>(position);
    const uint64_t len = static_cast<uint64_t>(size);
    if (pos >= self->fileLen_ || len > self->fileLen_ - pos) return 0;
    if (len > kBlockSize) {
        return self->readAt(pos, pBuf, static_cast<size_t>(len)) ? 1 : 0;
    }
    size_t copied = 0;
    while (copied < static_cast<size_t>(len)) {
        const uint64_t cur = pos + copied;
        const uint64_t aligned = cur & ~(static_cast<uint64_t>(kBlockSize) - 1);
        const size_t offset = static_cast<size_t>(cur - aligned);
        const size_t chunk = std::min(kBlockSize - offset, static_cast<size_t>(len) - copied);
        size_t slot = kSlotCount;
        for (size_t i = 0; i < kSlotCount; ++i) {
            if (self->slots_[i].blockPos == aligned && self->slots_[i].validBytes > offset) {
                slot = i;
                break;
            }
        }
        if (slot == kSlotCount) {
            size_t victim = 0;
            for (size_t i = 0; i < kSlotCount; ++i) {
                if (self->slots_[i].blockPos == kNoBlock) {
                    victim = i;
                    break;
                }
                if (self->slots_[i].lastUse < self->slots_[victim].lastUse) victim = i;
            }
            if (!self->fillSlot(victim, aligned)) return 0;
            slot = victim;
        } else {
            self->slots_[slot].lastUse = ++self->tick_;
        }
        if (self->slots_[slot].validBytes < offset + chunk) return 0;
        std::memcpy(pBuf + copied, self->slots_[slot].data.get() + offset, chunk);
        copied += chunk;
    }
    return 1;
}
#endif

namespace {

#if !defined(_WIN32)
// Owns a descriptor only until BufferedPreadReader takes it, so a throwing
// allocation cannot leak the fd.
struct ScopedFd {
    int fd = -1;
    explicit ScopedFd(int value) noexcept : fd(value) {}
    ~ScopedFd() {
        if (fd >= 0) ::close(fd);
    }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    int release() noexcept {
        const int value = fd;
        fd = -1;
        return value;
    }
};
#endif

// Opens `path` for PDFium. POSIX regular files go through a buffered pread
// reader via FPDF_LoadCustomDocument; everything else falls back to the
// regular FPDF_LoadDocument path unchanged.
int32_t openPdfDocument(const char* path, const char* password, FPDF_DOCUMENT& docOut,
                        std::unique_ptr<BufferedPreadReader>& readerOut) {
#if defined(_WIN32)
    (void)readerOut;
    docOut = FPDF_LoadDocument(path, password);
    return docOut ? JPDFIUM_OK : translatePdfiumError();
#else
    int flags = O_RDONLY | O_NONBLOCK;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    const int rawFd = ::open(path, flags);
    if (rawFd < 0) {
        docOut = FPDF_LoadDocument(path, password);
        return docOut ? JPDFIUM_OK : translatePdfiumError();
    }
    struct stat st;
    std::memset(&st, 0, sizeof(st));
    const bool regular = ::fstat(rawFd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
                         static_cast<uint64_t>(st.st_size) <=
                             static_cast<uint64_t>(std::numeric_limits<unsigned long>::max());
    if (!regular) {
        ::close(rawFd);
        docOut = FPDF_LoadDocument(path, password);
        return docOut ? JPDFIUM_OK : translatePdfiumError();
    }
    ScopedFd fd(rawFd);
    std::unique_ptr<BufferedPreadReader> reader;
    reader = std::make_unique<BufferedPreadReader>(rawFd, static_cast<uint64_t>(st.st_size));
    fd.release();
    docOut = FPDF_LoadCustomDocument(reader->fileAccess(), password);
    if (!docOut) {
        // Capture the error before reader destruction closes the fd / runs
        // cleanup that could disturb FPDF_GetLastError().
        const int32_t rc = translatePdfiumError();
        return rc;
    }
    readerOut = std::move(reader);
    return JPDFIUM_OK;
#endif
}

// Exclusive, no-follow creation for staging files. The sibling name carries
// only the PID plus a counter, so another local user with write access to the
// directory could pre-create it as a symlink: O_TRUNC/fopen("wb") would then
// truncate the link target. O_EXCL|O_NOFOLLOW (and _O_EXCL on Windows, where
// MSVCRT has no no-follow open flag) turns that into a failed open instead,
// and every failure here fails the save closed via JPDFIUM_ERR_IO.
FILE* safe_fopen_write(const char* path) {
#if defined(_WIN32)
    // _O_BINARY is required: the CRT default is text mode, and _fdopen's "wb"
    // does not switch an already-open descriptor, so every LF in the PDF got a
    // CR inserted. That shifted every offset past the first stream newline, so
    // readers mis-resolved objects and content streams came back empty.
    int fd = -1;
    if (::_sopen_s(&fd, path, _O_WRONLY | _O_CREAT | _O_EXCL | _O_NOINHERIT | _O_BINARY, _SH_DENYRW,
                   _S_IREAD | _S_IWRITE) != 0) {
        return nullptr;
    }
    FILE* f = ::_fdopen(fd, "wb");
    if (!f) ::_close(fd);
    if (f) (void)std::setvbuf(f, nullptr, _IOFBF, static_cast<size_t>(256) * 1024);
    return f;
#else
    int fd = ::open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_TRUNC, 0600);
    if (fd < 0) return nullptr;
    FILE* f = ::fdopen(fd, "wb");
    if (!f) ::close(fd);
    if (f) (void)std::setvbuf(f, nullptr, _IOFBF, static_cast<size_t>(256) * 1024);
    return f;
#endif
}

// Sibling staging file for an atomic publish.
//
// Writing straight to the destination destroys it the moment the save fails:
// the sink opens with O_TRUNC, and the failure path removes "the partial
// output" - which is the user's pre-existing file. Serializing into a sibling
// and renaming means a refused save leaves the destination byte-for-byte
// untouched. The sibling is what makes the publish a rename rather than a
// cross-device copy. It carries mode 0600 while partial; publish_staged
// restores the destination mode (existing or umask default) before renaming.
std::string staging_sibling(const char* path) {
    static std::atomic<unsigned> counter{0};
    const unsigned n = counter.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
    const long pid = static_cast<long>(GetCurrentProcessId());
#else
    const long pid = static_cast<long>(::getpid());
#endif
    return std::string(path) + ".jpdfium-save-" + std::to_string(pid) + "-" + std::to_string(n) +
           ".tmp";
}

// Attempts to open a fresh sibling staging file. Exclusive creation turns a
// planted entry into EEXIST, but so does a stale leftover from a crashed run
// (PID reuse plus a reset counter can regenerate the name), so retry with a
// fresh counter suffix instead of failing the first collision. Persistent
// contention still fails closed after a bounded number of attempts, and
// non-collision errors fail immediately.
constexpr int kStagingOpenAttempts = 32;

FILE* open_staging_sibling(const char* path, std::string& stagingOut) {
    for (int attempt = 0; attempt < kStagingOpenAttempts; ++attempt) {
        stagingOut = staging_sibling(path);
        FILE* f = safe_fopen_write(stagingOut.c_str());
        if (f) return f;
        // NOLINTNEXTLINE(clang-analyzer-unix.Errno)
        if (errno != EEXIST) return nullptr;
    }
    return nullptr;
}

// Rename staging over the destination. Falls back to a non-atomic replace when
// the platform refuses (a cross-device rename cannot happen here because the
// staging file is a sibling, but some filesystems reject rename onto an open
// target).
//
// The staging file carries mode 0600 from exclusive creation, which is right
// while it holds a partial PDF and wrong for the published artifact: a rename
// would hand the destination owner-only permissions and silently drop the
// mode of the file it replaced. Mirror applyDestinationPermissions on the
// Java side - keep an existing destination's mode, otherwise the umask
// default - so saves behave like a direct write. Windows inherits the
// directory ACL on move, so there is nothing to copy there.
bool publish_staged(const std::string& staging, const char* destination) {
#if defined(_WIN32)
    // Windows rename fails if the target exists, so MOVEFILE_REPLACE_EXISTING is
    // the replace path. If it fails the destination is left exactly as it was:
    // removing it and retrying would destroy the previous file on a path that
    // then also fails, which is the very loss this staging exists to prevent.
    if (::MoveFileExA(staging.c_str(), destination,
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return true;
    }
    // Last resort for the "target exists" case older filesystems report. Only
    // reached when MoveFileEx declined without touching the destination.
    if (std::rename(staging.c_str(), destination) == 0) return true;
    std::remove(staging.c_str());
    return false;
#else
    // Zeroed with memset rather than brace-init: empty-brace spacing churns
    // between clang-format versions and this file must satisfy both.
    struct stat st;
    std::memset(&st, 0, sizeof(st));
    if (::stat(destination, &st) == 0) {
        ::chmod(staging.c_str(), st.st_mode & 07777);
    } else {
        // No destination yet: learn the directory's default creation mode
        // (umask + any default ACL) from a directory-local probe file, the way
        // Files.createFile does on the Java side.
        const std::string probe = staging + ".permmode";
        int pfd = ::open(probe.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
        if (pfd >= 0) {
            if (::fstat(pfd, &st) == 0) {
                ::chmod(staging.c_str(), st.st_mode & 07777);
            }
            ::close(pfd);
            ::remove(probe.c_str());
        }
        // If the probe fails, the staging keeps 0600: restrictive beats
        // permissive when the default cannot be determined.
    }
    return std::rename(staging.c_str(), destination) == 0;
#endif
}

// Direct-to-file FPDF_FILEWRITE sink: streams PDFium serialization blocks
// straight to a native FILE* with zero document-sized buffering. The callback
// is allocation-free, must not let exceptions escape, and enforces the byte
// budget inline so an unbounded save is aborted mid-write instead of after the
// fact.
//
// Failure model, so the caller can tell the stages apart:
//   - budget exhaustion / short write -> failed = true, write_errno untouched
//     for the budget case (no I/O error occurred), set from errno otherwise.
//   - first failure wins: once failed is set every later block short-circuits,
//     so PDFium sees the error and stops instead of writing more.
//   - fflush and fclose are checked separately by the caller, so a flush
//     failure is distinguishable from a close failure.
struct FileWriteContext : FPDF_FILEWRITE {
    FILE* file = nullptr;
    std::uint64_t bytes_written = 0;
    std::uint64_t max_bytes = 0;  // 0 = unlimited
    int write_errno = 0;
    bool failed = false;
    // True when the failure was the byte budget rather than the filesystem, so
    // callers can report "output too large" instead of "I/O error".
    bool budget_exceeded = false;

    // Named Write, not WriteBlock: a member function with the same name as the
    // inherited FPDF_FILEWRITE field would hide that field, and the
    // assignment `ctx.WriteBlock = FileWriteContext::WriteBlock` would then try
    // to assign a function to itself instead of to the inherited pointer.
    //
    // A C callback must not propagate exceptions across the ABI boundary, so
    // this is not marked noexcept: the operations below (fwrite, errno) are
    // C calls that cannot throw, and the body contains no throwing operation.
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
                static_cast<std::uint64_t>(size) > ctx->max_bytes - ctx->bytes_written) {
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

// Opens a caller-provided JPDFium staging path (.jpdfium-save-* or
// jpdfium-save-*) that is already a brand-new, empty, exclusive, owner-only
// staging file (OutputTransaction.begin() or docSaveToTempFile()): writing
// straight into it avoids creating a second sibling temp file and renaming over
// an empty file. Restricting to JPDFium's explicit staging prefixes preserves
// atomic sibling-staging visibility for ordinary destination files, and
// O_NONBLOCK prevents blocking on a readerless FIFO before fstat rejects it.
#if !defined(_WIN32)
bool is_jpdfium_staging_name(const char* path) {
    if (!path || !*path) return false;
    const char* slash = std::strrchr(path, '/');
    const char* base = slash ? slash + 1 : path;
    return std::strncmp(base, ".jpdfium-save-", 14) == 0 ||
           std::strncmp(base, "jpdfium-save-", 13) == 0;
}

FILE* open_empty_private_staging(const char* path) {
    if (!is_jpdfium_staging_name(path)) return nullptr;
    const int fd = ::open(path, O_WRONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return nullptr;
    struct stat st;
    std::memset(&st, 0, sizeof(st));
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != 0 ||
        (st.st_mode & 0777) != 0600 || st.st_nlink != 1 || st.st_uid != ::geteuid()) {
        ::close(fd);
        return nullptr;
    }
    FILE* f = ::fdopen(fd, "wb");
    if (!f) {
        ::close(fd);
        return nullptr;
    }
    (void)std::setvbuf(f, nullptr, _IOFBF, static_cast<size_t>(256) * 1024);
    return f;
}
#endif

// Streams PDFium's serialization into an already-open FILE*. On success
// |bytesWritten| is its size. On failure returns the error category and
// closes |f|; the caller decides whether to remove or truncate the file.
int32_t streamDocumentToOpenFile(FPDF_DOCUMENT doc, FILE* f, int64_t max_bytes,
                                 int64_t& bytesWritten) {
    FileWriteContext ctx;
    ctx.version = 1;
    ctx.WriteBlock = FileWriteContext::Write;
    ctx.file = f;
    ctx.max_bytes = max_bytes > 0 ? static_cast<std::uint64_t>(max_bytes) : 0;

    // PDFium's own outcome and the sink's are recorded separately: a save can
    // return true while the sink failed, or fail while everything written so
    // far was fine. Reporting only one of them would misattribute the cause.
    const int pdfium_ok = FPDF_SaveAsCopy(doc, &ctx, FPDF_NO_INCREMENTAL);
    const int flushRc = std::fflush(f);
    const int closeRc = std::fclose(f);
    ctx.file = nullptr;

    if (!pdfium_ok || ctx.failed || flushRc != 0 || closeRc != 0) {
        if (ctx.budget_exceeded) return JPDFIUM_ERR_TOO_LARGE;
        return JPDFIUM_ERR_IO;
    }
    // An empty result is not a valid PDF, so treat it as a failure rather than
    // reporting a zero-byte success.
    if (ctx.bytes_written == 0) return JPDFIUM_ERR_IO;
    bytesWritten = static_cast<int64_t>(ctx.bytes_written);
    return JPDFIUM_OK;
}

// Streams PDFium's serialization into a fresh sibling staging file. On success
// |stagingOut| holds a complete PDF and |bytesWritten| is its size; the caller
// publishes it. On failure the staging file is removed and the save fails.
int32_t streamDocumentToStaging(FPDF_DOCUMENT doc, const char* path, int64_t max_bytes,
                                std::string& stagingOut, int64_t& bytesWritten) {
    FILE* f = open_staging_sibling(path, stagingOut);
    if (!f) return JPDFIUM_ERR_IO;

    const int32_t rc = streamDocumentToOpenFile(doc, f, max_bytes, bytesWritten);
    if (rc != JPDFIUM_OK) {
        // Never publish a partial destination: a truncated PDF is worse than
        // no output, so the staging file is discarded and the stage that
        // failed is what gets reported. The destination is never opened, so
        // an existing file at that path survives untouched.
        std::remove(stagingOut.c_str());
        return rc;
    }
    return JPDFIUM_OK;
}

}  // namespace

bool g_jpdfiumUseSkia = false;

namespace {
bool g_libraryInitialized = false;
}

int jpdfium_init_library(int renderer) {
    // Re-initialising would reset g_jpdfiumUseSkia while PDFium keeps the
    // renderer it was configured with, so the first selection wins.
    if (g_libraryInitialized) return JPDFIUM_OK;
    if (renderer != JPDFIUM_RENDERER_AUTO && renderer != JPDFIUM_RENDERER_AGG &&
        renderer != JPDFIUM_RENDERER_SKIA) {
        return JPDFIUM_ERR_INVALID;
    }
#ifdef JPDFIUM_HAS_SKIA
    // AUTO (-1) and SKIA (1) both pick Skia; AGG (0) forces the legacy path.
    bool useSkia = renderer != JPDFIUM_RENDERER_AGG;
    FPDF_LIBRARY_CONFIG config{};
    config.version = 4;
    config.m_RendererType = useSkia ? FPDF_RENDERERTYPE_SKIA : FPDF_RENDERERTYPE_AGG;
    FPDF_InitLibraryWithConfig(&config);
    g_jpdfiumUseSkia = useSkia;
#else
    // Selecting Skia from a build without it crashes PDFium, so refuse.
    if (renderer == JPDFIUM_RENDERER_SKIA) return JPDFIUM_ERR_INVALID;
    FPDF_InitLibrary();
    g_jpdfiumUseSkia = false;
#endif
    g_libraryInitialized = true;
    return JPDFIUM_OK;
}

void jpdfium_ensure_library() {
    if (!g_libraryInitialized) {
        jpdfium_init_library(JPDFIUM_RENDERER_AUTO);
    }
}

int32_t jpdfium_init() noexcept {
    return jpdfium_init_library(JPDFIUM_RENDERER_AUTO);
}

uint32_t jpdfium_abi_version() JPDFIUM_NOEXCEPT {
    return JPDFIUM_ABI_VERSION;
}

int64_t jpdfium_abi_query(int32_t query) JPDFIUM_NOEXCEPT {
    switch (query) {
        case JPDFIUM_ABI_QUERY_PTR_SIZE:
            return static_cast<int64_t>(sizeof(void*));
        case JPDFIUM_ABI_QUERY_RECTF_SIZE:
            return static_cast<int64_t>(sizeof(FS_RECTF));
        case JPDFIUM_ABI_QUERY_RECTF_RIGHT_OFFSET:
            return static_cast<int64_t>(offsetof(FS_RECTF, right));
        case JPDFIUM_ABI_QUERY_ULONG_SIZE:
            return static_cast<int64_t>(sizeof(unsigned long));
        case JPDFIUM_ABI_QUERY_RECTF_LEFT_OFFSET:
            return static_cast<int64_t>(offsetof(FS_RECTF, left));
        case JPDFIUM_ABI_QUERY_RECTF_BOTTOM_OFFSET:
            return static_cast<int64_t>(offsetof(FS_RECTF, bottom));
        case JPDFIUM_ABI_QUERY_RECTF_TOP_OFFSET:
            return static_cast<int64_t>(offsetof(FS_RECTF, top));
        case JPDFIUM_ABI_QUERY_MATRIX_SIZE:
            return static_cast<int64_t>(sizeof(FS_MATRIX));
        case JPDFIUM_ABI_QUERY_FILEWRITE_SIZE:
            return static_cast<int64_t>(sizeof(FPDF_FILEWRITE));
        // NOLINTNEXTLINE(bugprone-branch-clone)
        case JPDFIUM_ABI_QUERY_FILEWRITE_VERSION:
            // FPDF_FILEWRITE.version must be 1 per fpdf_save.h; the save path
            // sets it explicitly and the handshake pins the expected value.
            return 1;
        case JPDFIUM_ABI_QUERY_HAS_SKIA:
#ifdef JPDFIUM_HAS_SKIA
            return 1;
#else
            return 0;
#endif
        case JPDFIUM_ABI_QUERY_HAS_QPDF:
#ifdef JPDFIUM_HAS_QPDF
            return 1;
#else
            return 0;
#endif
        default:
            return -1;
    }
}

int32_t jpdfium_init_ex(int32_t renderer) noexcept {
    return jpdfium_init_library(renderer);
}

int32_t jpdfium_active_renderer() noexcept {
    return g_jpdfiumUseSkia ? JPDFIUM_RENDERER_SKIA : JPDFIUM_RENDERER_AGG;
}

void jpdfium_destroy() noexcept {
    FPDF_DestroyLibrary();
    g_libraryInitialized = false;
    g_jpdfiumUseSkia = false;
}

int32_t jpdfium_doc_create(int64_t* handle) {
    try {
        if (!handle) return JPDFIUM_ERR_INVALID;
        FPDF_DOCUMENT doc = FPDF_CreateNewDocument();
        if (!doc) return JPDFIUM_ERR_NATIVE;

        auto w = std::make_unique<DocWrapper>();
        w->core = makeDocCore(doc);
        auto* raw = w.release();
        DocHandleRegistry::instance().add(raw);
        *handle = encodeHandle(raw);
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_doc_open(const char* path, int64_t* handle) {
    try {
        if (!path || !handle) return JPDFIUM_ERR_INVALID;
        FPDF_DOCUMENT doc = nullptr;
        std::unique_ptr<BufferedPreadReader> reader;
        const int32_t openRc = openPdfDocument(path, nullptr, doc, reader);
        if (openRc != JPDFIUM_OK) return openRc;

        auto w = std::make_unique<DocWrapper>();
        // Record the source path so a later save can refuse to overwrite it.
        w->core = makeDocCore(doc, nullptr, 0, path, std::move(reader));
        auto* raw = w.release();
        DocHandleRegistry::instance().add(raw);
        *handle = encodeHandle(raw);
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_doc_open_bytes(const uint8_t* data, int64_t len, int64_t* handle) {
    try {
        // FPDF_LoadMemDocument takes a 32-bit int length; reject negative lengths
        // and documents larger than PDFium's API can address before copying.
        if (!data || !handle || len <= 0 || len > INT32_MAX) return JPDFIUM_ERR_INVALID;
        uint8_t* copy = static_cast<uint8_t*>(malloc(static_cast<size_t>(len)));
        if (!copy) return JPDFIUM_ERR_NATIVE;
        memcpy(copy, data, static_cast<size_t>(len));

        FPDF_DOCUMENT doc = FPDF_LoadMemDocument(copy, static_cast<int>(len), nullptr);
        if (!doc) {
            free(copy);
            return translatePdfiumError();
        }

        auto w = std::make_unique<DocWrapper>();
        w->core = makeDocCore(doc, copy, len);
        auto* raw = w.release();
        DocHandleRegistry::instance().add(raw);
        *handle = encodeHandle(raw);
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_doc_open_bytes_protected(const uint8_t* data, int64_t len, const char* password,
                                         int64_t* handle) {
    try {
        if (!data || !handle || len <= 0 || len > INT32_MAX) return JPDFIUM_ERR_INVALID;
        uint8_t* copy = static_cast<uint8_t*>(malloc(static_cast<size_t>(len)));
        if (!copy) return JPDFIUM_ERR_NATIVE;
        memcpy(copy, data, static_cast<size_t>(len));

        FPDF_DOCUMENT doc = FPDF_LoadMemDocument(copy, static_cast<int>(len), password);
        if (!doc) {
            free(copy);
            return translatePdfiumError();
        }

        auto w = std::make_unique<DocWrapper>();
        w->core = makeDocCore(doc, copy, len);
        auto* raw = w.release();
        DocHandleRegistry::instance().add(raw);
        *handle = encodeHandle(raw);
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_doc_open_protected(const char* path, const char* password, int64_t* handle) {
    try {
        if (!path || !handle) return JPDFIUM_ERR_INVALID;
        FPDF_DOCUMENT doc = nullptr;
        std::unique_ptr<BufferedPreadReader> reader;
        const int32_t openRc = openPdfDocument(path, password, doc, reader);
        if (openRc != JPDFIUM_OK) return openRc;

        auto w = std::make_unique<DocWrapper>();
        // Record the source path like jpdfium_doc_open so a later save refuses
        // to overwrite its own backing file (O_TRUNC would destroy the input
        // PDFium is still reading).
        w->core = makeDocCore(doc, nullptr, 0, path, std::move(reader));
        auto* raw = w.release();
        DocHandleRegistry::instance().add(raw);
        *handle = encodeHandle(raw);
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_doc_page_count(int64_t doc, int32_t* count) {
    try {
        DocWrapper* w = decodeDoc(doc);
        if (!w || !w->core || !w->core->doc) return JPDFIUM_ERR_INVALID;
        *count = FPDF_GetPageCount(w->core->doc);
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

namespace {

// Opt-in sanitize stage: when sanitizeOnSave is enabled on a redacted document,
// runs a qpdf pass (dead-object purge, metadata/XMP/annotation/form/outline scrub,
// ToUnicode filtering, hb-subset font erasure).
int32_t applySanitizeStage(DocWrapper* w, std::vector<uint8_t>& bytes) {
    if (!w->core->contentRedacted || !w->core->sanitizeOnSave) return JPDFIUM_OK;
    std::vector<uint8_t> sanitized;
    std::string report;
    if (sanitizeRedactedPdf(bytes.data(), bytes.size(), *w->core, sanitized, report) != 0) {
        w->core->sanitizeReport = report;
        return JPDFIUM_ERR_REDACT_UNVERIFIABLE;
    }
    w->core->sanitizeReport = report;
    bytes = std::move(sanitized);
    return JPDFIUM_OK;
}

// Every post-serialization stage, in order: the structure tree of redacted
// content (mandatory; it reads PDFium's object numbers, so it runs before
// gray compaction renumbers them), erased gray images back to /DeviceGray
// (best effort: PDFium's bytes are already complete), then the opt-in
// sanitize pass. Only the buffered save path uses this; a gray-only file save
// streams through the file-backed compaction instead.
bool needsStructureStage(const DocCore& core) {
    return core.formContentRedacted;
}

int32_t applySaveStages(DocWrapper* w, std::vector<uint8_t>& bytes) {
    if (!rewriteRedactedStructure(*w->core, bytes)) return JPDFIUM_ERR_REDACT_UNVERIFIABLE;
    compactErasedGrayImages(*w->core, bytes);
    return applySanitizeStage(w, bytes);
}

// True when a save needs the whole serialization for an in-memory stage.
// Structure pruning and gray compaction are not reasons: both run file-to-file.
bool needsBufferedSaveStages(const DocCore& core) {
    return (core.contentRedacted && core.sanitizeOnSave) || !core.redactedMcids.empty() ||
           !core.coverTags.empty();
}

}  // namespace
namespace {
// Alias protection helper: saving over the document's own backing file would
// truncate/replace the input PDFium is still reading from (lazy reads).
// String equality misses /a/../x.pdf, relative paths, and symlinks, so when
// both files exist compare filesystem identity; otherwise compare normalized
// absolute paths.
bool isSaveAlias(const std::string& sourcePath, const char* destPath) {
    if (sourcePath.empty() || !destPath || !*destPath) return false;
    std::error_code ec;
    // equivalent() handles symlinks, ../, and relative paths via identity
    // (st_dev/st_ino on POSIX). Only when both exist; a non-existent
    // destination cannot alias the source yet.
    if (std::filesystem::exists(sourcePath, ec) && std::filesystem::exists(destPath, ec)) {
        std::error_code ec2;
        if (std::filesystem::equivalent(sourcePath, destPath, ec2) && !ec2) return true;
        if (!ec2) return false;
        // Fall through to string compare on error.
    }
    try {
        auto srcAbs = std::filesystem::absolute(sourcePath).lexically_normal().string();
        auto dstAbs = std::filesystem::absolute(destPath).lexically_normal().string();
        return srcAbs == dstAbs;
    } catch (...) {
        return sourcePath == destPath;
    }
}
}  // namespace

int32_t jpdfium_doc_save_to_file(int64_t doc, const char* path, int64_t max_bytes,
                                 int64_t* out_bytes) {
    try {
        DocWrapper* w = decodeDoc(doc);
        if (!w || !w->core || !w->core->doc) return JPDFIUM_ERR_INVALID;
        if (!path || !*path) return JPDFIUM_ERR_INVALID;
        if (max_bytes < 0) return JPDFIUM_ERR_INVALID;
        // A redaction that stopped half-way leaves the surviving content
        // extractable (see DocCore::hasIncompleteRedaction): refuse every save
        // until the caller resolves the page. Checked before the pending-marks
        // guard so the caller sees the more specific error.
        if (w->core->hasIncompleteRedaction()) return JPDFIUM_ERR_REDACT_INCOMPLETE;
        if (w->core->hasUnappliedRedactMarks()) return JPDFIUM_ERR_UNCOMMITTED_MARKS;
        if (out_bytes) *out_bytes = 0;

        // Alias protection first: every save branch stages and renames over the
        // source, which would destroy the input PDFium is still reading from.
        // Checked before any output is opened.
        if (isSaveAlias(w->core->sourcePath, path)) {
            return JPDFIUM_ERR_INVALID;
        }

        // The sanitize stage mutates the whole serialization after PDFium
        // writes it, so it keeps the buffered path. Everything else, including
        // gray-image compaction, stays file-backed.
        if (needsBufferedSaveStages(*w->core)) {
            // The budget applies to PDFium's output too, so an oversized save
            // stops instead of first buffering the whole document. The stages
            // only shrink or scrub, so this refuses nothing the streaming
            // branch would have accepted for the same content.
            struct BufWriter : FPDF_FILEWRITE {
                std::vector<uint8_t> buf;
                std::uint64_t max_bytes = 0;
                bool budget_exceeded = false;
                static int Write(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
                    auto* bw = static_cast<BufWriter*>(self);
                    if (!inMemorySaveFits(bw->buf.size(), size) ||
                        bw->buf.size() + size > bw->max_bytes) {
                        bw->budget_exceeded = true;
                        return 0;
                    }
                    try {
                        auto* src = static_cast<const uint8_t*>(data);
                        bw->buf.insert(bw->buf.end(), src, src + size);
                        return 1;
                    } catch (...) {
                        return 0;  // never let exceptions cross the C callback
                    }
                }
            } bw;
            bw.version = 1;
            bw.WriteBlock = BufWriter::Write;
            // The buffered stages reload through an int-length API, so the
            // effective budget never exceeds the in-memory save limit even
            // when the caller passed max_bytes=0 (unlimited file output).
            const std::uint64_t effectiveLimit =
                max_bytes > 0 && static_cast<std::uint64_t>(max_bytes) < kMaxInMemorySaveBytes
                    ? static_cast<std::uint64_t>(max_bytes)
                    : static_cast<std::uint64_t>(kMaxInMemorySaveBytes);
            bw.max_bytes = effectiveLimit;

            if (!FPDF_SaveAsCopy(w->core->doc, &bw, FPDF_NO_INCREMENTAL)) {
                return bw.budget_exceeded ? JPDFIUM_ERR_TOO_LARGE : JPDFIUM_ERR_IO;
            }
            int32_t sanitizeRc = applySaveStages(w, bw.buf);
            if (sanitizeRc != JPDFIUM_OK) return sanitizeRc;
            // Same code as the streaming branch so callers see one error
            // category for "output exceeded the budget".
            if (bw.buf.size() > effectiveLimit) return JPDFIUM_ERR_TOO_LARGE;

            std::string staging;
            FILE* f = open_staging_sibling(path, staging);
            if (!f) return JPDFIUM_ERR_IO;
            size_t written = bw.buf.empty() ? 0 : fwrite(bw.buf.data(), 1, bw.buf.size(), f);
            int closeRc = fclose(f);
            if (written != bw.buf.size() || closeRc != 0) {
                std::remove(staging.c_str());
                return JPDFIUM_ERR_IO;
            }
            if (!publish_staged(staging, path)) {
                std::remove(staging.c_str());
                return JPDFIUM_ERR_IO;
            }
            if (out_bytes) *out_bytes = static_cast<int64_t>(written);
            return JPDFIUM_OK;
        }

#if !defined(_WIN32)
        // Fast path: the caller already handed us a fresh, empty, owner-only
        // staging file (OutputTransaction.begin() or docSaveToTempFile()). When
        // no in-place rewrite stage follows, stream PDFium straight into it
        // instead of creating a second sibling temp file and renaming over it.
        if (!needsStructureStage(*w->core) && w->core->erasedGrayImages.empty()) {
            FILE* direct = open_empty_private_staging(path);
            if (direct) {
                const int guardFd = ::dup(::fileno(direct));
                if (guardFd < 0) {
                    // Without a retained descriptor we cannot safely roll back
                    // the exact inode on error; fall back to sibling staging
                    // before writing anything.
                    std::fclose(direct);
                } else {
                    int64_t directWritten = 0;
                    const int32_t directRc =
                        streamDocumentToOpenFile(w->core->doc, direct, max_bytes, directWritten);
                    if (directRc == JPDFIUM_OK) {
                        ::close(guardFd);
                        if (out_bytes) *out_bytes = directWritten;
                        return JPDFIUM_OK;
                    }
                    // Keep the caller-owned empty staging file 0 bytes on error,
                    // retrying if interrupted by a signal.
                    int truncRc = 0;
                    do {
                        truncRc = ::ftruncate(guardFd, 0);
                    } while (truncRc < 0 && errno == EINTR);
                    ::close(guardFd);
                    return truncRc == 0 ? directRc : JPDFIUM_ERR_IO;
                }
            }
        }
#endif

        std::string staging;
        int64_t written = 0;
        int32_t writeRc = streamDocumentToStaging(w->core->doc, path, max_bytes, staging, written);
        if (writeRc != JPDFIUM_OK) return writeRc;

        // Mandatory once redaction rewrote a form: qpdf prunes the staged file
        // into a second one, and any failure refuses the save.
        if (needsStructureStage(*w->core)) {
            std::string pruned;
            FILE* prunedFile = open_staging_sibling(path, pruned);
            if (!prunedFile) {
                std::remove(staging.c_str());
                return JPDFIUM_ERR_IO;
            }
            const StructurePrune prune = dropUnusedStructureFormsFile(staging.c_str(), prunedFile);
            const int closeRc = std::fclose(prunedFile);
            if (prune != StructurePrune::Rewritten) {
                std::remove(pruned.c_str());
                if (prune == StructurePrune::Failed) {
                    std::remove(staging.c_str());
                    return JPDFIUM_ERR_REDACT_UNVERIFIABLE;
                }
            } else {
                std::error_code ec;
                const auto size = std::filesystem::file_size(pruned, ec);
                int32_t pruneRc = JPDFIUM_OK;
                if (closeRc != 0 || ec) {
                    pruneRc = JPDFIUM_ERR_IO;
                } else if (size == 0) {
                    pruneRc = JPDFIUM_ERR_REDACT_UNVERIFIABLE;
                } else if (max_bytes > 0 && static_cast<int64_t>(size) > max_bytes) {
                    pruneRc = JPDFIUM_ERR_TOO_LARGE;
                }
                std::remove(staging.c_str());
                if (pruneRc != JPDFIUM_OK) {
                    std::remove(pruned.c_str());
                    return pruneRc;
                }
                staging = std::move(pruned);
                written = static_cast<int64_t>(size);
            }
        }

        // Gray compaction also streams file-to-file. The compacted file is
        // published only when the rewrite succeeds; otherwise |staging| is.
        if (!w->core->erasedGrayImages.empty()) {
            std::string compacted;
            FILE* compactedFile = open_staging_sibling(path, compacted);
            bool useCompacted = false;
            int64_t compactedBytes = 0;
            if (compactedFile) {
                useCompacted =
                    compactErasedGrayImagesFile(*w->core, staging.c_str(), compactedFile);
                const int closeRc = std::fclose(compactedFile);
                if (useCompacted && closeRc == 0) {
                    std::error_code ec;
                    const auto size = std::filesystem::file_size(compacted, ec);
                    // The first file already fits the budget; only prefer the
                    // compacted file when it does too and really has content.
                    if (ec || size == 0 ||
                        (max_bytes > 0 && static_cast<int64_t>(size) > max_bytes)) {
                        useCompacted = false;
                    } else {
                        compactedBytes = static_cast<int64_t>(size);
                    }
                } else {
                    useCompacted = false;
                }
            }

            if (useCompacted) {
                if (!publish_staged(compacted, path)) {
                    std::remove(compacted.c_str());
                    std::remove(staging.c_str());
                    return JPDFIUM_ERR_IO;
                }
                std::remove(staging.c_str());
                if (out_bytes) *out_bytes = compactedBytes;
                return JPDFIUM_OK;
            }
            if (!compacted.empty()) std::remove(compacted.c_str());
        }

        if (!publish_staged(staging, path)) {
            std::remove(staging.c_str());
            return JPDFIUM_ERR_IO;
        }
        if (out_bytes) *out_bytes = written;
        return JPDFIUM_OK;
    } catch (...) {
        // Never let a C++ exception cross the FFM boundary.
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_doc_save(int64_t doc, const char* path) {
    return jpdfium_doc_save_to_file(doc, path, 0, nullptr);
}

int32_t jpdfium_doc_save_bytes(int64_t doc, uint8_t** data, int64_t* len) {
    DocWrapper* w = decodeDoc(doc);
    if (!w || !w->core || !w->core->doc) return JPDFIUM_ERR_INVALID;
    // Same contract as jpdfium_doc_save_to_file: a half-finished redaction is
    // not savable, and that refusal wins over the pending-marks one.
    if (w->core->hasIncompleteRedaction()) return JPDFIUM_ERR_REDACT_INCOMPLETE;
    if (w->core->hasUnappliedRedactMarks()) return JPDFIUM_ERR_UNCOMMITTED_MARKS;

    struct BufWriter : FPDF_FILEWRITE {
        std::vector<uint8_t> buf;
        bool overflowed = false;
        static int Write(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
            auto* bw = static_cast<BufWriter*>(self);
            if (!inMemorySaveFits(bw->buf.size(), size)) {
                bw->overflowed = true;
                return 0;
            }
            try {
                auto* src = static_cast<const uint8_t*>(data);
                bw->buf.insert(bw->buf.end(), src, src + size);
                return 1;
            } catch (...) {
                return 0;  // never let exceptions cross the C callback
            }
        }
    } bw;
    bw.version = 1;
    bw.WriteBlock = BufWriter::Write;

    if (!FPDF_SaveAsCopy(w->core->doc, &bw, FPDF_NO_INCREMENTAL)) {
        return bw.overflowed ? JPDFIUM_ERR_TOO_LARGE : JPDFIUM_ERR_IO;
    }

    int32_t sanitizeRc = applySaveStages(w, bw.buf);
    if (sanitizeRc != JPDFIUM_OK) return sanitizeRc;
    // The stages above may have grown the buffer past the writer cap.
    if (bw.buf.size() > kMaxInMemorySaveBytes) return JPDFIUM_ERR_TOO_LARGE;

    size_t sz = bw.buf.size();
    // malloc(0) is permitted to return NULL, which is indistinguishable from an
    // allocation failure; an empty save result is legitimate, so allocate one
    // byte for it.
    uint8_t* out = static_cast<uint8_t*>(malloc(sz ? sz : 1));
    if (!out) return JPDFIUM_ERR_NATIVE;
    if (sz) memcpy(out, bw.buf.data(), sz);
    *data = out;
    *len = static_cast<int64_t>(sz);
    return JPDFIUM_OK;
}

void jpdfium_doc_close(int64_t doc) noexcept {
    // Remove from the registry before deleting, and delete only what the
    // registry vouches for. Previously this was `delete decodeDoc(doc)` with an
    // unvalidated cast, so closing a bogus or already-closed handle reached
    // operator delete on an arbitrary address.
    DocWrapper* w = decodeDoc(doc);
    if (!w) return;
    DocHandleRegistry::instance().remove(w);
    delete w;
}

int32_t jpdfium_doc_rotate_pages(int64_t doc, int32_t quarter_turns, int32_t additive) noexcept {
    try {
        DocWrapper* w = decodeDoc(doc);
        if (!w || !w->core || !w->core->doc) return JPDFIUM_ERR_INVALID;
        FPDF_DOCUMENT pdf = w->core->doc;
        const int32_t delta = ((quarter_turns % 4) + 4) % 4;
        const int count = FPDF_GetPageCount(pdf);
        struct Update {
            int index;
            unsigned int object_number;
            int target;
        };
        std::vector<Update> updates;
        updates.reserve(static_cast<size_t>(count > 0 ? count : 0));
        // Validate every page and compute every target before mutating any page,
        // so a later unreadable page cannot leave earlier pages half-rotated.
        for (int i = 0; i < count; ++i) {
            int raw = 0;
            if (EPDF_GetPageRotateByIndex(pdf, i, &raw) == 0) return JPDFIUM_ERR_NOT_FOUND;
            const unsigned int object_number = EPDFDoc_GetPageObjectNumberByIndex(pdf, i);
            int current = 0;
            const bool have_current = raw % 90 == 0;
            if (have_current) current = ((raw / 90) % 4 + 4) % 4;
            if (object_number != 0) {
                // Start load validates that the object is a page leaf without
                // parsing its content; close immediately to keep the metadata path.
                UniquePage leaf(EPDFDoc_StartLoadPageByObjectNumber(pdf, object_number, 0));
                if (!leaf) return JPDFIUM_ERR_NOT_FOUND;
                if (additive != 0 && !have_current) {
                    current = FPDFPage_GetRotation(leaf.get()) & 3;
                }
            } else {
                UniquePage page(FPDF_LoadPage(pdf, i));
                if (!page) return JPDFIUM_ERR_NOT_FOUND;
                if (additive != 0 && !have_current) {
                    current = FPDFPage_GetRotation(page.get()) & 3;
                }
            }
            const int target = additive != 0 ? (current + delta) & 3 : delta;
            updates.push_back(Update{i, object_number, target});
        }
        bool mutated = false;
        for (const Update& update : updates) {
            bool updated = false;
            if (update.object_number != 0) {
                updated = EPDFDoc_SetPageRotationByObjectNumber(pdf, update.object_number,
                                                                update.target) != 0;
            }
            if (!updated) {
                UniquePage page(FPDF_LoadPage(pdf, update.index));
                if (!page) {
                    return mutated ? JPDFIUM_ERR_CONTENT_MUTATED : JPDFIUM_ERR_NOT_FOUND;
                }
                FPDFPage_SetRotation(page.get(), update.target);
            }
            mutated = true;
        }
        return JPDFIUM_OK;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_page_open(int64_t doc, int32_t idx, int64_t* handle) {
    try {
        DocWrapper* w = decodeDoc(doc);
        if (!w || !w->core || !w->core->doc) return JPDFIUM_ERR_INVALID;

        FPDF_PAGE page = FPDF_LoadPage(w->core->doc, idx);
        if (!page) return JPDFIUM_ERR_NOT_FOUND;

        auto* pw = new PageWrapper(page, w->core->doc, idx, w->core);
        PageHandleRegistry::instance().add(pw);
        *handle = encodeHandle(pw);
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_page_width(int64_t page, float* width) {
    try {
        PageWrapper* pw = decodePage(page);
        if (!pw || !pw->page) return JPDFIUM_ERR_INVALID;
        *width = static_cast<float>(FPDF_GetPageWidth(pw->page));
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_page_height(int64_t page, float* height) {
    try {
        PageWrapper* pw = decodePage(page);
        if (!pw || !pw->page) return JPDFIUM_ERR_INVALID;
        *height = static_cast<float>(FPDF_GetPageHeight(pw->page));
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_page_info(int64_t page, float* width, float* height) {
    try {
        PageWrapper* pw = decodePage(page);
        if (!pw || !pw->page || !width || !height) return JPDFIUM_ERR_INVALID;
        *width = static_cast<float>(FPDF_GetPageWidth(pw->page));
        *height = static_cast<float>(FPDF_GetPageHeight(pw->page));
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

void jpdfium_page_close(int64_t page) noexcept {
    // Validate against the registry before touching the pointer. Close must
    // still free the wrapper of a page whose document was replaced, so the
    // staleness check below deliberately does not gate the delete - but
    // membership does, because an unregistered address must never be deleted.
    PageWrapper* pw = reinterpret_cast<PageWrapper*>(static_cast<uintptr_t>(page));
    if (!pw || !PageHandleRegistry::instance().contains(pw)) return;
    if (pw->page) {
        // A pending progressive render holds this raw page identity in its
        // map; retire it before the page itself is freed so a later session
        // step or close can never operate on the freed identity. The stale
        // path must not call into PDFium (its document is gone), so it only
        // forgets the map entry and destroys the caller-owned bitmap.
        if (!pw->stale()) {
            jpdfium_render_abandon_progressive(pw->page);
        } else {
            jpdfium_render_forget_progressive(pw->page);
        }
    }
    PageHandleRegistry::instance().remove(pw);
    // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDelete)
    delete pw;
}

// JSON report of the last sanitize stage ("" when none has run).
int32_t jpdfium_doc_sanitize_report(int64_t doc, char** json) noexcept {
    DocWrapper* w = decodeDoc(doc);
    if (!w || !w->core || !json) return JPDFIUM_ERR_INVALID;
    const std::string& rep = w->core->sanitizeReport;
    char* out = static_cast<char*>(malloc(rep.size() + 1));
    if (!out) return JPDFIUM_ERR_NATIVE;
    memcpy(out, rep.data(), rep.size());
    out[rep.size()] = 0;
    *json = out;
    return JPDFIUM_OK;
}

int32_t jpdfium_doc_set_sanitize_on_save(int64_t doc, int32_t enable) noexcept {
    DocWrapper* w = decodeDoc(doc);
    if (!w || !w->core) return JPDFIUM_ERR_INVALID;
    w->core->sanitizeOnSave = (enable != 0);
    return JPDFIUM_OK;
}

int64_t jpdfium_doc_raw_handle(int64_t doc) noexcept {
    DocWrapper* w = decodeDoc(doc);
    return w && w->core && w->core->doc
               ? static_cast<int64_t>(reinterpret_cast<uintptr_t>(w->core->doc))
               : 0;
}

int64_t jpdfium_page_raw_handle(int64_t page) noexcept {
    PageWrapper* pw = decodePage(page);
    return pw && pw->page ? static_cast<int64_t>(reinterpret_cast<uintptr_t>(pw->page)) : 0;
}

int64_t jpdfium_page_doc_raw_handle(int64_t page) noexcept {
    PageWrapper* pw = decodePage(page);
    return pw && pw->doc ? static_cast<int64_t>(reinterpret_cast<uintptr_t>(pw->doc)) : 0;
}

int32_t jpdfium_import_n_pages_to_one(void* srcDoc, float outputWidth, float outputHeight,
                                      int32_t cols, int32_t rows, uint8_t** output,
                                      int64_t* outputLen) {
    if (!srcDoc || !output || !outputLen || cols < 1 || rows < 1) return JPDFIUM_ERR_INVALID;

    // FPDF_ImportNPagesToOne constructs every source page internally and
    // dereferences a malformed page dictionary without checking it. Reject a
    // document if any page cannot be loaded; this is the same fail-closed
    // posture as the other page mutators.
    auto* source = static_cast<FPDF_DOCUMENT>(srcDoc);
    const int pageCount = FPDF_GetPageCount(source);
    if (pageCount <= 0) return JPDFIUM_ERR_INVALID;
    for (int i = 0; i < pageCount; ++i) {
        FPDF_PAGE page = FPDF_LoadPage(source, i);
        if (!page) return JPDFIUM_ERR_NATIVE;
        FPDF_ClosePage(page);
    }

    FPDF_DOCUMENT nupDoc = FPDF_ImportNPagesToOne(
        source, outputWidth, outputHeight, static_cast<size_t>(cols), static_cast<size_t>(rows));

    if (!nupDoc) return JPDFIUM_ERR_NATIVE;

    struct BufWriter : FPDF_FILEWRITE {
        std::vector<uint8_t> buf;
        bool overflowed = false;
        static int Write(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
            auto* bw = static_cast<BufWriter*>(self);
            if (!inMemorySaveFits(bw->buf.size(), size)) {
                bw->overflowed = true;
                return 0;
            }
            try {
                auto* src = static_cast<const uint8_t*>(data);
                bw->buf.insert(bw->buf.end(), src, src + size);
                return 1;
            } catch (...) {
                return 0;  // never let exceptions cross the C callback
            }
        }
    } bw;
    bw.version = 1;
    bw.WriteBlock = BufWriter::Write;

    int ok = FPDF_SaveAsCopy(nupDoc, &bw, FPDF_NO_INCREMENTAL);
    FPDF_CloseDocument(nupDoc);

    if (bw.overflowed) return JPDFIUM_ERR_TOO_LARGE;
    if (!ok) return JPDFIUM_ERR_IO;

    size_t sz = bw.buf.size();
    uint8_t* out = static_cast<uint8_t*>(malloc(sz ? sz : 1));
    if (!out) return JPDFIUM_ERR_NATIVE;
    if (sz) memcpy(out, bw.buf.data(), sz);
    *output = out;
    *outputLen = static_cast<int64_t>(sz);
    return JPDFIUM_OK;
}
