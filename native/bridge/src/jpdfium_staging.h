#ifndef JPDFIUM_STAGING_H
#define JPDFIUM_STAGING_H

#include <fcntl.h>
#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>
#ifdef JPDFIUM_HAS_QPDF
#include <qpdf/InputSource.hh>
#include <qpdf/Pipeline.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFWriter.hh>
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
        const int fd = ::open(candidate.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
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
        (void)std::setvbuf(file, nullptr, _IOFBF, static_cast<size_t>(256) * 1024);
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

#ifndef _WIN32
// A new destination gets the mode a plain create in its directory would give it,
// less world write.
// That is measured on a throwaway file rather than by reading the umask, because
// reading the umask means setting it process-wide while other threads create files.
inline mode_t NewFileMode(const std::filesystem::path& dir) {
    std::random_device rd;
    for (int attempt = 0; attempt < 64; ++attempt) {
        const uint64_t token = (static_cast<uint64_t>(rd()) << 32) | rd();
        const std::filesystem::path probe = dir / (".jpdfium-mode." + std::to_string(token));
        const int fd = ::open(probe.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0664);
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

inline mode_t PublishMode(const char* destination) {
    struct stat st;
    std::memset(&st, 0, sizeof(st));
    if (::stat(destination, &st) == 0) return st.st_mode & 07777;
    const std::filesystem::path target = NativePath(destination);
    return NewFileMode(target.has_parent_path() ? target.parent_path()
                                                : std::filesystem::path("."));
}
#endif

inline bool ApplyPublishModeTo(FILE* file, const char* destination) {
#ifndef _WIN32
    return ::fchmod(::fileno(file), PublishMode(destination)) == 0;
#else
    (void)file;
    (void)destination;
    return true;
#endif
}

inline bool PublishStagedFile(StagedFile* staged, const char* destination, std::string* error) {
    FILE* file = staged->file;
    staged->file = nullptr;
    if (std::fflush(file) != 0) {
        std::fclose(file);
        *error = "cannot flush the staging file";
        return false;
    }
#if defined(_WIN32)
    struct _stat64 own;
    const bool sized = ::_fstat64(::_fileno(file), &own) == 0 && own.st_size > 0;
    std::fclose(file);
    if (!sized) {
        *error = "the staging file is empty";
        return false;
    }
    // MoveFileEx replaces an existing destination atomically; std::rename cannot.
    if (!::MoveFileExW(NativePath(staged->path).c_str(), NativePath(destination).c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        *error = "cannot publish the staging file";
        return false;
    }
    return true;
#else
    struct stat own;
    struct stat entry;
    struct stat after;
    const int fd = ::fileno(file);
    if (::fstat(fd, &own) != 0 || own.st_size == 0) {
        std::fclose(file);
        *error = "the staging file is empty";
        return false;
    }
    if (::lstat(staged->path.c_str(), &entry) != 0 || !S_ISREG(entry.st_mode) ||
        entry.st_dev != own.st_dev || entry.st_ino != own.st_ino) {
        std::fclose(file);
        *error = "the staging file was replaced before publication";
        return false;
    }
    if (std::rename(staged->path.c_str(), destination) != 0) {
        std::fclose(file);
        *error = "cannot publish the staging file";
        return false;
    }
    const bool same = ::lstat(destination, &after) == 0 && after.st_dev == own.st_dev &&
                      after.st_ino == own.st_ino;
    std::fclose(file);
    if (!same) {
        *error = "the destination was replaced during publication";
        return false;
    }
    return true;
#endif
}

template <typename Write>
bool WriteAndPublish(const char* destination, Write&& write, std::string* error) {
    StagedFile staged;
    try {
        OpenUniqueSibling(destination, &staged);
        write(staged);
        if (std::fflush(staged.file) != 0) {
            throw std::runtime_error("cannot flush the staging file");
        }
        if (!ApplyPublishModeTo(staged.file, destination)) {
            throw std::runtime_error("cannot set the permissions of the staging file");
        }
    } catch (...) {
        DiscardStaged(&staged);
        throw;
    }
    if (!PublishStagedFile(&staged, destination, error)) {
        DiscardStaged(&staged);
        return false;
    }
    return true;
}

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

// Non-linearized writer output: QPDFWriter calls finish() on the pipeline, and
// the caller retains ownership of the FILE*.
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
// QPDF InputSource backed by direct pread(). Four 64 KiB aligned cache slots
// absorb QPDF's small reads with no lseek()/fread() calls; tell/seek/rewind/
// unreadCh are pure memory operations. Reads larger than one slot go straight
// through pread().
class PreadInputSource final : public InputSource {
   public:
    static constexpr size_t kBlockSize = 64 * 1024;
    static constexpr size_t kSlotCount = 4;

    PreadInputSource(const char* path, int fd, qpdf_offset_t file_size)
        : name_(path), fd_(fd), file_size_(file_size) {}
    ~PreadInputSource() override {
        if (fd_ >= 0) (void)::close(fd_);
    }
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

    qpdf_offset_t findAndSkipNextEOL() override {
        if (pos_ >= file_size_) {
            last_offset = file_size_;
            pos_ = file_size_;
            return file_size_;
        }
        last_offset = pos_;
        qpdf_offset_t cursor = pos_;
        while (cursor < file_size_) {
            const Slot& slot = AcquireSlot(cursor);
            const size_t offset_in_block = static_cast<size_t>(cursor - slot.start);
            if (offset_in_block >= slot.len) {
                throw std::runtime_error(name_ + ": file truncated while scanning for end of line");
            }
            const unsigned char* begin = slot.data.data() + offset_in_block;
            const size_t available = slot.len - offset_in_block;
            const void* cr = std::memchr(begin, '\r', available);
            const void* lf = std::memchr(begin, '\n', available);
            const unsigned char* hit = nullptr;
            if (cr && lf) {
                hit = std::min(static_cast<const unsigned char*>(cr),
                               static_cast<const unsigned char*>(lf));
            } else if (cr) {
                hit = static_cast<const unsigned char*>(cr);
            } else if (lf) {
                hit = static_cast<const unsigned char*>(lf);
            }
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
        const uint64_t remaining = static_cast<uint64_t>(file_size_ - pos_);
        const size_t want =
            remaining < static_cast<uint64_t>(length) ? static_cast<size_t>(remaining) : length;
        if (want == 0) return 0;
        size_t done = 0;
        if (want > kBlockSize) {
            done = PreadLoop(buffer, want, pos_);
            pos_ += static_cast<qpdf_offset_t>(done);
        } else {
            while (done < want) {
                const qpdf_offset_t at = pos_;
                const Slot& slot = AcquireSlot(at);
                const size_t offset_in_block = static_cast<size_t>(at - slot.start);
                if (offset_in_block >= slot.len) {
                    throw std::runtime_error(name_ + ": file truncated while reading");
                }
                const size_t chunk = std::min(want - done, slot.len - offset_in_block);
                std::memcpy(buffer + done, slot.data.data() + offset_in_block, chunk);
                done += chunk;
                pos_ += static_cast<qpdf_offset_t>(chunk);
            }
        }
        return done;
    }

   private:
    struct Slot {
        qpdf_offset_t start = -1;
        size_t len = 0;
        uint64_t last_use = 0;
        std::array<unsigned char, kBlockSize> data{};
    };

    size_t PreadLoop(char* out, size_t length, qpdf_offset_t offset) const {
        size_t total = 0;
        while (total < length) {
            const ssize_t got =
                ::pread(fd_, out + total, length - total,
                        static_cast<off_t>(offset + static_cast<qpdf_offset_t>(total)));
            if (got < 0) {
                if (errno == EINTR) continue;
                throw std::runtime_error(name_ + ": pread failed: " + std::strerror(errno));
            }
            if (got == 0) break;
            total += static_cast<size_t>(got);
        }
        return total;
    }

    Slot& AcquireSlot(qpdf_offset_t offset) {
        const qpdf_offset_t start = (offset / static_cast<qpdf_offset_t>(kBlockSize)) *
                                    static_cast<qpdf_offset_t>(kBlockSize);
        Slot* victim = nullptr;
        for (Slot& slot : slots_) {
            if (slot.start == start) {
                slot.last_use = ++tick_;
                return slot;
            }
            if (victim == nullptr || (slot.start < 0 && victim->start >= 0) ||
                (victim->start >= 0 && slot.last_use < victim->last_use)) {
                victim = &slot;
            }
        }
        victim->start = start;
        victim->len = 0;
        victim->last_use = ++tick_;
        const qpdf_offset_t remaining = file_size_ - start;
        const size_t to_read = static_cast<size_t>(
            std::min<qpdf_offset_t>(remaining, static_cast<qpdf_offset_t>(kBlockSize)));
        victim->len = PreadLoop(reinterpret_cast<char*>(victim->data.data()), to_read, start);
        return *victim;
    }

    unsigned char ByteAt(qpdf_offset_t offset) {
        const Slot& slot = AcquireSlot(offset);
        const size_t offset_in_block = static_cast<size_t>(offset - slot.start);
        if (offset_in_block >= slot.len) {
            throw std::runtime_error(name_ + ": file truncated while scanning for end of line");
        }
        return slot.data[offset_in_block];
    }

    std::string name_;
    int fd_ = -1;
    qpdf_offset_t file_size_ = 0;
    qpdf_offset_t pos_ = 0;
    std::array<Slot, kSlotCount> slots_{};
    uint64_t tick_ = 0;
};
#endif  // !defined(_WIN32)

// Read a PDF from disk through PreadInputSource instead of stdio/FileInputSource.
// On Windows keep QPDF's UTF-8 path handling.
inline void ProcessFileBuffered(QPDF& qpdf, const char* path, const char* password = nullptr) {
#if defined(_WIN32)
    qpdf.processFile(path, password);
#else
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    std::memset(&st, 0, sizeof(st));
    if (fd < 0 || ::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        if (fd >= 0) (void)::close(fd);
        // Let QPDF raise its usual error for the unreadable path.
        qpdf.processFile(path, password);
        return;
    }
    auto source =
        std::make_shared<PreadInputSource>(path, fd, static_cast<qpdf_offset_t>(st.st_size));
    qpdf.processInputSource(std::move(source), password);
#endif
}

}  // namespace jpdfium_qpdf_io

#endif  // JPDFIUM_HAS_QPDF

#endif  // JPDFIUM_STAGING_H
