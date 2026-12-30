#pragma once

// Shared POSIX/Win32 I/O primitives used by both the PDFium and QPDF bridge
// layers. This header must stay free of PDFium and QPDF dependencies so the
// staging tests and both backends can include it uniformly.

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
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

// Direct pread() cache shared by PDFium's FPDF_FILEACCESS callback and QPDF's
// InputSource adapter. Adaptive two-tier design:
//   Tier 1: lazy whole-file slurp on first read for files <= 2 MiB while the
//           process-wide live slurp budget (64 MiB) allows it; the fd is closed
//           immediately and every read becomes one contiguous memcpy.
//   Tier 2: lazy 8-set x 4-way set-associative cache of aligned 64 KiB slots
//           (32 slots = 2 MiB max) for larger files or when the budget is full.
//           Open-only reads touch only 3-5 blocks (0.02x-0.05x read amp); once
//           a full-document operation incurs >= 8 Tier-2 misses on a file
//           <= 16 MiB (within the 64 MiB global budget), the cache promotes
//           once to a contiguous whole-file buffer, frees its Tier-2 slots, and
//           closes the fd so save/optimize/linearize avoid 2x-16x thrashing.
class PreadBlockCache {
   public:
    static constexpr size_t kBlockSize = size_t{64} * 1024;
    static constexpr size_t kSetCount = 8;
    static constexpr size_t kWayCount = 4;
    static constexpr size_t kSlotCount = kSetCount * kWayCount;
    static constexpr size_t kWholeFileThreshold = size_t{2} * 1024 * 1024;
    static constexpr size_t kPromoteMaxBytes = size_t{16} * 1024 * 1024;
    static constexpr size_t kPromoteMissThreshold = 8;
    static constexpr size_t kMaxGlobalSlurpBytes = size_t{64} * 1024 * 1024;
    static constexpr uint64_t kNoBlock = ~uint64_t{0};

    // Function-local static so the budget is shared across translation units
    // and the header stays ODR-safe.
    static std::atomic<size_t>& globalSlurpBytes() noexcept {
        static std::atomic<size_t> bytes{0};
        return bytes;
    }

    static bool tryReserveSlurp(size_t n) noexcept {
        std::atomic<size_t>& current = globalSlurpBytes();
        size_t observed = current.load(std::memory_order_relaxed);
        while (true) {
            if (observed > kMaxGlobalSlurpBytes || n > kMaxGlobalSlurpBytes - observed) {
                return false;
            }
            if (current.compare_exchange_weak(observed, observed + n, std::memory_order_acq_rel,
                                              std::memory_order_relaxed)) {
                return true;
            }
        }
    }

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
        if (wholeCap_ > 0) {
            if (wholeCap_ == kWholeFileThreshold && whole_) {
                releaseSlurpBuffer(std::move(whole_));
            }
            globalSlurpBytes().fetch_sub(wholeCap_, std::memory_order_relaxed);
        }
    }
    PreadBlockCache(const PreadBlockCache&) = delete;
    PreadBlockCache& operator=(const PreadBlockCache&) = delete;

    // Contiguous whole-file view once Tier 1 has loaded; null before the first
    // read or when this cache is using Tier 2.
    const unsigned char* wholeData() const noexcept {
        return whole_.get();
    }

    // Attempts the one-shot Tier 1 slurp on first call, then returns the
    // contiguous buffer when available.
    const unsigned char* ensureWholeLoaded() noexcept {
        if (whole_) return whole_.get();
        if (slurpAttempted_) return nullptr;
        return loadWholeFile() ? whole_.get() : nullptr;
    }

    // PDFium FPDF_FILEACCESS::m_GetBlock semantics: all bytes or failure.
    bool readExact(uint64_t pos, void* dst, size_t len) noexcept {
        if (len == 0) return true;
        if (!dst) return false;
        if (pos >= fileSize_ || static_cast<uint64_t>(len) > fileSize_ - pos) return false;
        if (const unsigned char* whole = ensureWholeLoaded()) {
            std::memcpy(dst, whole + static_cast<size_t>(pos), len);
            return true;
        }
        auto* out = static_cast<unsigned char*>(dst);
        if (len > kBlockSize) return readExactRaw(pos, out, len);
        size_t copied = 0;
        while (copied < len) {
            const uint64_t cur = pos + copied;
            const uint64_t aligned = cur & ~(static_cast<uint64_t>(kBlockSize) - 1);
            const size_t offset = static_cast<size_t>(cur - aligned);
            int err = 0;
            const Slot* slot = acquireSlot(aligned, err);
            if (!slot) {
                if (whole_) {
                    std::memcpy(out + copied, whole_.get() + static_cast<size_t>(cur),
                                len - copied);
                    return true;
                }
                return false;
            }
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
        if (const unsigned char* whole = ensureWholeLoaded()) {
            std::memcpy(dst, whole + static_cast<size_t>(pos), want);
            bytesRead = want;
            return true;
        }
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
                    // Unexpected truncation before |want| bytes arrived.
                    errOut = 0;
                    bytesRead = done;
                    return false;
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
                if (whole_) {
                    const size_t rem = want - done;
                    std::memcpy(out + done, whole_.get() + static_cast<size_t>(cur), rem);
                    done += rem;
                    break;
                }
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
    // |pos| is cached and returns its populated bytes. With Tier 1 loaded this
    // is the entire file as one contiguous span.
    bool acquireBlock(uint64_t pos, BlockSpan& out, int& errOut) noexcept {
        errOut = 0;
        out = BlockSpan{};
        if (pos >= fileSize_) return false;
        if (const unsigned char* whole = ensureWholeLoaded()) {
            out.data = whole;
            out.len = static_cast<size_t>(wholeSize_);
            out.start = 0;
            return true;
        }
        const uint64_t aligned = pos & ~(static_cast<uint64_t>(kBlockSize) - 1);
        const Slot* slot = acquireSlot(aligned, errOut);
        if (!slot) {
            if (whole_) {
                out.data = whole_.get();
                out.len = wholeSize_;
                out.start = 0;
                return true;
            }
            return false;
        }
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
        size_t total = wholeCap_;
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

    // Tiny warm pool of 2 reusable 2 MiB buffers (4 MiB max) so medium PDFs
    // (64 KiB .. 2 MiB) avoid per-open mmap() + minor page faults + munmap()
    // TLB shootdowns across threads. Small files (<= 64 KiB) keep exact-sized
    // small-object allocations so multi-file merges stay compact.
    struct SlurpPool {
        std::mutex mu;
        std::array<std::unique_ptr<unsigned char[]>, 2> freeList{};
        size_t count = 0;
    };

    static SlurpPool& slurpPool() noexcept {
        static SlurpPool pool;
        return pool;
    }

    static std::unique_ptr<unsigned char[]> acquireSlurpBuffer(size_t size,
                                                               size_t& capOut) noexcept {
        if (size > kBlockSize && size <= kWholeFileThreshold) {
            SlurpPool& pool = slurpPool();
            {
                std::lock_guard<std::mutex> lock(pool.mu);
                if (pool.count > 0) {
                    capOut = kWholeFileThreshold;
                    return std::move(pool.freeList[--pool.count]);
                }
            }
            std::unique_ptr<unsigned char[]> buf(
                new (std::nothrow) unsigned char[kWholeFileThreshold]);
            if (buf) {
                capOut = kWholeFileThreshold;
                return buf;
            }
        }
        capOut = size;
        return std::unique_ptr<unsigned char[]>(new (std::nothrow) unsigned char[size]);
    }

    static void releaseSlurpBuffer(std::unique_ptr<unsigned char[]> buf) noexcept {
        if (!buf) return;
        SlurpPool& pool = slurpPool();
        std::lock_guard<std::mutex> lock(pool.mu);
        if (pool.count < pool.freeList.size()) {
            pool.freeList[pool.count++] = std::move(buf);
        }
    }

    bool loadWholeFile() noexcept {
        slurpAttempted_ = true;
        if (fileSize_ == 0 || fileSize_ > kWholeFileThreshold) return false;
        const size_t size = static_cast<size_t>(fileSize_);
        const size_t reserveBytes =
            (size > kBlockSize && size <= kWholeFileThreshold) ? kWholeFileThreshold : size;
        if (!tryReserveSlurp(reserveBytes)) return false;
        size_t cap = 0;
        std::unique_ptr<unsigned char[]> buf = acquireSlurpBuffer(size, cap);
        if (!buf) {
            globalSlurpBytes().fetch_sub(reserveBytes, std::memory_order_relaxed);
            return false;
        }
        if (cap < reserveBytes) {
            globalSlurpBytes().fetch_sub(reserveBytes - cap, std::memory_order_relaxed);
        }
        if (!readExactRaw(0, buf.get(), size)) {
            if (cap == kWholeFileThreshold) releaseSlurpBuffer(std::move(buf));
            globalSlurpBytes().fetch_sub(cap, std::memory_order_relaxed);
            return false;
        }
        whole_ = std::move(buf);
        wholeSize_ = size;
        wholeCap_ = cap;
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        return true;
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

    // Promotes a Tier-2 cache (2 MiB < fileSize <= 16 MiB) to a contiguous
    // buffer after kPromoteMissThreshold misses, releasing its Tier-2 slots and
    // closing the descriptor so full-document save/optimize/linearize passes do
    // not thrash the set-associative cache.
    bool promoteToWholeFile() noexcept {
        promoteAttempted_ = true;
        if (fd_ < 0 || fileSize_ <= kWholeFileThreshold || fileSize_ > kPromoteMaxBytes) {
            return false;
        }
        const size_t size = static_cast<size_t>(fileSize_);
        if (!tryReserveSlurp(size)) return false;
        std::unique_ptr<unsigned char[]> buf(new (std::nothrow) unsigned char[size]);
        if (!buf) {
            globalSlurpBytes().fetch_sub(size, std::memory_order_relaxed);
            return false;
        }
        if (!readExactRaw(0, buf.get(), size)) {
            globalSlurpBytes().fetch_sub(size, std::memory_order_relaxed);
            return false;
        }
        for (Slot& slot : slots_) {
            slot.data.reset();
            slot.blockPos = kNoBlock;
            slot.validBytes = 0;
        }
        whole_ = std::move(buf);
        wholeSize_ = size;
        wholeCap_ = size;
        ::close(fd_);
        fd_ = -1;
        return true;
    }

    Slot* acquireSlot(uint64_t aligned, int& errOut) noexcept {
        const size_t setIdx =
            static_cast<size_t>((aligned / kBlockSize) & static_cast<uint64_t>(kSetCount - 1));
        Slot* const ways = slots_.data() + setIdx * kWayCount;
        Slot* victim = nullptr;
        for (size_t way = 0; way < kWayCount; ++way) {
            Slot& slot = ways[way];
            if (slot.blockPos == aligned && slot.data) {
                slot.lastUse = ++tick_;
                return &slot;
            }
            if (victim == nullptr || (slot.blockPos == kNoBlock && victim->blockPos != kNoBlock) ||
                (victim->blockPos != kNoBlock && slot.lastUse < victim->lastUse)) {
                victim = &slot;
            }
        }
        ++tier2Misses_;
        if (!promoteAttempted_ && tier2Misses_ >= kPromoteMissThreshold &&
            fileSize_ > kWholeFileThreshold && fileSize_ <= kPromoteMaxBytes) {
            if (promoteToWholeFile()) return nullptr;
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
    std::unique_ptr<unsigned char[]> whole_{};
    size_t wholeSize_ = 0;
    size_t wholeCap_ = 0;
    size_t tier2Misses_ = 0;
    bool slurpAttempted_ = false;
    bool promoteAttempted_ = false;
};

// Re-entrancy-safe thread-local 256 KiB write buffer used by BufferedFdWriter.
// Nested writers on the same thread fall back to a private allocation so a
// callback that re-enters the write path cannot corrupt its caller's buffer.
struct ThreadWriteBuf {
    bool inUse = false;
    std::unique_ptr<unsigned char[]> data;
};

inline ThreadWriteBuf& threadWriteBuf() noexcept {
    thread_local ThreadWriteBuf buf;
    return buf;
}

// Direct POSIX fd writer: no FILE*, no flockfile, no double buffering. Small
// writes coalesce into a thread-local 256 KiB buffer; writes of at least that
// size bypass the buffer and go straight to ::write(). The caller owns |fd|.
class BufferedFdWriter {
   public:
    static constexpr size_t kWriteBufBytes = size_t{256} * 1024;

    explicit BufferedFdWriter(int fd, uint64_t maxBytes = 0) noexcept
        : fd_(fd), maxBytes_(maxBytes) {
        if (fd_ < 0) {
            failed_ = true;
            return;
        }
        ThreadWriteBuf& tb = threadWriteBuf();
        if (!tb.inUse) {
            if (!tb.data) {
                tb.data.reset(new (std::nothrow) unsigned char[kWriteBufBytes]);
            }
            if (tb.data) {
                tb.inUse = true;
                usesTls_ = true;
                buf_ = tb.data.get();
                cap_ = kWriteBufBytes;
                return;
            }
        }
        ownedBuf_.reset(new (std::nothrow) unsigned char[kWriteBufBytes]);
        if (ownedBuf_) {
            buf_ = ownedBuf_.get();
            cap_ = kWriteBufBytes;
        }
    }
    ~BufferedFdWriter() {
        if (usesTls_) threadWriteBuf().inUse = false;
    }
    BufferedFdWriter(const BufferedFdWriter&) = delete;
    BufferedFdWriter& operator=(const BufferedFdWriter&) = delete;

    bool write(const void* data, size_t len) noexcept {
        if (failed_) return false;
        if (len == 0) return true;
        if (!data) {
            failed_ = true;
            return false;
        }
        if (maxBytes_ > 0) {
            if (bytesWritten_ >= maxBytes_ || len > maxBytes_ - bytesWritten_) {
                budgetExceeded_ = true;
                failed_ = true;
                return false;
            }
        }
        if (buf_ == nullptr || len >= cap_) {
            if (!flush()) return false;
            if (!writeAll(static_cast<const unsigned char*>(data), len)) return false;
        } else if (len > cap_ - used_) {
            if (!flush()) return false;
            std::memcpy(buf_ + used_, data, len);
            used_ += len;
        } else {
            std::memcpy(buf_ + used_, data, len);
            used_ += len;
        }
        bytesWritten_ += len;
        return true;
    }

    bool flush() noexcept {
        if (used_ == 0 || buf_ == nullptr) return true;
        const size_t count = used_;
        used_ = 0;
        return writeAll(buf_, count);
    }

    size_t bytesWritten() const noexcept {
        return bytesWritten_;
    }
    bool failed() const noexcept {
        return failed_;
    }
    bool budgetExceeded() const noexcept {
        return budgetExceeded_;
    }
    int writeErrno() const noexcept {
        return writeErrno_;
    }

   private:
    bool writeAll(const unsigned char* p, size_t n) noexcept {
        while (n > 0) {
            const ssize_t got = ::write(fd_, p, n);
            if (got > 0) {
                p += static_cast<size_t>(got);
                n -= static_cast<size_t>(got);
            } else if (got < 0 && errno == EINTR) {
                continue;
            } else {
                writeErrno_ = got < 0 ? errno : EIO;
                failed_ = true;
                return false;
            }
        }
        return true;
    }

    int fd_ = -1;
    uint64_t maxBytes_ = 0;
    unsigned char* buf_ = nullptr;
    size_t cap_ = 0;
    size_t used_ = 0;
    size_t bytesWritten_ = 0;
    int writeErrno_ = 0;
    bool failed_ = false;
    bool budgetExceeded_ = false;
    bool usesTls_ = false;
    std::unique_ptr<unsigned char[]> ownedBuf_{};
};

#else  // defined(_WIN32)

// Windows build keeps the regular-file fallback paths; this stub only satisfies
// the shared type signature.
class PreadBlockCache {
   public:
    static constexpr size_t kBlockSize = size_t{64} * 1024;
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
