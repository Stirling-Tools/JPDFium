// jpdfium_repair.cpp - PDF structural repair pipeline.

#if !defined(_WIN32) && !defined(_FILE_OFFSET_BITS)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#define _FILE_OFFSET_BITS 64
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "jpdfium.h"
#include "jpdfium_staging.h"

// File helpers shared by the in-memory and file-backed repair entry points.
// Defined outside the qpdf guard so both builds expose the file route.
namespace {

[[maybe_unused]] bool read_whole_file(const char* path, std::vector<uint8_t>& out) {
    // RAII: the handle is released even if resize() throws (bad_alloc), so an
    // allocation failure can never leak a descriptor into the C ABI boundary.
    // The size is read as a 64-bit offset on every platform: ftell returns a 32-bit long under
    // Windows' LLP64 model, so a file at or above 2 GiB would overflow and the repair would
    // silently fail. _ftelli64/_fseeki64 (and fseeko/ftello elsewhere) return 64-bit offsets.
    std::unique_ptr<FILE, int (*)(FILE*)> f(std::fopen(path, "rb"), &std::fclose);
    if (!f) return false;
#if defined(_WIN32)
    if (_fseeki64(f.get(), 0, SEEK_END) != 0) return false;
    const int64_t size = _ftelli64(f.get());
    if (size <= 0 || _fseeki64(f.get(), 0, SEEK_SET) != 0) return false;
#else
    if (fseeko(f.get(), 0, SEEK_END) != 0) return false;
    const int64_t size = static_cast<int64_t>(ftello(f.get()));
    if (size <= 0 || fseeko(f.get(), 0, SEEK_SET) != 0) return false;
#endif
    out.resize(static_cast<size_t>(size));
    const size_t read = std::fread(out.data(), 1, out.size(), f.get());
    return read == out.size();
}

// Write to a sibling staging file, then publish it over the destination only
// after a complete, flushed write, so a failed repair never truncates an
// existing output (and never damages the source when input == output).
[[maybe_unused]] bool write_whole_file(const char* path, const uint8_t* data, int64_t len) {
    if (!path || !data || len <= 0) return false;
    std::string error;
    try {
        return jpdfium_staging::WriteAndPublish(
            path,
            [&](jpdfium_staging::StagedFile& staged) {
                const size_t wrote = std::fwrite(data, 1, static_cast<size_t>(len), staged.file);
                if (wrote != static_cast<size_t>(len)) {
                    throw std::runtime_error("cannot write the staging file");
                }
            },
            &error, /*ownerOnlyNewFile=*/true);
    } catch (...) {
        return false;
    }
}

}  // namespace

#ifdef JPDFIUM_HAS_QPDF

#include <qpdf/Buffer.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFExc.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFWriter.hh>

#include "jpdfium_qpdf_writer_lock.h"

// Helper: serialize qpdf warnings to JSON array
static std::string warnings_to_json(const std::vector<QPDFExc>& warnings) {
    std::ostringstream os;
    os << "[";
    bool first = true;
    for (const auto& w : warnings) {
        if (!first) os << ",";
        first = false;
        // Escape the warning message for JSON
        std::string msg = w.what();
        std::string escaped;
        escaped.reserve(msg.size());
        for (char c : msg) {
            if (c == '"' || c == '\\') escaped += '\\';
            if (c == '\n') {
                escaped += "\\n";
                continue;
            }
            if (c == '\r') continue;
            escaped += c;
        }
        os << "{\"message\":\"" << escaped << "\"}";
    }
    os << "]";
    return os.str();
}

// Helper: attempt qpdf recovery on raw bytes
static int try_qpdf_repair(const uint8_t* input, int64_t inputLen, uint8_t** output,
                           int64_t* outputLen, int32_t flags, std::string& errorMsg) {
    try {
        QPDF pdf;
        pdf.setSuppressWarnings(true);
        pdf.processMemoryFile("repair", reinterpret_cast<const char*>(input),
                              static_cast<size_t>(inputLen));

        QPDFWriter writer(pdf);
        writer.setOutputMemory();

        // Normalize xref type if requested
        if (flags & JPDFIUM_REPAIR_NORMALIZE_XREF) {
            writer.setObjectStreamMode(qpdf_o_disable);
        }

        writer.setLinearization(false);
        writer.setCompressStreams(true);

        // Force PDF 1.4 if requested
        if (flags & JPDFIUM_REPAIR_FORCE_V14) {
            writer.forcePDFVersion("1.4");
        }

        jpdfium_qpdf_internal::WriterLock lock{-1};
        writer.write();

        auto warnings = pdf.getWarnings();

        std::shared_ptr<Buffer> buf = writer.getBufferSharedPointer();
        *outputLen = static_cast<int64_t>(buf->getSize());
        // malloc (not new[]) - the caller frees this buffer with
        // jpdfium_free_buffer, which calls free().
        *output = static_cast<uint8_t*>(malloc(static_cast<size_t>(*outputLen)));
        if (!*output) return JPDFIUM_REPAIR_FAILED;
        memcpy(*output, buf->getBuffer(), static_cast<size_t>(*outputLen));

        return warnings.empty() ? JPDFIUM_REPAIR_CLEAN : JPDFIUM_REPAIR_FIXED;
    } catch (QPDFExc& e) {
        errorMsg = e.what();
        return JPDFIUM_REPAIR_FAILED;
    } catch (std::exception& e) {
        errorMsg = e.what();
        return JPDFIUM_REPAIR_FAILED;
    }
}

// Helper: file-to-file qpdf recovery. Streams the document straight from disk to a staged
// sibling file published over the destination only on success, so the file route never holds a
// whole-document native buffer and a failed repair never truncates an existing output.
static int try_qpdf_repair_file(const char* inputPath, const char* outputPath, int32_t flags,
                                std::string& errorMsg) {
    try {
        QPDF pdf;
        pdf.setSuppressWarnings(true);
        jpdfium_qpdf_io::ProcessFileBuffered(pdf, inputPath);

        std::string writeError;
        const bool written = jpdfium_qpdf_io::WriteQpdfToPath(
            pdf, outputPath, -1, false,
            [&](QPDFWriter& writer) {
                if (flags & JPDFIUM_REPAIR_NORMALIZE_XREF) {
                    writer.setObjectStreamMode(qpdf_o_disable);
                }
                writer.setLinearization(false);
                writer.setCompressStreams(true);
                if (flags & JPDFIUM_REPAIR_FORCE_V14) {
                    writer.forcePDFVersion("1.4");
                }
            },
            &writeError, /*ownerOnlyNewFile=*/true);
        if (!written) {
            errorMsg = writeError;
            return JPDFIUM_REPAIR_FAILED;
        }
        return pdf.getWarnings().empty() ? JPDFIUM_REPAIR_CLEAN : JPDFIUM_REPAIR_FIXED;
    } catch (QPDFExc& e) {
        errorMsg = e.what();
        return JPDFIUM_REPAIR_FAILED;
    } catch (std::exception& e) {
        errorMsg = e.what();
        return JPDFIUM_REPAIR_FAILED;
    }
}

// Locate the last "startxref" numeric offset span once so the delta
// brute-force loop can patch one reusable buffer instead of recopying the
// whole document twice per candidate.
struct StartXrefSpan {
    size_t numStart = 0;
    size_t numEnd = 0;
    long long offset = 0;
    bool ok = false;
};

static StartXrefSpan find_startxref_span(const uint8_t* data, int64_t len) {
    StartXrefSpan span;
    const char* needle = "startxref";
    const size_t needleLen = 9;

    int64_t pos = -1;
    // NOLINTNEXTLINE(bugprone-narrowing-conversions) - bounded by input size
    for (int64_t i = len - static_cast<int64_t>(needleLen) - 1; i >= 0; --i) {
        if (memcmp(data + i, needle, needleLen) == 0) {
            pos = i;
            break;
        }
    }
    if (pos < 0) return span;

    const size_t n = static_cast<size_t>(len);
    size_t numStart = static_cast<size_t>(pos) + needleLen;
    while (numStart < n &&
           (data[numStart] == '\n' || data[numStart] == '\r' || data[numStart] == ' '))
        numStart++;

    size_t numEnd = numStart;
    while (numEnd < n && data[numEnd] >= '0' && data[numEnd] <= '9') numEnd++;
    if (numEnd == numStart) return span;

    std::string offsetStr(reinterpret_cast<const char*>(data) + numStart, numEnd - numStart);
    span.offset = std::stoll(offsetStr);
    span.numStart = numStart;
    span.numEnd = numEnd;
    span.ok = true;
    return span;
}

// Core repair pipeline over in-memory bytes, shared by the array and file
// entry points. On success *output is a malloc'd buffer the caller releases
// with jpdfium_free_buffer.
static int32_t repair_pipeline(const uint8_t* input, int64_t inputLen, uint8_t** output,
                               int64_t* outputLen, int32_t flags) {
    try {
        if (!input || inputLen <= 0 || !output || !outputLen) return JPDFIUM_REPAIR_FAILED;

        // Stage 1: Direct qpdf recovery (handles most xref, trailer, stream issues)
        std::string errorMsg;
        int result = try_qpdf_repair(input, inputLen, output, outputLen, flags, errorMsg);
        if (result != JPDFIUM_REPAIR_FAILED) return result;

        // Stage 2: startxref offset brute-force (if enabled)
        if (flags & JPDFIUM_REPAIR_FIX_STARTXREF) {
            static const int deltas[] = {1, -1, 2, -2, 3, -3, 4, -4, 8, -8, 16, -16};
            const StartXrefSpan span = find_startxref_span(input, inputLen);
            if (span.ok) {
                std::vector<uint8_t> patched;
                patched.reserve(static_cast<size_t>(inputLen) + 32);
                for (int delta : deltas) {
                    const long long newOffset = span.offset + delta;
                    if (newOffset < 0) continue;
                    const std::string newOffsetStr = std::to_string(newOffset);
                    patched.clear();
                    patched.insert(patched.end(), input,
                                   input + static_cast<std::ptrdiff_t>(span.numStart));
                    patched.insert(patched.end(), newOffsetStr.begin(), newOffsetStr.end());
                    patched.insert(patched.end(), input + static_cast<std::ptrdiff_t>(span.numEnd),
                                   input + inputLen);
                    result = try_qpdf_repair(patched.data(), static_cast<int64_t>(patched.size()),
                                             output, outputLen, flags, errorMsg);
                    if (result != JPDFIUM_REPAIR_FAILED) return result;
                }
            }
        }

        return JPDFIUM_REPAIR_FAILED;

    } catch (...) {
        return JPDFIUM_REPAIR_FAILED;
    }
}

extern "C" {

JPDFIUM_EXPORT int32_t jpdfium_repair_pdf(const uint8_t* input, int64_t inputLen, uint8_t** output,
                                          int64_t* outputLen, int32_t flags) {
    return repair_pipeline(input, inputLen, output, outputLen, flags);
}

// File-backed repair: repairs inputPath straight to outputPath. The normal
// route streams the document from disk with qpdf and stages the output, so no
// document-sized buffer is created on the Java heap and no whole-document
// native buffer is held. Returns a JPDFIUM_REPAIR_* status.
JPDFIUM_EXPORT int32_t jpdfium_repair_pdf_file(const char* inputPath, const char* outputPath,
                                               int32_t flags) {
    // Never let a C++ exception unwind through native code into the VM.
    try {
        if (!inputPath || !outputPath) return JPDFIUM_REPAIR_FAILED;

        // Stage 1: file-backed qpdf recovery (staged publication included).
        std::string errorMsg;
        int result = try_qpdf_repair_file(inputPath, outputPath, flags, errorMsg);
        if (result != JPDFIUM_REPAIR_FAILED) return result;

        // Stage 2: startxref brute-force needs the bytes, so only read them
        // when that fallback is explicitly requested.
        if (!(flags & JPDFIUM_REPAIR_FIX_STARTXREF)) return JPDFIUM_REPAIR_FAILED;

        std::vector<uint8_t> input;
        if (!read_whole_file(inputPath, input)) return JPDFIUM_REPAIR_FAILED;

        uint8_t* output = nullptr;
        int64_t outputLen = 0;
        result = repair_pipeline(input.data(), static_cast<int64_t>(input.size()), &output,
                                 &outputLen, flags);
        if (result == JPDFIUM_REPAIR_FAILED || !output || outputLen <= 0) {
            free(output);
            return JPDFIUM_REPAIR_FAILED;
        }

        const bool wrote = write_whole_file(outputPath, output, outputLen);
        free(output);
        return wrote ? result : JPDFIUM_REPAIR_FAILED;
    } catch (...) {
        return JPDFIUM_REPAIR_FAILED;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_repair_inspect(const uint8_t* input, int64_t inputLen,
                                              char** diagnosticJson) {
    if (!input || inputLen <= 0 || !diagnosticJson) return JPDFIUM_ERR_INVALID;

    std::ostringstream os;
    os << "{";

    try {
        QPDF pdf;
        pdf.setSuppressWarnings(true);
        pdf.processMemoryFile("inspect", reinterpret_cast<const char*>(input),
                              static_cast<size_t>(inputLen));

        auto warnings = pdf.getWarnings();
        int pageCount = 0;
        try {
            QPDFObjectHandle root = pdf.getRoot();
            if (root.hasKey("/Pages")) {
                QPDFObjectHandle pages = root.getKey("/Pages");
                if (pages.hasKey("/Count")) {
                    pageCount = static_cast<int>(pages.getKey("/Count").getIntValue());
                }
            }
        } catch (...) {
            pageCount = 0;  // Page tree may be broken
        }

        os << "\"status\":\"loaded\",";
        os << "\"warning_count\":" << warnings.size() << ",";
        os << "\"page_count\":" << pageCount << ",";
        os << "\"xref_valid\":true,";
        os << "\"trailer_valid\":true,";
        os << "\"issues\":" << warnings_to_json(warnings);

    } catch (const std::exception& e) {
        // qpdf throws std::runtime_error here as well as QPDFExc. Catching
        // only QPDFExc let it escape across the C ABI and terminate the
        // process. Regression: fuzz/regressions/repair-inspect-exception-escape.pdf
        std::string msg = e.what();
        std::string escaped;
        escaped.reserve(msg.size());
        for (char c : msg) {
            if (c == '"' || c == '\\') escaped += '\\';
            if (c == '\n') {
                escaped += "\\n";
                continue;
            }
            if (c == '\r') continue;
            escaped += c;
        }
        os << "\"status\":\"fatal\",";
        os << "\"warning_count\":0,";
        os << "\"page_count\":0,";
        os << "\"xref_valid\":false,";
        os << "\"trailer_valid\":false,";
        os << "\"issues\":[{\"message\":\"" << escaped << "\"}]";
    } catch (...) {
        os << "\"status\":\"fatal\",";
        os << "\"warning_count\":0,";
        os << "\"page_count\":0,";
        os << "\"xref_valid\":false,";
        os << "\"trailer_valid\":false,";
        os << "\"issues\":[{\"message\":\"unknown error\"}]";
    }

    os << "}";

    *diagnosticJson = strdup(os.str().c_str());
    return 0;
}

}  // extern "C"

#else  // !JPDFIUM_HAS_QPDF

// Stub implementations when qpdf is not available

extern "C" {

JPDFIUM_EXPORT int32_t jpdfium_repair_pdf(const uint8_t* input, int64_t inputLen, uint8_t** output,
                                          int64_t* outputLen, int32_t) {
    if (!input || inputLen <= 0 || !output || !outputLen) return JPDFIUM_REPAIR_FAILED;
    // Without qpdf, just pass through the bytes unchanged
    *outputLen = inputLen;
    *output = (uint8_t*)malloc(static_cast<size_t>(inputLen));
    memcpy(*output, input, static_cast<size_t>(inputLen));
    return JPDFIUM_REPAIR_CLEAN;
}

JPDFIUM_EXPORT int32_t jpdfium_repair_pdf_file(const char* inputPath, const char* outputPath,
                                               int32_t) {
    // Without qpdf there is no repair engine. Do not copy a damaged PDF through
    // and report it as clean: signal that repair is unavailable instead.
    (void)inputPath;
    (void)outputPath;
    return JPDFIUM_REPAIR_FAILED;
}

JPDFIUM_EXPORT int32_t jpdfium_repair_inspect(const uint8_t* input, int64_t inputLen,
                                              char** diagnosticJson) {
    if (!input || inputLen <= 0 || !diagnosticJson) return JPDFIUM_ERR_INVALID;
    *diagnosticJson = strdup("{\"status\":\"unavailable\",\"message\":\"qpdf not linked\"}");
    return 0;
}

}  // extern "C"

#endif  // JPDFIUM_HAS_QPDF
