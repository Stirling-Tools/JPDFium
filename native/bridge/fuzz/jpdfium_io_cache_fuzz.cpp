// libFuzzer differential harness for jpdfium_io::PreadBlockCache,
// jpdfium_io::BufferedFdWriter, and jpdfium_staging::WriteAndPublishFd.
//
// Treats the fuzz input as a bytecode program specifying:
//   - a file payload (or synthesized >2 MiB file when the Tier-2 bit is set)
//   - optional global slurp-budget saturation
//   - arbitrary readExact / readPartial / acquireBlock / direct >64 KiB reads
//   - arbitrary BufferedFdWriter chunk writes including nested re-entrant writes
// Every byte read or written is verified against an in-memory reference model
// so any cache corruption, off-by-one, or budget leak aborts immediately.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "jpdfium_io.h"
#include "jpdfium_staging.h"

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

#if !defined(_WIN32)
class ScopedTempFile {
   public:
    ScopedTempFile() = default;
    ~ScopedTempFile() {
        if (!path_.empty()) ::unlink(path_.c_str());
    }
    ScopedTempFile(const ScopedTempFile&) = delete;
    ScopedTempFile& operator=(const ScopedTempFile&) = delete;

    bool createAndWrite(const uint8_t* data, size_t len) {
        std::string tmpl = "/tmp/jpdfium-io-fuzz-XXXXXX";
        int fd = ::mkstemp(tmpl.data());
        if (fd < 0) return false;
        path_ = tmpl;
        size_t done = 0;
        while (done < len) {
            ssize_t w = ::write(fd, data + done, len - done);
            if (w > 0) {
                done += static_cast<size_t>(w);
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else {
                ::close(fd);
                return false;
            }
        }
        ::close(fd);
        return true;
    }

    bool createEmptyPath() {
        std::string tmpl = "/tmp/jpdfium-io-out-XXXXXX";
        int fd = ::mkstemp(tmpl.data());
        if (fd < 0) return false;
        ::close(fd);
        path_ = tmpl;
        return true;
    }

    const std::string& path() const noexcept {
        return path_;
    }

   private:
    std::string path_;
};

void failInvariant(const char* msg) {
    std::fprintf(stderr, "jpdfium_io_cache_fuzz invariant violation: %s\n", msg);
    std::abort();
}

uint32_t readU16(const uint8_t* p, size_t avail, size_t& cursor) {
    if (cursor + 2 > avail) return 0;
    uint32_t v = static_cast<uint32_t>(p[cursor]) | (static_cast<uint32_t>(p[cursor + 1]) << 8);
    cursor += 2;
    return v;
}

uint32_t readU32(const uint8_t* p, size_t avail, size_t& cursor) {
    if (cursor + 4 > avail) return 0;
    uint32_t v = static_cast<uint32_t>(p[cursor]) | (static_cast<uint32_t>(p[cursor + 1]) << 8) |
                 (static_cast<uint32_t>(p[cursor + 2]) << 16) |
                 (static_cast<uint32_t>(p[cursor + 3]) << 24);
    cursor += 4;
    return v;
}

// Re-usable 2.5 MiB deterministic pattern so Tier-2 and adaptive promotion
// fuzzing runs at high exec/s without allocating 2.5 MiB on every iteration.
const std::vector<uint8_t>& largeFixtureBytes() {
    static const std::vector<uint8_t> kBuf = []() {
        constexpr size_t kSize = 5u * 512u * 1024u + 137u;  // 2.5 MiB + unaligned tail
        std::vector<uint8_t> b(kSize);
        for (size_t i = 0; i < kSize; ++i) {
            const size_t block = i >> 16;
            b[i] = static_cast<uint8_t>((i * 73u + (i >> 8) * 29u + block * 131u + 17u) & 0xffu);
        }
        return b;
    }();
    return kBuf;
}

struct LargeFixtureOwner {
    std::string path;

    LargeFixtureOwner() {
        std::string tmpl = "/tmp/jpdfium-io-fuzz-large-XXXXXX";
        int fd = ::mkstemp(tmpl.data());
        if (fd < 0) return;
        const auto& bytes = largeFixtureBytes();
        size_t done = 0;
        while (done < bytes.size()) {
            ssize_t w = ::write(fd, bytes.data() + done, bytes.size() - done);
            if (w > 0) {
                done += static_cast<size_t>(w);
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        ::close(fd);
        path = std::move(tmpl);
    }

    ~LargeFixtureOwner() {
        if (!path.empty()) ::unlink(path.c_str());
    }
};

const std::string& largeFixturePath() {
    static const LargeFixtureOwner kOwner;
    return kOwner.path;
}
#endif

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
#if defined(_WIN32)
    (void)data;
    (void)size;
    return 0;
#else
    if (size < 16 || size > 512u * 1024u) return 0;

    const uint8_t mode = data[0];
    const bool useLargeTier2 = (mode & 1u) != 0;
    const bool saturateBudget = (mode & 2u) != 0;
    const bool testWriter = (mode & 4u) != 0;
    const bool testNestedWriter = (mode & 8u) != 0;

    const size_t split = std::min(size - 4, static_cast<size_t>(16 + (data[1] * 4)));
    const uint8_t* ops = data + 4;
    const size_t opsLen = split - 4;
    const uint8_t* payload = data + split;
    const size_t payloadLen = size - split;

    // 1. Differential PreadBlockCache verification (Tier 1, Tier 2, Promotion, Budget-full).
    const size_t budgetBefore = jpdfium_io::PreadBlockCache::globalSlurpBytes().load();
    size_t reserved = 0;
    if (saturateBudget) {
        reserved = jpdfium_io::PreadBlockCache::kMaxGlobalSlurpBytes - 1024u;
        jpdfium_io::PreadBlockCache::globalSlurpBytes().fetch_add(reserved);
    }

    ScopedTempFile smallFile;
    const uint8_t* refData = nullptr;
    size_t refLen = 0;
    std::string targetPath;
    if (useLargeTier2 && !largeFixturePath().empty()) {
        refData = largeFixtureBytes().data();
        refLen = largeFixtureBytes().size();
        targetPath = largeFixturePath();
    } else if (smallFile.createAndWrite(payload, payloadLen)) {
        refData = payload;
        refLen = payloadLen;
        targetPath = smallFile.path();
    }

    if (!targetPath.empty()) {
        int fd = -1;
        uint64_t fsz = 0;
        if (!jpdfium_io::PreadBlockCache::OpenRegularFile(targetPath.c_str(), fd, fsz)) {
            failInvariant("OpenRegularFile failed on valid temp file");
        }
        if (fsz != refLen) failInvariant("OpenRegularFile size mismatch");

        {
            jpdfium_io::PreadBlockCache cache(fd, fsz);
            size_t cursor = 0;
            std::vector<uint8_t> scratch;
            for (int step = 0; step < 48 && cursor < opsLen; ++step) {
                const uint8_t op = ops[cursor++];
                const uint64_t rawPos = readU32(ops, opsLen, cursor);
                const uint32_t rawLen = readU16(ops, opsLen, cursor);
                // Bias offsets across file start, block boundaries, and past-EOF.
                const uint64_t pos = refLen == 0 ? (rawPos & 0xffu)
                                                 : (rawPos % (static_cast<uint64_t>(refLen) + 64u));
                // Include direct > 64 KiB bypass lengths when op bit 4 is set.
                size_t len = (op & 0x10u) ? (65536u + (rawLen % 90000u)) : (rawLen % 8192u);
                if (len > 160000u) len = 160000u;

                const uint8_t kind = op & 0x03u;
                if (kind == 0) {
                    scratch.assign(len, 0xA5u);
                    const bool ok = cache.readExact(pos, scratch.data(), len);
                    const bool expectOk =
                        len == 0 || (pos < refLen && static_cast<uint64_t>(len) <= refLen - pos);
                    if (ok != expectOk) failInvariant("readExact return mismatch");
                    if (ok && len > 0 && std::memcmp(scratch.data(), refData + pos, len) != 0) {
                        failInvariant("readExact byte mismatch");
                    }
                } else if (kind == 1) {
                    scratch.assign(len, 0x5Au);
                    size_t got = 0;
                    int err = 0;
                    const bool ok = cache.readPartial(pos, scratch.data(), len, got, err);
                    if (!ok || err != 0) failInvariant("readPartial unexpected error");
                    const size_t expectGot =
                        (len == 0 || pos >= refLen)
                            ? 0
                            : std::min<size_t>(len, static_cast<size_t>(refLen - pos));
                    if (got != expectGot) failInvariant("readPartial length mismatch");
                    if (got > 0 && std::memcmp(scratch.data(), refData + pos, got) != 0) {
                        failInvariant("readPartial byte mismatch");
                    }
                } else if (kind == 2) {
                    jpdfium_io::PreadBlockCache::BlockSpan span;
                    int err = 0;
                    const bool ok = cache.acquireBlock(pos, span, err);
                    const bool expectOk = pos < refLen;
                    if (ok != expectOk) failInvariant("acquireBlock return mismatch");
                    if (ok) {
                        if (err != 0 || !span.data || pos < span.start ||
                            pos >= span.start + span.len || span.start + span.len > refLen) {
                            failInvariant("acquireBlock invalid span bounds");
                        }
                        if (std::memcmp(span.data, refData + span.start, span.len) != 0) {
                            failInvariant("acquireBlock byte mismatch");
                        }
                    }
                } else {
                    const uint8_t* whole = cache.ensureWholeLoaded();
                    if (whole && refLen > 0 && std::memcmp(whole, refData, refLen) != 0) {
                        failInvariant("ensureWholeLoaded byte mismatch");
                    }
                }
            }
        }
    }

    if (reserved > 0) {
        jpdfium_io::PreadBlockCache::globalSlurpBytes().fetch_sub(reserved);
    }
    if (jpdfium_io::PreadBlockCache::globalSlurpBytes().load() != budgetBefore) {
        failInvariant("globalSlurpBytes leaked across PreadBlockCache lifetime");
    }

    // 2. Differential WriteAndPublishFd + BufferedFdWriter (including nested re-entrancy).
    if (testWriter && payloadLen > 0) {
        ScopedTempFile outFile;
        ScopedTempFile nestedFile;
        if (outFile.createEmptyPath()) {
            std::string error;
            std::vector<uint8_t> expectedNested;
            const bool ok = jpdfium_staging::WriteAndPublishFd(
                outFile.path().c_str(),
                [&](int outFd, const char*) {
                    jpdfium_io::BufferedFdWriter writer(outFd);
                    size_t off = 0;
                    size_t c = 0;
                    while (off < payloadLen) {
                        size_t chunk = (c < opsLen) ? (static_cast<size_t>(ops[c++]) * 17u + 1u)
                                                    : (payloadLen - off);
                        if (chunk > payloadLen - off) chunk = payloadLen - off;
                        if (!writer.write(payload + off, chunk)) {
                            failInvariant("BufferedFdWriter::write failed");
                        }
                        if (testNestedWriter && off == 0 && nestedFile.createEmptyPath()) {
                            std::string nestedErr;
                            expectedNested.assign(payload, payload + chunk);
                            const bool nestedOk = jpdfium_staging::WriteAndPublishFd(
                                nestedFile.path().c_str(),
                                [&](int nfd, const char*) {
                                    jpdfium_io::BufferedFdWriter inner(nfd);
                                    if (!inner.write(expectedNested.data(),
                                                     expectedNested.size()) ||
                                        !inner.flush()) {
                                        failInvariant("nested BufferedFdWriter failed");
                                    }
                                },
                                &nestedErr);
                            if (!nestedOk) failInvariant("nested WriteAndPublishFd failed");
                        }
                        off += chunk;
                    }
                    if (!writer.flush()) failInvariant("BufferedFdWriter::flush failed");
                },
                &error);
            if (!ok) failInvariant("WriteAndPublishFd failed");

            // Read back published file and verify exact match with payload.
            int rfd = -1;
            uint64_t rsz = 0;
            if (!jpdfium_io::PreadBlockCache::OpenRegularFile(outFile.path().c_str(), rfd, rsz) ||
                rsz != payloadLen) {
                failInvariant("published file size mismatch");
            }
            jpdfium_io::PreadBlockCache verify(rfd, rsz);
            std::vector<uint8_t> got(payloadLen);
            if (!verify.readExact(0, got.data(), payloadLen) ||
                std::memcmp(got.data(), payload, payloadLen) != 0) {
                failInvariant("published file content mismatch");
            }
            if (!expectedNested.empty()) {
                int nfd = -1;
                uint64_t nsz = 0;
                if (!jpdfium_io::PreadBlockCache::OpenRegularFile(nestedFile.path().c_str(), nfd,
                                                                  nsz) ||
                    nsz != expectedNested.size()) {
                    failInvariant("nested published file size mismatch");
                }
                jpdfium_io::PreadBlockCache nverify(nfd, nsz);
                std::vector<uint8_t> ngot(expectedNested.size());
                if (!nverify.readExact(0, ngot.data(), expectedNested.size()) ||
                    std::memcmp(ngot.data(), expectedNested.data(), expectedNested.size()) != 0) {
                    failInvariant("nested published file content mismatch");
                }
            }
        }
    }

    return 0;
#endif
}
