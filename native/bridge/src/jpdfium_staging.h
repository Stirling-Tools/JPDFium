#ifndef JPDFIUM_STAGING_H
#define JPDFIUM_STAGING_H

#include <fcntl.h>
#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "jpdfium_io.h"
#ifdef JPDFIUM_HAS_QPDF
#include <qpdf/InputSource.hh>
#include <qpdf/Pipeline.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFWriter.hh>

#include "jpdfium_qpdf_writer_lock.h"
#endif

#if defined(_WIN32)
#include <io.h>
#include <share.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace jpdfium_staging {

// Best-effort large stdio buffer; must be called before the first I/O on file.
inline void ConfigureStdioBuffer(FILE* file) {
    if (file) {
        (void)std::setvbuf(file, nullptr, _IOFBF, static_cast<size_t>(256) * 1024);
    }
}

inline std::filesystem::path NativePath(const std::string& utf8) {
    return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
}

inline std::string Utf8(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

// True when saving to |destPath| would overwrite the document's own backing
// file. String equality misses /a/../x.pdf, relative paths and symlinks, so
// compare filesystem identity when both exist, otherwise normalized paths.
inline bool IsSaveAlias(const std::string& sourcePath, const char* destPath) {
    if (sourcePath.empty() || !destPath || !*destPath) return false;
    const std::filesystem::path src = NativePath(sourcePath);
    const std::filesystem::path dst = NativePath(destPath);
    std::error_code ec;
    if (std::filesystem::exists(src, ec) && std::filesystem::exists(dst, ec)) {
        std::error_code ec2;
        if (std::filesystem::equivalent(src, dst, ec2) && !ec2) return true;
        if (!ec2) return false;
    }
    try {
        const auto srcAbs = std::filesystem::absolute(src).lexically_normal();
        const auto dstAbs = std::filesystem::absolute(dst).lexically_normal();
        return srcAbs == dstAbs;
    } catch (...) {
        return sourcePath == destPath;
    }
}

// Names JPDFium itself hands out for private staging files. Only these may use
// the direct in-place fast path; ordinary destination names always publish
// atomically through a sibling. Deliberately excludes arbitrary names such as
// "ordinary-native-empty.pdf".
inline bool IsJpdfiumStagingName(const char* path) {
    if (!path || !*path) return false;
    const char* slash = std::strrchr(path, '/');
    const char* base = slash ? slash + 1 : path;
    static constexpr const char* kPrefixes[] = {
        ".jpdfium-save-", "jpdfium-save-", "jpdfium-stage",    "jpdfium-merge",
        "jpdfium-split",  "jpdfium-pdfx-", "jpdfium-pipeline-"};
    for (const char* prefix : kPrefixes) {
        if (std::strncmp(base, prefix, std::strlen(prefix)) == 0) return true;
    }
    return false;
}

struct StagedFile {
    std::string path;
    FILE* file = nullptr;
};

// Creates a unique sibling of out_path with an exclusive, owner-only create that
// refuses a symlink, and keeps it open so it is never reopened by name.
inline void OpenUniqueSibling(const std::string& out_path, StagedFile* staged) {
    const std::filesystem::path target = NativePath(out_path);
    const std::filesystem::path dir =
        target.has_parent_path() ? target.parent_path() : std::filesystem::path(".");
    const std::u8string stem = target.filename().u8string();
    std::random_device rd;
    for (int attempt = 0; attempt < 64; ++attempt) {
        const uint64_t token = (static_cast<uint64_t>(rd()) << 32) | rd();
        const std::string suffix = "." + std::to_string(token) + ".jpdfium-tmp";
        const std::filesystem::path candidate =
            dir / (stem + std::u8string(suffix.begin(), suffix.end()));
#if defined(_WIN32)
        int fd = -1;
        if (::_wsopen_s(&fd, candidate.c_str(),
                        _O_WRONLY | _O_CREAT | _O_EXCL | _O_NOINHERIT | _O_BINARY, _SH_DENYRW,
                        _S_IREAD | _S_IWRITE) != 0) {
            continue;
        }
        FILE* file = ::_fdopen(fd, "wb");
        if (!file) {
            ::_close(fd);
            std::error_code ec;
            std::filesystem::remove(candidate, ec);
            continue;
        }
        ConfigureStdioBuffer(file);
#else
        int flags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
        const int fd = ::open(candidate.c_str(), flags, 0600);
        if (fd < 0) continue;
        FILE* file = ::fdopen(fd, "wb");
        if (!file) {
            ::close(fd);
            std::error_code ec;
            std::filesystem::remove(candidate, ec);
            continue;
        }
        ConfigureStdioBuffer(file);
#endif
        staged->path = Utf8(candidate);
        staged->file = file;
        return;
    }
    throw std::runtime_error("cannot create a temporary output file");
}

inline void DiscardStaged(StagedFile* staged) {
    if (staged->file) {
        std::fclose(staged->file);
        staged->file = nullptr;
    }
    if (!staged->path.empty()) {
        std::error_code ec;
        std::filesystem::remove(NativePath(staged->path), ec);
    }
}

#if !defined(_WIN32)
// Opens a caller-supplied JPDFium staging path (.jpdfium-save-* or
// jpdfium-save-*) that is already a brand-new, empty, exclusive, owner-only
// staging file. Writing straight into it avoids creating a second sibling temp
// file and renaming over an empty file. Restricting to JPDFium's explicit
// staging prefixes preserves atomic sibling-staging visibility for ordinary
// destination files, and O_NONBLOCK prevents blocking on a readerless FIFO
// before fstat rejects it.
inline int OpenEmptyPrivateStagingFd(const char* path) {
    if (!IsJpdfiumStagingName(path)) return -1;
    int flags = O_WRONLY | O_NOFOLLOW | O_NONBLOCK;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    const int fd = ::open(path, flags);
    if (fd < 0) return -1;
    struct stat st;
    std::memset(&st, 0, sizeof(st));
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != 0 ||
        (st.st_mode & 0777) != 0600 || st.st_nlink != 1 || st.st_uid != ::geteuid()) {
        ::close(fd);
        return -1;
    }
    return fd;
}

inline FILE* OpenEmptyPrivateStaging(const char* path) {
    const int fd = OpenEmptyPrivateStagingFd(path);
    if (fd < 0) return nullptr;
    FILE* f = ::fdopen(fd, "wb");
    if (!f) {
        ::close(fd);
        return nullptr;
    }
    ConfigureStdioBuffer(f);
    return f;
}

// FD-native sibling staging: exclusive owner-only create that refuses a
// symlink, with no fdopen/setvbuf allocation.
inline int OpenUniqueSiblingFd(const std::string& out_path, std::string& stagingPathOut) {
    const std::filesystem::path target = NativePath(out_path);
    const std::filesystem::path dir =
        target.has_parent_path() ? target.parent_path() : std::filesystem::path(".");
    const std::u8string stem = target.filename().u8string();
    std::random_device rd;
    for (int attempt = 0; attempt < 64; ++attempt) {
        const uint64_t token = (static_cast<uint64_t>(rd()) << 32) | rd();
        const std::string suffix = "." + std::to_string(token) + ".jpdfium-tmp";
        const std::filesystem::path candidate =
            dir / (stem + std::u8string(suffix.begin(), suffix.end()));
        int flags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
        std::string candidateUtf8 = Utf8(candidate);
        const int fd = ::open(candidate.c_str(), flags, 0600);
        if (fd < 0) continue;
        stagingPathOut = std::move(candidateUtf8);
        return fd;
    }
    throw std::runtime_error("cannot create a temporary output file");
}

// A new destination gets the mode a plain create in its directory would give it,
// less world write.
// That is measured on a throwaway file rather than by reading the umask, because
// reading the umask means setting it process-wide while other threads create files.
inline mode_t NewFileMode(const std::filesystem::path& dir) {
    std::random_device rd;
    for (int attempt = 0; attempt < 64; ++attempt) {
        const uint64_t token = (static_cast<uint64_t>(rd()) << 32) | rd();
        const std::filesystem::path probe = dir / (".jpdfium-mode." + std::to_string(token));
        int flags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
        const int fd = ::open(probe.c_str(), flags, 0664);
        if (fd < 0) {
            if (errno == EEXIST) continue;
            break;
        }
        struct stat st;
        std::memset(&st, 0, sizeof(st));
        const bool measured = ::fstat(fd, &st) == 0;
        ::close(fd);
        ::unlink(probe.c_str());
        if (measured) return st.st_mode & 07777;
        break;
    }
    return 0600;
}

inline mode_t PublishMode(const char* destination, bool ownerOnlyNewFile = false) {
    struct stat st;
    std::memset(&st, 0, sizeof(st));
    if (::stat(destination, &st) == 0) return st.st_mode & 07777;
    if (ownerOnlyNewFile) return 0600;
    const std::filesystem::path target = NativePath(destination);
    return NewFileMode(target.has_parent_path() ? target.parent_path()
                                                : std::filesystem::path("."));
}

// Publishes an open FD-staged sibling atomically, verifying the inode before
// closing, checking the final close BEFORE renaming so quota/NFS errors never
// replace the destination, and verifying the inode after the rename.
inline bool PublishStagedFd(jpdfium_io::ScopedFd& fd, const std::string& stagingPath,
                            const char* destination, std::string* error,
                            bool ownerOnlyNewFile = false) {
    if (fd.get() < 0) {
        if (error) *error = "the staging file is empty";
        return false;
    }
    struct stat own;
    struct stat entry;
    struct stat after;
    std::memset(&own, 0, sizeof(own));
    if (::fstat(fd.get(), &own) != 0 || own.st_size <= 0) {
        if (error) *error = "the staging file is empty";
        return false;
    }
    if (::fchmod(fd.get(), PublishMode(destination, ownerOnlyNewFile)) != 0) {
        if (error) *error = "cannot set the permissions of the staging file";
        return false;
    }
    std::memset(&entry, 0, sizeof(entry));
    if (::lstat(stagingPath.c_str(), &entry) != 0 || !S_ISREG(entry.st_mode) ||
        entry.st_dev != own.st_dev || entry.st_ino != own.st_ino) {
        if (error) *error = "the staging file was replaced before publication";
        return false;
    }
    if (::close(fd.release()) != 0) {
        if (error) *error = "cannot close the staging file before publication";
        return false;
    }
    if (std::rename(stagingPath.c_str(), destination) != 0) {
        if (error) *error = "cannot publish the staging file";
        return false;
    }
    std::memset(&after, 0, sizeof(after));
    const bool same = ::lstat(destination, &after) == 0 && after.st_dev == own.st_dev &&
                      after.st_ino == own.st_ino;
    if (!same) {
        if (error) *error = "the destination was replaced during publication";
        return false;
    }
    return true;
}
#endif

inline bool ApplyPublishModeTo(FILE* file, const char* destination, bool ownerOnlyNewFile = false) {
#ifndef _WIN32
    return ::fchmod(::fileno(file), PublishMode(destination, ownerOnlyNewFile)) == 0;
#else
    (void)file;
    (void)destination;
    (void)ownerOnlyNewFile;
    return true;
#endif
}

inline bool PublishStagedFile(StagedFile* staged, const char* destination, std::string* error,
                              bool ownerOnlyNewFile = false) {
    FILE* file = staged->file;
    staged->file = nullptr;
    if (file) {
        if (std::fflush(file) != 0 || std::ferror(file) != 0) {
            std::fclose(file);
            if (error) *error = "cannot flush the staging file";
            return false;
        }
    }
#if defined(_WIN32)
    if (file) {
        struct _stat64 own;
        const bool sized = ::_fstat64(::_fileno(file), &own) == 0 && own.st_size > 0;
        const int closeRc = std::fclose(file);
        if (!sized) {
            if (error) *error = "the staging file is empty";
            return false;
        }
        if (closeRc != 0) {
            if (error) *error = "cannot close the staging file before publication";
            return false;
        }
    }
    // MoveFileEx replaces an existing destination atomically; std::rename cannot.
    if (!::MoveFileExW(NativePath(staged->path).c_str(), NativePath(destination).c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        if (error) *error = "cannot publish the staging file";
        return false;
    }
    return true;
#else
    struct stat own;
    struct stat entry;
    struct stat after;
    std::memset(&own, 0, sizeof(own));
    std::memset(&entry, 0, sizeof(entry));
    std::memset(&after, 0, sizeof(after));
    if (file) {
        const int fd = ::fileno(file);
        if (::fstat(fd, &own) != 0 || own.st_size == 0) {
            std::fclose(file);
            if (error) *error = "the staging file is empty";
            return false;
        }
        if (::lstat(staged->path.c_str(), &entry) != 0 || !S_ISREG(entry.st_mode) ||
            entry.st_dev != own.st_dev || entry.st_ino != own.st_ino) {
            std::fclose(file);
            if (error) *error = "the staging file was replaced before publication";
            return false;
        }
        if (std::fclose(file) != 0) {
            if (error) *error = "cannot close the staging file before publication";
            return false;
        }
    } else {
        // Already flushed and closed by the caller (e.g. post-save qpdf stage);
        // apply destination permissions and verify regular non-empty file before rename.
        if (::lstat(staged->path.c_str(), &own) != 0 || !S_ISREG(own.st_mode) || own.st_size == 0) {
            if (error) *error = "the staging file is empty";
            return false;
        }
        if (::chmod(staged->path.c_str(), PublishMode(destination, ownerOnlyNewFile)) != 0) {
            if (error) *error = "cannot set the permissions of the staging file";
            return false;
        }
    }
    if (std::rename(staged->path.c_str(), destination) != 0) {
        if (error) *error = "cannot publish the staging file";
        return false;
    }
    const bool same = ::lstat(destination, &after) == 0 && after.st_dev == own.st_dev &&
                      after.st_ino == own.st_ino;
    if (!same) {
        if (error) *error = "the destination was replaced during publication";
        return false;
    }
    return true;
#endif
}

template <typename Write>
bool WriteAndPublish(const char* destination, Write&& write, std::string* error,
                     bool ownerOnlyNewFile = false) {
#if !defined(_WIN32)
    // Fast path: the caller already handed us a fresh, empty, owner-only
    // staging file (OutputTransaction.begin() or docSaveToTempFile()). Write
    // straight into it instead of creating a second sibling temp file.
    FILE* direct = OpenEmptyPrivateStaging(destination);
    if (direct) {
        const int guardFd = ::dup(::fileno(direct));
        if (guardFd < 0) {
            // Without a retained descriptor we cannot safely roll back the
            // exact inode on error; fall through to sibling staging before
            // writing anything.
            std::fclose(direct);
        } else {
            StagedFile directStaged{destination, direct};
            bool failed = false;
            try {
                write(directStaged);
                const bool flushed =
                    std::fflush(directStaged.file) == 0 && std::ferror(directStaged.file) == 0;
                struct stat st;
                std::memset(&st, 0, sizeof(st));
                const bool sized = ::fstat(guardFd, &st) == 0 && st.st_size > 0;
                FILE* stream = directStaged.file;
                directStaged.file = nullptr;
                const bool closed = std::fclose(stream) == 0;
                if (flushed && sized && closed) {
                    ::close(guardFd);
                    return true;
                }
                failed = true;
            } catch (...) {
                if (directStaged.file) {
                    std::fclose(directStaged.file);
                    directStaged.file = nullptr;
                }
                int truncRc = 0;
                do {
                    truncRc = ::ftruncate(guardFd, 0);
                } while (truncRc < 0 && errno == EINTR);
                ::close(guardFd);
                throw;
            }
            if (failed) {
                int truncRc = 0;
                do {
                    truncRc = ::ftruncate(guardFd, 0);
                } while (truncRc < 0 && errno == EINTR);
                ::close(guardFd);
                if (error) *error = "cannot publish the direct staging file";
                return false;
            }
        }
    }
#endif
    StagedFile staged;
    try {
        OpenUniqueSibling(destination, &staged);
        write(staged);
        if (std::fflush(staged.file) != 0) {
            throw std::runtime_error("cannot flush the staging file");
        }
        if (!ApplyPublishModeTo(staged.file, destination, ownerOnlyNewFile)) {
            throw std::runtime_error("cannot set the permissions of the staging file");
        }
    } catch (...) {
        DiscardStaged(&staged);
        throw;
    }
    if (!PublishStagedFile(&staged, destination, error, ownerOnlyNewFile)) {
        DiscardStaged(&staged);
        return false;
    }
    return true;
}

#if !defined(_WIN32)
// FD-native WriteAndPublish: the callback receives the output fd directly.
// Direct private staging takes ownership of the opened descriptor (no dup guard,
// no FILE*, no fdopen/setvbuf); failures roll the exact inode back to zero,
// including after a delayed close() error via inode-verified reopen+ftruncate.
// Ordinary destinations stage through an exclusive sibling fd and rename.
template <typename WriteFdFn>
bool WriteAndPublishFd(const char* destination, WriteFdFn&& writeFd, std::string* error,
                       bool ownerOnlyNewFile = false) {
    if (!destination || !*destination) {
        if (error) *error = "invalid destination path";
        return false;
    }
    const int directFd = OpenEmptyPrivateStagingFd(destination);
    if (directFd >= 0) {
        jpdfium_io::ScopedFd owned(directFd);
        bool failed = false;
        struct stat st;
        std::memset(&st, 0, sizeof(st));
        bool haveStat = false;
        try {
            writeFd(owned.get(), destination);
            haveStat = ::fstat(owned.get(), &st) == 0;
            if (!haveStat || st.st_size <= 0) {
                failed = true;
            } else if (::close(owned.release()) != 0) {
                failed = true;
            } else {
                return true;
            }
        } catch (...) {
            if (owned.get() >= 0) {
                int truncRc = 0;
                do {
                    truncRc = ::ftruncate(owned.get(), 0);
                } while (truncRc < 0 && errno == EINTR);
            }
            throw;
        }
        if (failed) {
            if (owned.get() >= 0) {
                int truncRc = 0;
                do {
                    truncRc = ::ftruncate(owned.get(), 0);
                } while (truncRc < 0 && errno == EINTR);
            } else if (haveStat) {
                int flags = O_WRONLY | O_NOFOLLOW;
#ifdef O_CLOEXEC
                flags |= O_CLOEXEC;
#endif
                const int reopenFd = ::open(destination, flags);
                if (reopenFd >= 0) {
                    struct stat cur;
                    std::memset(&cur, 0, sizeof(cur));
                    if (::fstat(reopenFd, &cur) == 0 && cur.st_dev == st.st_dev &&
                        cur.st_ino == st.st_ino) {
                        int truncRc = 0;
                        do {
                            truncRc = ::ftruncate(reopenFd, 0);
                        } while (truncRc < 0 && errno == EINTR);
                    }
                    ::close(reopenFd);
                }
            }
            if (error) *error = "cannot publish the direct staging file";
            return false;
        }
    }

    std::string stagingPath;
    const int sibFd = OpenUniqueSiblingFd(destination, stagingPath);
    jpdfium_io::ScopedFd owned(sibFd);
    bool ok = false;
    try {
        writeFd(owned.get(), stagingPath.c_str());
        std::string publishError;
        ok = PublishStagedFd(owned, stagingPath, destination, &publishError, ownerOnlyNewFile);
        if (!ok && error) *error = publishError;
    } catch (...) {
        (void)::unlink(stagingPath.c_str());
        throw;
    }
    if (!ok) {
        (void)::unlink(stagingPath.c_str());
        return false;
    }
    return true;
}
#endif

}  // namespace jpdfium_staging

#ifdef JPDFIUM_HAS_QPDF

namespace jpdfium_qpdf_io {

// Large buffered stdio file descriptor. Ownership is explicit so call sites can
// release the FILE* to QPDFWriter only after setOutputFile succeeds.
class UniqueFile {
   public:
    explicit UniqueFile(FILE* file = nullptr) : file_(file) {}
    ~UniqueFile() {
        (void)close();
    }
    UniqueFile(const UniqueFile&) = delete;
    UniqueFile& operator=(const UniqueFile&) = delete;

    FILE* get() const {
        return file_;
    }

    FILE* release() {
        FILE* file = file_;
        file_ = nullptr;
        return file;
    }

    bool close() {
        if (!file_) return true;
        FILE* file = file_;
        file_ = nullptr;
        return std::fclose(file) == 0;
    }

   private:
    FILE* file_;
};

// QPDF's Pl_StdioFile issues one fwrite per token. Coalesce tiny writes into a
// 64 KiB buffer and flush straight through to the underlying FILE*.
class Pl_BufferedFile final : public Pipeline {
   public:
    Pl_BufferedFile(char const* identifier, FILE* file, size_t capacity = 64 * 1024)
        : Pipeline(identifier, nullptr), file_(file), buffer_(capacity) {}
    Pl_BufferedFile(const Pl_BufferedFile&) = delete;
    Pl_BufferedFile& operator=(const Pl_BufferedFile&) = delete;

    void write(unsigned char const* data, size_t len) override {
        if (len == 0) return;
        if (len >= buffer_.size() - used_) {
            Flush();
            if (len >= buffer_.size()) {
                WriteAll(data, len);
                return;
            }
        }
        std::memcpy(buffer_.data() + used_, data, len);
        used_ += len;
    }

    void finish() override {
        Flush();
    }

   private:
    void Flush() {
        if (used_ == 0) return;
        const size_t count = used_;
        used_ = 0;
        WriteAll(buffer_.data(), count);
    }

    void WriteAll(unsigned char const* data, size_t len) {
        while (len > 0) {
            const size_t written = std::fwrite(data, 1, len, file_);
            if (written == 0) {
                throw std::runtime_error(std::string(getIdentifier()) +
                                         ": failed writing buffered output");
            }
            data += written;
            len -= written;
        }
    }

    FILE* file_;
    std::vector<unsigned char> buffer_;
    size_t used_ = 0;
};

// Buffered writer output: QPDFWriter calls finish() on the pipeline, and the
// caller retains ownership of the FILE*.
class BufferedFileWriter {
   public:
    BufferedFileWriter(char const* identifier, FILE* file) : pipeline_(identifier, file) {}
    BufferedFileWriter(const BufferedFileWriter&) = delete;
    BufferedFileWriter& operator=(const BufferedFileWriter&) = delete;

    void attach(QPDFWriter& writer) {
        writer.setOutputPipeline(&pipeline_);
    }

    void finish() {
        pipeline_.finish();
    }

   private:
    Pl_BufferedFile pipeline_;
};

#if !defined(_WIN32)
// QPDF output pipeline writing straight to a POSIX fd through the thread-local
// BufferedFdWriter: no FILE*, no flockfile, no double buffering.
class Pl_BufferedFd final : public Pipeline {
   public:
    Pl_BufferedFd(char const* identifier, int fd) : Pipeline(identifier, nullptr), writer_(fd) {}
    Pl_BufferedFd(const Pl_BufferedFd&) = delete;
    Pl_BufferedFd& operator=(const Pl_BufferedFd&) = delete;

    void write(unsigned char const* data, size_t len) override {
        if (len == 0) return;
        if (!writer_.write(data, len)) {
            throw std::runtime_error(std::string(getIdentifier()) +
                                     ": failed writing buffered output");
        }
    }

    void finish() override {
        if (!writer_.flush()) {
            throw std::runtime_error(std::string(getIdentifier()) +
                                     ": failed writing buffered output");
        }
    }

   private:
    jpdfium_io::BufferedFdWriter writer_;
};
#endif  // !defined(_WIN32)

#if !defined(_WIN32)
// QPDF InputSource backed by the shared PreadBlockCache. Four aligned 64 KiB
// slots absorb QPDF's small reads with no lseek()/fread() calls; tell/seek/
// rewind/unreadCh are pure memory operations and reads larger than one slot go
// straight through pread(). The cache owns the descriptor.
class PreadInputSource final : public InputSource {
   public:
    PreadInputSource(const char* path, jpdfium_io::ScopedFd& fd, qpdf_offset_t file_size)
        : name_(path),
          cache_(fd.release(), static_cast<uint64_t>(file_size < 0 ? 0 : file_size)),
          file_size_(file_size) {}
    PreadInputSource(const PreadInputSource&) = delete;
    PreadInputSource& operator=(const PreadInputSource&) = delete;

    std::string const& getName() const override {
        return name_;
    }

    qpdf_offset_t tell() override {
        return pos_;
    }

    void seek(qpdf_offset_t offset, int whence) override {
        qpdf_offset_t target = 0;
        switch (whence) {
            case SEEK_SET:
                target = offset;
                break;
            case SEEK_CUR:
                target = pos_ + offset;
                break;
            case SEEK_END:
                target = file_size_ + offset;
                break;
            default:
                throw std::runtime_error(name_ + ": invalid argument to PreadInputSource::seek");
        }
        if (target < 0) {
            throw std::runtime_error(name_ + ": seek before beginning of file");
        }
        pos_ = target;
    }

    void rewind() override {
        pos_ = 0;
    }

    void unreadCh(char ch) override {
        (void)ch;
        if (pos_ > 0) --pos_;
    }

    static const unsigned char* FindFirstEol(const unsigned char* begin, size_t len) noexcept {
        for (size_t i = 0; i < len; ++i) {
            const unsigned char c = begin[i];
            if (c == '\r' || c == '\n') return begin + i;
        }
        return nullptr;
    }

    qpdf_offset_t findAndSkipNextEOL() override {
        if (pos_ >= file_size_) {
            last_offset = file_size_;
            pos_ = file_size_;
            return file_size_;
        }
        last_offset = pos_;
        if (const unsigned char* whole = cache_.ensureWholeLoaded()) {
            const uint64_t start = static_cast<uint64_t>(pos_);
            const uint64_t size = cache_.fileSize();
            if (start >= size) {
                pos_ = file_size_;
                return file_size_;
            }
            const unsigned char* begin = whole + static_cast<size_t>(start);
            const size_t available = static_cast<size_t>(size - start);
            const unsigned char* hit = FindFirstEol(begin, available);
            if (hit) {
                const qpdf_offset_t result = pos_ + static_cast<qpdf_offset_t>(hit - begin);
                pos_ = result + 1;
                while (pos_ < file_size_) {
                    const unsigned char ch = whole[static_cast<size_t>(pos_)];
                    if (ch != '\r' && ch != '\n') break;
                    ++pos_;
                }
                return result;
            }
            pos_ = file_size_;
            return file_size_;
        }
        qpdf_offset_t cursor = pos_;
        while (cursor < file_size_) {
            jpdfium_io::PreadBlockCache::BlockSpan span;
            int err = 0;
            if (!cache_.acquireBlock(static_cast<uint64_t>(cursor), span, err)) {
                throw std::runtime_error(name_ + ": file truncated while scanning for end of line");
            }
            const size_t offset_in_block =
                static_cast<size_t>(static_cast<uint64_t>(cursor) - span.start);
            if (offset_in_block >= span.len) {
                throw std::runtime_error(name_ + ": file truncated while scanning for end of line");
            }
            const unsigned char* begin = span.data + offset_in_block;
            const size_t available = span.len - offset_in_block;
            const unsigned char* hit = FindFirstEol(begin, available);
            if (hit) {
                const qpdf_offset_t result = cursor + static_cast<qpdf_offset_t>(hit - begin);
                pos_ = result + 1;
                while (pos_ < file_size_) {
                    const unsigned char ch = ByteAt(pos_);
                    if (ch != '\r' && ch != '\n') break;
                    ++pos_;
                }
                return result;
            }
            cursor += static_cast<qpdf_offset_t>(available);
        }
        pos_ = file_size_;
        return file_size_;
    }

    size_t read(char* buffer, size_t length) override {
        last_offset = pos_;
        if (length == 0 || pos_ >= file_size_) return 0;
        size_t bytesRead = 0;
        int err = 0;
        if (!cache_.readPartial(static_cast<uint64_t>(pos_), buffer, length, bytesRead, err)) {
            if (err != 0) {
                throw std::runtime_error(name_ + ": pread failed: " + std::strerror(err));
            }
            throw std::runtime_error(name_ + ": file truncated while reading");
        }
        pos_ += static_cast<qpdf_offset_t>(bytesRead);
        return bytesRead;
    }

   private:
    unsigned char ByteAt(qpdf_offset_t offset) {
        jpdfium_io::PreadBlockCache::BlockSpan span;
        int err = 0;
        if (!cache_.acquireBlock(static_cast<uint64_t>(offset), span, err)) {
            throw std::runtime_error(name_ + ": file truncated while scanning for end of line");
        }
        const size_t offset_in_block =
            static_cast<size_t>(static_cast<uint64_t>(offset) - span.start);
        if (offset_in_block >= span.len) {
            throw std::runtime_error(name_ + ": file truncated while scanning for end of line");
        }
        return span.data[offset_in_block];
    }

    std::string name_;
    jpdfium_io::PreadBlockCache cache_;
    qpdf_offset_t file_size_ = 0;
    qpdf_offset_t pos_ = 0;
};
#endif  // !defined(_WIN32)

// Read a PDF from disk through PreadInputSource instead of stdio/FileInputSource.
// On Windows keep QPDF's UTF-8 path handling.
inline void ProcessFileBuffered(QPDF& qpdf, const char* path, const char* password = nullptr) {
#if defined(_WIN32)
    qpdf.processFile(path, password);
#else
    int fd = -1;
    uint64_t size = 0;
    bool nonRegular = false;
    if (!jpdfium_io::PreadBlockCache::OpenRegularFile(path, fd, size, &nonRegular)) {
        if (nonRegular) {
            throw std::runtime_error(std::string(path) + ": cannot read non-regular file");
        }
        // Let QPDF raise its usual error for the unreadable path.
        qpdf.processFile(path, password);
        return;
    }
    jpdfium_io::ScopedFd ownedFd(fd);
    auto source =
        std::make_shared<PreadInputSource>(path, ownedFd, static_cast<qpdf_offset_t>(size));
    qpdf.processInputSource(std::move(source), password);
#endif
}

// Shared QPDF FILE* write path (Windows, and FILE* callers). The FILE* remains
// owned by the caller; both linearized and non-linearized writes run through
// the buffered pipeline, and the final flush is checked here.
template <typename ConfigureFn>
inline void WriteQpdfToOpenFile(QPDF& qpdf, FILE* out, const char* label, int32_t compressionLevel,
                                bool linearized, ConfigureFn&& configure) {
    (void)linearized;
    const char* name = (label && *label) ? label : "jpdfium-out";
    QPDFWriter writer{qpdf};
    BufferedFileWriter buffered{name, out};
    buffered.attach(writer);
    configure(writer);
    jpdfium_qpdf_internal::WriterLock lock{compressionLevel};
    writer.write();
    buffered.finish();
    if (std::fflush(out) != 0 || std::ferror(out) != 0) {
        throw std::runtime_error(std::string(name) + ": failed writing output");
    }
}

#if !defined(_WIN32)
// Direct fd QPDF write path. Both linearized and non-linearized output run
// through the unbuffered-fd pipeline so QPDF's token-sized writes coalesce into
// the thread-local 256 KiB Buffer without stdio locking or double buffering.
template <typename ConfigureFn>
inline void WriteQpdfToFd(QPDF& qpdf, int fd, const char* label, int32_t compressionLevel,
                          bool linearized, ConfigureFn&& configure) {
    (void)linearized;
    const char* name = (label && *label) ? label : "jpdfium-out";
    QPDFWriter writer{qpdf};
    Pl_BufferedFd pipe{name, fd};
    writer.setOutputPipeline(&pipe);
    configure(writer);
    jpdfium_qpdf_internal::WriterLock lock{compressionLevel};
    writer.write();
    pipe.finish();
}
#endif

// Stage |outPath| atomically (with the direct private-staging fast path) and
// write the QPDF document into it. Returns false and fills *errorOut on failure.
template <typename ConfigureFn>
inline bool WriteQpdfToPath(QPDF& qpdf, const char* outPath, int32_t compressionLevel,
                            bool linearized, ConfigureFn&& configure,
                            std::string* errorOut = nullptr, bool ownerOnlyNewFile = false) {
    std::string error;
    bool ok = false;
    try {
#if !defined(_WIN32)
        ok = jpdfium_staging::WriteAndPublishFd(
            outPath,
            [&](int fd, const char* stagedPath) {
                WriteQpdfToFd(qpdf, fd, stagedPath, compressionLevel, linearized,
                              std::forward<ConfigureFn>(configure));
            },
            &error, ownerOnlyNewFile);
#else
        ok = jpdfium_staging::WriteAndPublish(
            outPath,
            [&](jpdfium_staging::StagedFile& staged) {
                WriteQpdfToOpenFile(qpdf, staged.file, staged.path.c_str(), compressionLevel,
                                    linearized, std::forward<ConfigureFn>(configure));
            },
            &error, ownerOnlyNewFile);
#endif
    } catch (const std::exception& e) {
        error = e.what();
        ok = false;
    } catch (...) {
        error = "unknown error";
        ok = false;
    }
    if (!ok && errorOut) *errorOut = error;
    return ok;
}

// Copy a QPDF Buffer into a malloc'd array owned by the caller (freed with free).
inline bool CopyBufferToMalloc(const std::shared_ptr<Buffer>& buf, uint8_t** output,
                               int64_t* outputLen) {
    if (output) *output = nullptr;
    if (outputLen) *outputLen = 0;
    if (!output || !outputLen || !buf) return false;
    const size_t size = buf->getSize();
    uint8_t* copy = static_cast<uint8_t*>(std::malloc(size ? size : 1));
    if (!copy) return false;
    if (size) std::memcpy(copy, buf->getBuffer(), size);
    *output = copy;
    *outputLen = static_cast<int64_t>(size);
    return true;
}

}  // namespace jpdfium_qpdf_io

#endif  // JPDFIUM_HAS_QPDF

#endif  // JPDFIUM_STAGING_H
