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
#include "jpdfium_staging.h"

namespace {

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
    int rawFd = -1;
    uint64_t fileSize = 0;
    if (!jpdfium_io::PreadBlockCache::OpenRegularFile(path, rawFd, fileSize) || fileSize == 0 ||
        fileSize > static_cast<uint64_t>(std::numeric_limits<unsigned long>::max())) {
        if (rawFd >= 0) ::close(rawFd);
        docOut = FPDF_LoadDocument(path, password);
        return docOut ? JPDFIUM_OK : translatePdfiumError();
    }
    jpdfium_io::ScopedFd fd(rawFd);
    auto reader = std::make_unique<BufferedPreadReader>(rawFd, fileSize);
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
#if defined(_WIN32)
// Reopen a completed sibling staging file for the final verified publication.
// Windows keeps the write handle closed while qpdf reads the path because the
// exclusive create denies read sharing.
FILE* reopen_staged_for_publish(const std::string& path) {
    const std::filesystem::path wide = jpdfium_staging::NativePath(path);
    const int fd = ::_wopen(wide.c_str(), _O_WRONLY | _O_NOINHERIT | _O_BINARY);
    if (fd < 0) return nullptr;
    FILE* f = ::_fdopen(fd, "wb");
    if (!f) ::_close(fd);
    return f;
}
#endif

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
        if (jpdfium_staging::IsSaveAlias(w->core->sourcePath, path)) {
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
            //
            // The buffered stages reload through an int-length API, so the
            // effective budget never exceeds the in-memory save limit even
            // when the caller passed max_bytes=0 (unlimited file output).
            const uint64_t effectiveLimit =
                max_bytes > 0 && static_cast<uint64_t>(max_bytes) < kMaxInMemorySaveBytes
                    ? static_cast<uint64_t>(max_bytes)
                    : static_cast<uint64_t>(kMaxInMemorySaveBytes);
            std::vector<uint8_t> buf;
            const int32_t saveRc =
                jpdfium_io::SavePdfToMemory(w->core->doc, buf, FPDF_NO_INCREMENTAL, effectiveLimit);
            if (saveRc != JPDFIUM_OK) return saveRc;
            const int32_t sanitizeRc = applySaveStages(w, buf);
            if (sanitizeRc != JPDFIUM_OK) return sanitizeRc;
            // Same code as the streaming branch so callers see one error
            // category for "output exceeded the budget".
            if (buf.size() > effectiveLimit) return JPDFIUM_ERR_TOO_LARGE;

            std::string error;
            bool published = false;
            try {
                published = jpdfium_staging::WriteAndPublish(
                    path,
                    [&](jpdfium_staging::StagedFile& staged) {
                        if (buf.empty()) return;
                        if (std::fwrite(buf.data(), 1, buf.size(), staged.file) != buf.size()) {
                            throw std::runtime_error("cannot write the staged PDF");
                        }
                    },
                    &error);
            } catch (const std::runtime_error&) {
                return JPDFIUM_ERR_IO;
            }
            if (!published) return JPDFIUM_ERR_IO;
            if (out_bytes) *out_bytes = static_cast<int64_t>(buf.size());
            return JPDFIUM_OK;
        }

        const bool hasStructureStage = needsStructureStage(*w->core);
        const bool hasGrayStage = !w->core->erasedGrayImages.empty();

        if (!hasStructureStage && !hasGrayStage) {
            // The POSIX path owns the direct private-staging fast path and
            // sibling publish entirely through fds: no FILE*, no fdopen, no
            // setvbuf allocation, no flockfile, no dup() guard.
            struct SaveFailure {
                int32_t rc;
            };
            int64_t written = 0;
            std::string error;
            bool published = false;
            try {
#if !defined(_WIN32)
                published = jpdfium_staging::WriteAndPublishFd(
                    path,
                    [&](int fd, const char*) {
                        int64_t fileBytes = 0;
                        const int32_t rc =
                            jpdfium_io::SavePdfToFd(w->core->doc, fd, max_bytes, fileBytes);
                        if (rc != JPDFIUM_OK) throw SaveFailure{rc};
                        written = fileBytes;
                    },
                    &error);
#else
                published = jpdfium_staging::WriteAndPublish(
                    path,
                    [&](jpdfium_staging::StagedFile& staged) {
                        int64_t fileBytes = 0;
                        const int32_t rc = jpdfium_io::SavePdfToOpenFileNoClose(
                            w->core->doc, staged.file, max_bytes, fileBytes);
                        if (rc != JPDFIUM_OK) throw SaveFailure{rc};
                        written = fileBytes;
                    },
                    &error);
#endif
            } catch (const SaveFailure& e) {
                return e.rc;
            } catch (const std::runtime_error&) {
                return JPDFIUM_ERR_IO;
            }
            if (!published) return JPDFIUM_ERR_IO;
            if (out_bytes) *out_bytes = written;
            return JPDFIUM_OK;
        }

        // Post-save qpdf stages need a completed input file, so always stage a
        // sibling and never write in place.
        jpdfium_staging::StagedFile staged;
        try {
            jpdfium_staging::OpenUniqueSibling(path, &staged);
        } catch (const std::runtime_error&) {
            return JPDFIUM_ERR_IO;
        }
        int64_t written = 0;
        {
            const int32_t rc =
                jpdfium_io::SavePdfToOpenFileNoClose(w->core->doc, staged.file, max_bytes, written);
            if (rc != JPDFIUM_OK) {
                jpdfium_staging::DiscardStaged(&staged);
                return rc;
            }
        }
#if defined(_WIN32)
        // Release the write handle before qpdf reads the staged path, checking
        // both flush and close so delayed I/O errors surface.
        const bool baseFlushed = std::fflush(staged.file) == 0 && std::ferror(staged.file) == 0;
        const int baseCloseRc = std::fclose(staged.file);
        staged.file = nullptr;
        if (!baseFlushed || baseCloseRc != 0) {
            jpdfium_staging::DiscardStaged(&staged);
            return JPDFIUM_ERR_IO;
        }
#endif

        // Mandatory once redaction rewrote a form: qpdf prunes the staged file
        // into a second one, and any failure refuses the save.
        if (hasStructureStage) {
            jpdfium_staging::StagedFile pruned;
            try {
                jpdfium_staging::OpenUniqueSibling(path, &pruned);
            } catch (const std::runtime_error&) {
                jpdfium_staging::DiscardStaged(&staged);
                return JPDFIUM_ERR_IO;
            }
            const StructurePrune prune =
                dropUnusedStructureFormsFile(staged.path.c_str(), pruned.file);
            if (prune != StructurePrune::Rewritten) {
                jpdfium_staging::DiscardStaged(&pruned);
                if (prune == StructurePrune::Failed) {
                    jpdfium_staging::DiscardStaged(&staged);
                    return JPDFIUM_ERR_REDACT_UNVERIFIABLE;
                }
            } else {
                const bool flushed = std::fflush(pruned.file) == 0 && std::ferror(pruned.file) == 0;
                struct stat st;
                std::memset(&st, 0, sizeof(st));
                const bool statOk = ::fstat(::fileno(pruned.file), &st) == 0;
                const int closeRc = std::fclose(pruned.file);
                pruned.file = nullptr;
                int32_t pruneRc = JPDFIUM_OK;
                if (!flushed || !statOk || closeRc != 0) {
                    pruneRc = JPDFIUM_ERR_IO;
                } else if (st.st_size == 0) {
                    pruneRc = JPDFIUM_ERR_REDACT_UNVERIFIABLE;
                } else if (max_bytes > 0 && st.st_size > max_bytes) {
                    pruneRc = JPDFIUM_ERR_TOO_LARGE;
                }
                if (pruneRc != JPDFIUM_OK) {
                    jpdfium_staging::DiscardStaged(&pruned);
                    jpdfium_staging::DiscardStaged(&staged);
                    return pruneRc;
                }
                written = static_cast<int64_t>(st.st_size);
                jpdfium_staging::DiscardStaged(&staged);
                staged = pruned;
                pruned.path.clear();
            }
        }

        // Gray compaction also streams file-to-file. The compacted file is
        // published only when the rewrite and final close succeed; otherwise
        // the staged file is published unchanged.
        if (hasGrayStage) {
#if defined(_WIN32)
            if (staged.file) {
                const bool gFlushed =
                    std::fflush(staged.file) == 0 && std::ferror(staged.file) == 0;
                const int gCloseRc = std::fclose(staged.file);
                staged.file = nullptr;
                if (!gFlushed || gCloseRc != 0) {
                    jpdfium_staging::DiscardStaged(&staged);
                    return JPDFIUM_ERR_IO;
                }
            }
#endif
            jpdfium_staging::StagedFile compacted;
            try {
                jpdfium_staging::OpenUniqueSibling(path, &compacted);
            } catch (const std::runtime_error&) {
                // Compaction is best effort: keep the staged original.
            }
            if (compacted.file) {
                const bool compactedOk =
                    compactErasedGrayImagesFile(*w->core, staged.path.c_str(), compacted.file);
                const bool flushed = compactedOk && std::fflush(compacted.file) == 0 &&
                                     std::ferror(compacted.file) == 0;
                struct stat st;
                std::memset(&st, 0, sizeof(st));
                const bool statOk = flushed && ::fstat(::fileno(compacted.file), &st) == 0;
                const int closeRc = std::fclose(compacted.file);
                compacted.file = nullptr;
                if (statOk && closeRc == 0 && st.st_size > 0 &&
                    !(max_bytes > 0 && st.st_size > max_bytes)) {
                    jpdfium_staging::DiscardStaged(&staged);
                    staged = compacted;
                    compacted.path.clear();
                    written = static_cast<int64_t>(st.st_size);
                } else {
                    jpdfium_staging::DiscardStaged(&compacted);
                }
            }
        }

#if defined(_WIN32)
        if (!staged.file) staged.file = reopen_staged_for_publish(staged.path);
        if (!staged.file) {
            jpdfium_staging::DiscardStaged(&staged);
            return JPDFIUM_ERR_IO;
        }
#endif
        if (staged.file && !jpdfium_staging::ApplyPublishModeTo(staged.file, path)) {
            jpdfium_staging::DiscardStaged(&staged);
            return JPDFIUM_ERR_IO;
        }
        std::string error;
        if (!jpdfium_staging::PublishStagedFile(&staged, path, &error)) {
            jpdfium_staging::DiscardStaged(&staged);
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

    std::vector<uint8_t> buf;
    const int32_t saveRc = jpdfium_io::SavePdfToMemory(w->core->doc, buf);
    if (saveRc != JPDFIUM_OK) return saveRc;

    int32_t sanitizeRc = applySaveStages(w, buf);
    if (sanitizeRc != JPDFIUM_OK) return sanitizeRc;
    // The stages above may have grown the buffer past the writer cap.
    if (buf.size() > kMaxInMemorySaveBytes) return JPDFIUM_ERR_TOO_LARGE;

    size_t sz = buf.size();
    // malloc(0) is permitted to return NULL, which is indistinguishable from an
    // allocation failure; an empty save result is legitimate, so allocate one
    // byte for it.
    uint8_t* out = static_cast<uint8_t*>(malloc(sz ? sz : 1));
    if (!out) return JPDFIUM_ERR_NATIVE;
    if (sz) memcpy(out, buf.data(), sz);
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

    std::vector<uint8_t> buf;
    const int32_t saveRc = jpdfium_io::SavePdfToMemory(nupDoc, buf);
    FPDF_CloseDocument(nupDoc);
    if (saveRc != JPDFIUM_OK) return saveRc;

    size_t sz = buf.size();
    uint8_t* out = static_cast<uint8_t*>(malloc(sz ? sz : 1));
    if (!out) return JPDFIUM_ERR_NATIVE;
    if (sz) memcpy(out, buf.data(), sz);
    *output = out;
    *outputLen = static_cast<int64_t>(sz);
    return JPDFIUM_OK;
}
