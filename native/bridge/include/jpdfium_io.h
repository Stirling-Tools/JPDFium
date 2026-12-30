#pragma once

// Shared POSIX/Win32 I/O primitives used by both the PDFium and QPDF bridge
// layers. This header must stay free of PDFium and QPDF dependencies so the
// staging tests and both backends can include it uniformly.

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>

#if defined(_WIN32)
#include <io.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace jpdfium_io {

#if !defined(_WIN32)

// RAII owner for a POSIX file descriptor.
class ScopedFd {
   public:
    explicit ScopedFd(int fd = -1) noexcept : fd_(fd) {}
    ~ScopedFd() {
        if (fd_ >= 0) ::close(fd_);
    }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;

    int get() const noexcept {
        return fd_;
    }

    int release() noexcept {
        const int fd = fd_;
        fd_ = -1;
        return fd;
    }

   private:
    int fd_ = -1;
};

// Direct pread() block cache shared by PDFium's FPDF_FILEACCESS callback and
// QPDF's InputSource adapter. Four aligned 64 KiB LRU slots absorb small reads
// without lseek/fread; reads larger than one slot bypass the cache. Slots are
// allocated lazily and sized to min(fileSize, 64 KiB), so opening a tiny file
// never reserves a full slot and a large multi-file merge stays small.
class PreadBlockCache {
   public:
    static constexpr size_t kBlockSize = 64 * 1024;
    static constexpr size_t kSlotCount = 4;
    static constexpr uint64_t kNoBlock = ~uint64_t{0};

    struct BlockSpan {
        const unsigned char* data = nullptr;
        size_t len = 0;
        uint64_t start = 0;
    };

    // Opens |path| read-only and non-blocking so a readerless FIFO cannot hang
    // either backend. Succeeds only for regular files. When |nonRegularOut| is
    // provided, it is set to true if |path| opened cleanly but was not a
    // regular file (e.g. a FIFO, directory, or device).
    static bool OpenRegularFile(const char* path, int& fdOut, uint64_t& sizeOut,
                                bool* nonRegularOut = nullptr) noexcept {
        fdOut = -1;
        sizeOut = 0;
        if (nonRegularOut) *nonRegularOut = false;
        if (!path) return false;
        int flags = O_RDONLY | O_NONBLOCK;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
        const int fd = ::open(path, flags);
        if (fd < 0) return false;
        struct stat st;
        std::memset(&st, 0, sizeof(st));
        if (::fstat(fd, &st) != 0) {
            ::close(fd);
            return false;
        }
        if (!S_ISREG(st.st_mode)) {
            if (nonRegularOut) *nonRegularOut = true;
            ::close(fd);
            return false;
        }
        if (st.st_size < 0) {
            ::close(fd);
            return false;
        }
        fdOut = fd;
        sizeOut = static_cast<uint64_t>(st.st_size);
        return true;
    }

    PreadBlockCache(int fd, uint64_t fileSize) noexcept : fd_(fd), fileSize_(fileSize) {}
    ~PreadBlockCache() {
        if (fd_ >= 0) ::close(fd_);
    }
    PreadBlockCache(const PreadBlockCache&) = delete;
    PreadBlockCache& operator=(const PreadBlockCache&) = delete;

    // PDFium FPDF_FILEACCESS::m_GetBlock semantics: all bytes or failure.
    bool readExact(uint64_t pos, void* dst, size_t len) noexcept {
        if (len == 0) return true;
        if (!dst) return false;
        if (pos >= fileSize_ || static_cast<uint64_t>(len) > fileSize_ - pos) return false;
        auto* out = static_cast<unsigned char*>(dst);
        if (len > kBlockSize) return readExactRaw(pos, out, len);
        size_t copied = 0;
        while (copied < len) {
            const uint64_t cur = pos + copied;
            const uint64_t aligned = cur & ~(static_cast<uint64_t>(kBlockSize) - 1);
            const size_t offset = static_cast<size_t>(cur - aligned);
            int err = 0;
            const Slot* slot = acquireSlot(aligned, err);
            if (!slot) return false;
            const size_t chunk = std::min(kBlockSize - offset, len - copied);
            if (slot->validBytes < offset + chunk) return false;
            std::memcpy(out + copied, slot->data.get() + offset, chunk);
            copied += chunk;
        }
        return true;
    }

    // QPDF InputSource::read semantics: clamps to EOF, returns false only on a
    // read error or unexpected truncation (errOut is errno or 0).
    bool readPartial(uint64_t pos, void* dst, size_t len, size_t& bytesRead, int& errOut) noexcept {
        bytesRead = 0;
        errOut = 0;
        if (len == 0 || pos >= fileSize_) return true;
        if (!dst) {
            errOut = EINVAL;
            return false;
        }
        const uint64_t remaining = fileSize_ - pos;
        const size_t want =
            remaining < static_cast<uint64_t>(len) ? static_cast<size_t>(remaining) : len;
        auto* out = static_cast<unsigned char*>(dst);
        if (want > kBlockSize) {
            size_t done = 0;
            while (done < want) {
                const ssize_t got = ::pread(fd_, out + done, want - done,
                                            static_cast<off_t>(pos + static_cast<uint64_t>(done)));
                if (got > 0) {
                    done += static_cast<size_t>(got);
                } else if (got < 0 && errno == EINTR) {
                    continue;
                } else if (got < 0) {
                    errOut = errno;
                    bytesRead = done;
                    return false;
                } else {
                    break;
                }
            }
            bytesRead = done;
            return true;
        }
        size_t done = 0;
        while (done < want) {
            const uint64_t cur = pos + static_cast<uint64_t>(done);
            const uint64_t aligned = cur & ~(static_cast<uint64_t>(kBlockSize) - 1);
            const size_t offset = static_cast<size_t>(cur - aligned);
            const Slot* slot = acquireSlot(aligned, errOut);
            if (!slot) {
                bytesRead = done;
                return false;
            }
            if (offset >= slot->validBytes) {
                errOut = 0;
                bytesRead = done;
                return false;
            }
            const size_t chunk = std::min(want - done, slot->validBytes - offset);
            std::memcpy(out + done, slot->data.get() + offset, chunk);
            done += chunk;
        }
        bytesRead = done;
        return true;
    }

    // Zero-copy block view for scanners: guarantees the aligned block spanning
    // |pos| is cached and returns its populated bytes.
    bool acquireBlock(uint64_t pos, BlockSpan& out, int& errOut) noexcept {
        errOut = 0;
        out = BlockSpan{};
        if (pos >= fileSize_) return false;
        const uint64_t aligned = pos & ~(static_cast<uint64_t>(kBlockSize) - 1);
        const Slot* slot = acquireSlot(aligned, errOut);
        if (!slot) return false;
        out.data = slot->data.get();
        out.len = slot->validBytes;
        out.start = slot->blockPos;
        return true;
    }

    uint64_t fileSize() const noexcept {
        return fileSize_;
    }

    size_t allocatedSlotBytes() const noexcept {
        const size_t allocSize = allocationSize();
        size_t total = 0;
        for (const Slot& slot : slots_) {
            if (slot.data) total += allocSize;
        }
        return total;
    }

   private:
    struct Slot {
        uint64_t blockPos = kNoBlock;
        uint64_t lastUse = 0;
        size_t validBytes = 0;
        std::unique_ptr<unsigned char[]> data{};
    };

    size_t allocationSize() const noexcept {
        return fileSize_ < kBlockSize ? static_cast<size_t>(fileSize_) : kBlockSize;
    }

    bool readExactRaw(uint64_t pos, unsigned char* out, size_t len) noexcept {
        size_t done = 0;
        while (done < len) {
            const ssize_t got = ::pread(fd_, out + done, len - done,
                                        static_cast<off_t>(pos + static_cast<uint64_t>(done)));
            if (got > 0) {
                done += static_cast<size_t>(got);
            } else if (got < 0 && errno == EINTR) {
                continue;
            } else {
                return false;
            }
        }
        return true;
    }

    Slot* acquireSlot(uint64_t aligned, int& errOut) noexcept {
        Slot* victim = nullptr;
        for (Slot& slot : slots_) {
            if (slot.blockPos == aligned && slot.data) {
                slot.lastUse = ++tick_;
                return &slot;
            }
            if (victim == nullptr || (slot.blockPos == kNoBlock && victim->blockPos != kNoBlock) ||
                (victim->blockPos != kNoBlock && slot.lastUse < victim->lastUse)) {
                victim = &slot;
            }
        }
        if (!victim) return nullptr;
        victim->blockPos = kNoBlock;
        victim->validBytes = 0;
        const size_t allocSize = allocationSize();
        if (allocSize == 0) return nullptr;
        if (!victim->data) {
            unsigned char* raw = new (std::nothrow) unsigned char[allocSize];
            if (!raw) return nullptr;
            victim->data.reset(raw);
        }
        const uint64_t remaining = fileSize_ - aligned;
        const size_t want = remaining < kBlockSize ? static_cast<size_t>(remaining) : kBlockSize;
        size_t done = 0;
        while (done < want) {
            const ssize_t got = ::pread(fd_, victim->data.get() + done, want - done,
                                        static_cast<off_t>(aligned + static_cast<uint64_t>(done)));
            if (got > 0) {
                done += static_cast<size_t>(got);
            } else if (got < 0 && errno == EINTR) {
                continue;
            } else if (got < 0) {
                errOut = errno;
                return nullptr;
            } else {
                // Unexpected truncation: no errno, caller treats as failure.
                errOut = 0;
                return nullptr;
            }
        }
        victim->blockPos = aligned;
        victim->validBytes = done;
        victim->lastUse = ++tick_;
        return victim;
    }

    int fd_ = -1;
    uint64_t fileSize_ = 0;
    std::array<Slot, kSlotCount> slots_{};
    uint64_t tick_ = 0;
};

#else  // defined(_WIN32)

// Windows build keeps the regular-file fallback paths; this stub only satisfies
// the shared type signature.
class PreadBlockCache {
   public:
    static constexpr size_t kBlockSize = 64 * 1024;
    static constexpr size_t kSlotCount = 4;
    static constexpr uint64_t kNoBlock = ~uint64_t{0};

    struct BlockSpan {
        const unsigned char* data = nullptr;
        size_t len = 0;
        uint64_t start = 0;
    };

    static bool OpenRegularFile(const char*, int& fdOut, uint64_t& sizeOut,
                                bool* nonRegularOut = nullptr) noexcept {
        fdOut = -1;
        sizeOut = 0;
        if (nonRegularOut) *nonRegularOut = false;
        return false;
    }
    PreadBlockCache(int fd, uint64_t fileSize) noexcept {
        (void)fd;
        (void)fileSize;
    }
    ~PreadBlockCache() = default;
    PreadBlockCache(const PreadBlockCache&) = delete;
    PreadBlockCache& operator=(const PreadBlockCache&) = delete;

    bool readExact(uint64_t, void*, size_t) noexcept {
        return false;
    }
    bool readPartial(uint64_t, void*, size_t, size_t& bytesRead, int& errOut) noexcept {
        bytesRead = 0;
        errOut = 0;
        return false;
    }
    bool acquireBlock(uint64_t, BlockSpan& out, int& errOut) noexcept {
        out = BlockSpan{};
        errOut = 0;
        return false;
    }
    uint64_t fileSize() const noexcept {
        return 0;
    }
    size_t allocatedSlotBytes() const noexcept {
        return 0;
    }
};

#endif  // !defined(_WIN32)

}  // namespace jpdfium_io
