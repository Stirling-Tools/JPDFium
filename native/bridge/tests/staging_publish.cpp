#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "jpdfium_staging.h"

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

std::string Read(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void Write(const std::filesystem::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}

bool PublishText(const std::filesystem::path& dest, const std::string& text,
                 const std::function<void(const std::filesystem::path&)>& before_publish,
                 bool apply_mode) {
    const std::string destination = jpdfium_staging::Utf8(dest);
    jpdfium_staging::StagedFile staged;
    jpdfium_staging::OpenUniqueSibling(destination, &staged);
    const std::unique_ptr<jpdfium_staging::StagedFile, void (*)(jpdfium_staging::StagedFile*)>
        guard(&staged, [](jpdfium_staging::StagedFile* open) {
            if (open->file) std::fclose(open->file);
        });
    std::fwrite(text.data(), 1, text.size(), staged.file);
    if (apply_mode && !jpdfium_staging::ApplyPublishModeTo(staged.file, destination.c_str())) {
        return false;
    }
    before_publish(jpdfium_staging::NativePath(staged.path));
    std::string error;
    const bool ok = jpdfium_staging::PublishStagedFile(&staged, destination.c_str(), &error);
    if (!ok) std::filesystem::remove(jpdfium_staging::NativePath(staged.path));
    return ok;
}

bool OnlyEntry(const std::filesystem::path& dir, const std::filesystem::path& expected) {
    int count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path() != expected) return false;
        ++count;
    }
    return count == 1;
}

void PortableChecks(const std::filesystem::path& dir) {
    const auto nothing = [](const std::filesystem::path&) {};
    const std::filesystem::path dest = dir / "out.pdf";

    Expect(PublishText(dest, "generated", nothing, false), "normal publish");
    Expect(Read(dest) == "generated", "published content");

    Expect(PublishText(dest, "replaced", nothing, true), "publish over an existing file");
    Expect(Read(dest) == "replaced", "existing destination replaced");
    Expect(OnlyEntry(dir, dest), "no staging file left behind");

    const std::filesystem::path unicode = dir / std::filesystem::path(u8"résumé 文.pdf");
    std::string error;
    const bool published = jpdfium_staging::WriteAndPublish(
        jpdfium_staging::Utf8(unicode).c_str(),
        [](jpdfium_staging::StagedFile& staged) { std::fputs("unicode", staged.file); }, &error);
    Expect(published, "publish to a non-ASCII path");
    Expect(Read(unicode) == "unicode", "non-ASCII destination content");
    std::filesystem::remove(unicode);
}

#if !defined(_WIN32)
std::filesystem::path MakeEmptyPrivateFile(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd >= 0) ::close(fd);
    return path;
}

void PreadCacheChecks(const std::filesystem::path& dir) {
    const std::filesystem::path sub = dir / "pread-cache";
    std::filesystem::create_directories(sub);

    // Lazy allocation: a 512-byte file must not reserve four 64 KiB slots.
    const auto small = sub / "small.bin";
    std::string smallData(512, '\0');
    for (size_t i = 0; i < smallData.size(); ++i) {
        smallData[i] = static_cast<char>((i * 7 + 3) & 0xff);
    }
    Write(small, smallData);
    int fd = -1;
    uint64_t size = 0;
    Expect(jpdfium_io::PreadBlockCache::OpenRegularFile(small.c_str(), fd, size),
           "PreadBlockCache opens a small regular file");
    Expect(fd >= 0 && size == smallData.size(), "PreadBlockCache small file size");
    {
        jpdfium_io::PreadBlockCache cache(fd, size);
        char buf[64];
        Expect(cache.readExact(100, buf, sizeof(buf)), "PreadBlockCache small readExact");
        Expect(std::memcmp(buf, smallData.data() + 100, sizeof(buf)) == 0,
               "PreadBlockCache small content");
        const size_t allocated = cache.allocatedSlotBytes();
        Expect(allocated > 0 && allocated <= smallData.size(),
               "PreadBlockCache lazy slot allocation sized to the small file");
        jpdfium_io::PreadBlockCache::BlockSpan span;
        int err = 0;
        Expect(cache.acquireBlock(500, span, err), "PreadBlockCache acquireBlock small");
        Expect(span.start == 0 && span.len == smallData.size() && span.data != nullptr,
               "PreadBlockCache acquireBlock span fields");
    }

    // Sub-2 MiB file: Tier 1 slurps the whole file as one contiguous buffer,
    // still exercising cross-boundary and direct > 64 KiB reads.
    const size_t block = jpdfium_io::PreadBlockCache::kBlockSize;
    const size_t bigSize = 6 * block + 12345;
    std::vector<unsigned char> big(bigSize);
    for (size_t i = 0; i < bigSize; ++i) {
        big[i] = static_cast<unsigned char>((i * 131 + (i >> 8) * 17 + 23) & 0xff);
    }
    const auto bigPath = sub / "big.bin";
    {
        std::ofstream out(bigPath, std::ios::binary);
        out.write(reinterpret_cast<const char*>(big.data()),
                  static_cast<std::streamsize>(big.size()));
    }
    int bfd = -1;
    uint64_t bsize = 0;
    Expect(jpdfium_io::PreadBlockCache::OpenRegularFile(bigPath.c_str(), bfd, bsize),
           "PreadBlockCache opens a large regular file");
    Expect(bsize == bigSize, "PreadBlockCache large file size");
    {
        jpdfium_io::PreadBlockCache cache(bfd, bsize);
        for (uint64_t b = 0; b * block < bsize; ++b) {
            const uint64_t at = b * block + 17;
            const size_t want = std::min<size_t>(333, static_cast<size_t>(bsize - at));
            unsigned char chunk[333];
            Expect(cache.readExact(at, chunk, want), "PreadBlockCache block read");
            Expect(std::memcmp(chunk, big.data() + at, want) == 0, "PreadBlockCache block content");
        }
        unsigned char cross[1000];
        const uint64_t cpos = block - 400;
        Expect(cache.readExact(cpos, cross, sizeof(cross)), "PreadBlockCache cross-boundary read");
        Expect(std::memcmp(cross, big.data() + cpos, sizeof(cross)) == 0,
               "PreadBlockCache cross-boundary content");

        std::vector<unsigned char> direct(block + 777);
        const uint64_t dpos = block + 123;
        Expect(cache.readExact(dpos, direct.data(), direct.size()),
               "PreadBlockCache direct >block bypass read");
        Expect(std::memcmp(direct.data(), big.data() + dpos, direct.size()) == 0,
               "PreadBlockCache direct bypass content");

        char partial[70000];
        size_t got = 0;
        int err = 0;
        const uint64_t ppos = bsize - 100;
        Expect(cache.readPartial(ppos, partial, sizeof(partial), got, err),
               "PreadBlockCache readPartial clamps at EOF");
        Expect(got == 100 && std::memcmp(partial, big.data() + ppos, 100) == 0 && err == 0,
               "PreadBlockCache readPartial clamped content");
        Expect(cache.readPartial(bsize, partial, sizeof(partial), got, err) && got == 0,
               "PreadBlockCache readPartial at EOF returns zero");
        Expect(cache.wholeData() != nullptr &&
                   cache.allocatedSlotBytes() == jpdfium_io::PreadBlockCache::kWholeFileThreshold,
               "PreadBlockCache slurps a sub-2MiB file into a pooled contiguous buffer");
    }

    // Tier 1: a 100 KiB file is slurped lazily on first read, the fd is closed
    // immediately, reads are byte-exact from the contiguous buffer, and the
    // global budget returns to its prior value on destruction.
    {
        const size_t warmSize = size_t{100} * 1024;
        std::vector<unsigned char> warm(warmSize);
        for (size_t i = 0; i < warmSize; ++i) {
            warm[i] = static_cast<unsigned char>((i * 29 + (i >> 7) * 13 + 5) & 0xff);
        }
        const auto warmPath = sub / "warm.bin";
        {
            std::ofstream out(warmPath, std::ios::binary);
            out.write(reinterpret_cast<const char*>(warm.data()),
                      static_cast<std::streamsize>(warm.size()));
        }
        int wfd = -1;
        uint64_t wsize = 0;
        Expect(jpdfium_io::PreadBlockCache::OpenRegularFile(warmPath.c_str(), wfd, wsize),
               "Tier 1 opens 100 KiB file");
        Expect(wsize == warmSize, "Tier 1 file size");
        const size_t budgetBefore = jpdfium_io::PreadBlockCache::globalSlurpBytes().load();
        const size_t pooledCap = jpdfium_io::PreadBlockCache::kWholeFileThreshold;
        {
            jpdfium_io::PreadBlockCache cache(wfd, wsize);
            Expect(cache.wholeData() == nullptr, "Tier 1 is lazy before the first read");
            unsigned char first[64];
            Expect(cache.readExact(1234, first, sizeof(first)), "Tier 1 first read");
            Expect(std::memcmp(first, warm.data() + 1234, sizeof(first)) == 0,
                   "Tier 1 first read content");
            Expect(cache.wholeData() != nullptr, "Tier 1 slurped whole file on first read");
            Expect(cache.allocatedSlotBytes() == pooledCap,
                   "Tier 1 allocated bytes reflect the pooled buffer capacity");
            Expect(
                jpdfium_io::PreadBlockCache::globalSlurpBytes().load() == budgetBefore + pooledCap,
                "Tier 1 reserves the global slurp budget for allocated capacity");
            Expect(::fcntl(wfd, F_GETFD) == -1 && errno == EBADF,
                   "Tier 1 closes the fd immediately after slurping");

            const size_t offsets[] = {0, 7, block - 10, warmSize / 2, warmSize - 100};
            for (size_t off : offsets) {
                const size_t want = std::min<size_t>(200, warmSize - off);
                unsigned char buf[200];
                Expect(cache.readExact(off, buf, want), "Tier 1 readExact across offsets");
                Expect(std::memcmp(buf, warm.data() + off, want) == 0,
                       "Tier 1 readExact content across offsets");
            }
            size_t got = 0;
            int err = 0;
            unsigned char partial[512];
            Expect(cache.readPartial(warmSize - 100, partial, sizeof(partial), got, err),
                   "Tier 1 readPartial clamps at EOF");
            Expect(got == 100 && err == 0 &&
                       std::memcmp(partial, warm.data() + warmSize - 100, 100) == 0,
                   "Tier 1 readPartial content");

            jpdfium_io::PreadBlockCache::BlockSpan span;
            Expect(cache.acquireBlock(65000, span, err), "Tier 1 acquireBlock");
            Expect(span.start == 0 && span.len == warmSize && span.data == cache.wholeData(),
                   "Tier 1 acquireBlock returns the entire file as one span");
        }
        Expect(jpdfium_io::PreadBlockCache::globalSlurpBytes().load() == budgetBefore,
               "Tier 1 releases the global budget on destruction");
    }

    // Tier 2 + adaptive promotion: a > 2 MiB and <= 16 MiB file stays lazy for
    // the first 7 distinct block misses (matching open-only reads), then on
    // miss #8 promotes once to a contiguous whole-file buffer, frees Tier-2
    // slots, closes the fd, and releases the global budget on destruction.
    {
        const size_t tier2Size = size_t{5} * 512 * 1024;  // 2.5 MiB = 40 blocks
        std::vector<unsigned char> tier2(tier2Size);
        for (size_t i = 0; i < tier2Size; ++i) {
            tier2[i] = static_cast<unsigned char>((i * 67 + (i >> 9) * 31 + 11) & 0xff);
        }
        const auto tier2Path = sub / "tier2.bin";
        {
            std::ofstream out(tier2Path, std::ios::binary);
            out.write(reinterpret_cast<const char*>(tier2.data()),
                      static_cast<std::streamsize>(tier2.size()));
        }
        int tfd = -1;
        uint64_t tsize = 0;
        Expect(jpdfium_io::PreadBlockCache::OpenRegularFile(tier2Path.c_str(), tfd, tsize),
               "Tier 2 opens 2.5 MiB file");
        Expect(tsize == tier2Size, "Tier 2 file size");
        const size_t budgetBefore = jpdfium_io::PreadBlockCache::globalSlurpBytes().load();
        {
            jpdfium_io::PreadBlockCache cache(tfd, tsize);
            for (uint64_t b = 0; b < jpdfium_io::PreadBlockCache::kPromoteMissThreshold - 1; ++b) {
                const uint64_t at = b * block + 17;
                unsigned char chunk[777];
                Expect(cache.readExact(at, chunk, sizeof(chunk)), "Tier 2 pre-promote read");
                Expect(std::memcmp(chunk, tier2.data() + at, sizeof(chunk)) == 0,
                       "Tier 2 pre-promote content");
            }
            Expect(cache.wholeData() == nullptr, "Tier 2 stays lazy before miss threshold");
            Expect(cache.allocatedSlotBytes() ==
                       (jpdfium_io::PreadBlockCache::kPromoteMissThreshold - 1) * block,
                   "Tier 2 lazily allocates only touched slots before promotion");
            Expect(::fcntl(tfd, F_GETFD) != -1, "Tier 2 keeps fd open before promotion");
            Expect(jpdfium_io::PreadBlockCache::globalSlurpBytes().load() == budgetBefore,
                   "Tier 2 does not reserve global slurp budget before promotion");

            // Reading across all 40 blocks crosses kPromoteMissThreshold (8) and
            // promotes the cache to a contiguous whole-file buffer.
            for (uint64_t b = 0; b < tsize / block; ++b) {
                const uint64_t at = b * block + 3;
                const size_t want = std::min<size_t>(129, static_cast<size_t>(tsize - at));
                unsigned char chunk[129];
                Expect(cache.readExact(at, chunk, want), "Tier 2 promoted block read");
                Expect(std::memcmp(chunk, tier2.data() + at, want) == 0,
                       "Tier 2 promoted block content");
            }
            Expect(cache.wholeData() != nullptr, "Tier 2 promoted after miss threshold");
            Expect(::fcntl(tfd, F_GETFD) == -1 && errno == EBADF,
                   "Tier 2 promotion closes the fd immediately");
            Expect(cache.allocatedSlotBytes() == tier2Size,
                   "Tier 2 promotion frees slot buffers and accounts only whole-file bytes");
            Expect(
                jpdfium_io::PreadBlockCache::globalSlurpBytes().load() == budgetBefore + tier2Size,
                "Tier 2 promotion reserves global slurp budget");

            size_t got = 0;
            int err = 0;
            unsigned char tail[70000];
            const uint64_t ppos = tsize - 100;
            Expect(cache.readPartial(ppos, tail, sizeof(tail), got, err),
                   "Tier 2 promoted readPartial clamps at EOF");
            Expect(got == 100 && err == 0 && std::memcmp(tail, tier2.data() + ppos, 100) == 0,
                   "Tier 2 promoted readPartial content");

            jpdfium_io::PreadBlockCache::BlockSpan span;
            Expect(cache.acquireBlock(12 * block + 7, span, err), "Tier 2 promoted acquireBlock");
            Expect(span.start == 0 && span.len == tier2Size && span.data == cache.wholeData(),
                   "Tier 2 promoted acquireBlock returns the full contiguous span");
        }
        Expect(jpdfium_io::PreadBlockCache::globalSlurpBytes().load() == budgetBefore,
               "Tier 2 promotion releases global slurp budget on destruction");

        // When the global slurp budget cannot fit promotion, Tier 2 stays
        // strictly bounded by kSlotCount (32 slots = 2 MiB) and serves all
        // reads including the direct > 64 KiB bypass and readPartial EOF clamp.
        const size_t reserved = jpdfium_io::PreadBlockCache::kMaxGlobalSlurpBytes - 1024;
        jpdfium_io::PreadBlockCache::globalSlurpBytes().fetch_add(reserved);
        int fbFd = -1;
        uint64_t fbSize = 0;
        Expect(jpdfium_io::PreadBlockCache::OpenRegularFile(tier2Path.c_str(), fbFd, fbSize),
               "Tier 2 fallback opens 2.5 MiB file");
        {
            jpdfium_io::PreadBlockCache cache(fbFd, fbSize);
            for (uint64_t b = 0; b < fbSize / block; ++b) {
                const uint64_t at = b * block + 5;
                const size_t want = std::min<size_t>(129, static_cast<size_t>(fbSize - at));
                unsigned char chunk[129];
                Expect(cache.readExact(at, chunk, want), "Tier 2 fallback block read");
                Expect(std::memcmp(chunk, tier2.data() + at, want) == 0,
                       "Tier 2 fallback block content");
            }
            Expect(cache.wholeData() == nullptr,
                   "Tier 2 fallback does not promote when global budget is full");
            Expect(cache.allocatedSlotBytes() <= jpdfium_io::PreadBlockCache::kSlotCount * block,
                   "Tier 2 fallback cache is bounded by 32 slots");
            Expect(cache.allocatedSlotBytes() < fbSize,
                   "Tier 2 fallback uses less memory than the whole file");

            std::vector<unsigned char> direct(2 * block + 123);
            const uint64_t dpos = 3 * block + 55;
            Expect(cache.readExact(dpos, direct.data(), direct.size()),
                   "Tier 2 fallback direct > 64 KiB bypass read");
            Expect(std::memcmp(direct.data(), tier2.data() + dpos, direct.size()) == 0,
                   "Tier 2 fallback direct bypass content");

            size_t got = 0;
            int err = 0;
            unsigned char tail[70000];
            const uint64_t ppos = fbSize - 100;
            Expect(cache.readPartial(ppos, tail, sizeof(tail), got, err),
                   "Tier 2 fallback readPartial clamps at EOF");
            Expect(got == 100 && err == 0 && std::memcmp(tail, tier2.data() + ppos, 100) == 0,
                   "Tier 2 fallback readPartial clamped content");

            jpdfium_io::PreadBlockCache::BlockSpan span;
            Expect(cache.acquireBlock(20 * block + 19, span, err), "Tier 2 fallback acquireBlock");
            Expect(span.start == 20 * block && span.len == block &&
                       std::memcmp(span.data, tier2.data() + 20 * block, block) == 0,
                   "Tier 2 fallback acquireBlock returns aligned 64 KiB block");

            // Truncating the underlying file must cause large-read bypass to
            // report premature EOF as a failure (err == 0), matching slot reads.
            Expect(::truncate(tier2Path.c_str(), 16) == 0, "truncate Tier 2 file for EOF test");
            std::vector<unsigned char> truncBuf(block + 64);
            size_t truncGot = 0;
            int truncErr = -1;
            Expect(!cache.readPartial(0, truncBuf.data(), truncBuf.size(), truncGot, truncErr),
                   "Tier 2 large read reports unexpected truncation as failure");
            Expect(truncGot == 16 && truncErr == 0,
                   "Tier 2 large read truncation reports partial byte count and zero errno");
        }
        jpdfium_io::PreadBlockCache::globalSlurpBytes().fetch_sub(reserved);
        Expect(jpdfium_io::PreadBlockCache::globalSlurpBytes().load() == budgetBefore,
               "Tier 2 fallback leaves global slurp budget untouched");
    }

    // A readerless FIFO must be rejected immediately, not block in open().
    const auto fifo = sub / ".jpdfium-save-cache-fifo";
    Expect(::mkfifo(fifo.c_str(), 0600) == 0, "PreadBlockCache mkfifo fixture");
    int ffd = -1;
    uint64_t fsize = 0;
    Expect(!jpdfium_io::PreadBlockCache::OpenRegularFile(fifo.c_str(), ffd, fsize),
           "OpenRegularFile rejects a readerless FIFO");
    Expect(ffd == -1, "OpenRegularFile closes the rejected FIFO descriptor");
}

void DirectStagingChecks(const std::filesystem::path& dir) {
    // Direct private staging writes in place and preserves the exact inode.
    {
        const auto sub = dir / "direct-staging";
        std::filesystem::create_directories(sub);
        const auto dest = MakeEmptyPrivateFile(sub / ".jpdfium-save-direct.pdf");
        struct stat before;
        std::memset(&before, 0, sizeof(before));
        Expect(::stat(dest.c_str(), &before) == 0, "direct staging stat before");
        std::string error;
        const bool ok = jpdfium_staging::WriteAndPublish(
            dest.c_str(),
            [](jpdfium_staging::StagedFile& staged) { std::fputs("direct-private", staged.file); },
            &error);
        Expect(ok, "direct private staging publish succeeds");
        Expect(Read(dest) == "direct-private", "direct private staging content");
        struct stat after;
        std::memset(&after, 0, sizeof(after));
        Expect(::stat(dest.c_str(), &after) == 0, "direct staging stat after");
        Expect(after.st_ino == before.st_ino && after.st_dev == before.st_dev,
               "direct private staging preserves the exact inode");
        Expect(OnlyEntry(sub, dest), "direct private staging leaves no sibling temp file");
    }

    // An exception rolls the exact inode back to zero bytes.
    {
        const auto sub = dir / "direct-fail";
        std::filesystem::create_directories(sub);
        const auto dest = MakeEmptyPrivateFile(sub / ".jpdfium-save-fail.pdf");
        struct stat before;
        std::memset(&before, 0, sizeof(before));
        Expect(::stat(dest.c_str(), &before) == 0, "direct failure stat before");
        std::string error;
        bool threw = false;
        try {
            (void)jpdfium_staging::WriteAndPublish(
                dest.c_str(),
                [](jpdfium_staging::StagedFile& staged) {
                    std::fputs("partial", staged.file);
                    throw std::runtime_error("simulated failure");
                },
                &error);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        Expect(threw, "direct staging exception propagates");
        struct stat after;
        std::memset(&after, 0, sizeof(after));
        Expect(::stat(dest.c_str(), &after) == 0, "direct failure stat after");
        Expect(after.st_ino == before.st_ino && after.st_dev == before.st_dev,
               "direct failure preserves the exact inode");
        Expect(after.st_size == 0 && Read(dest).empty(),
               "direct failure rolls the exact inode back to zero bytes");

        // Empty output also rolls back to zero bytes on the same inode.
        const bool ok = jpdfium_staging::WriteAndPublish(
            dest.c_str(), [](jpdfium_staging::StagedFile&) {}, &error);
        Expect(!ok, "empty direct staging write is rejected");
        struct stat emptyAfter;
        std::memset(&emptyAfter, 0, sizeof(emptyAfter));
        Expect(::stat(dest.c_str(), &emptyAfter) == 0, "empty direct staging stat");
        Expect(emptyAfter.st_ino == before.st_ino && emptyAfter.st_dev == before.st_dev &&
                   emptyAfter.st_size == 0,
               "empty direct staging write keeps the inode at zero bytes");
    }

    // An ordinary empty 0600 filename is not a JPDFium staging name and must
    // be replaced atomically via sibling staging (a new inode).
    {
        const auto sub = dir / "ordinary-staging";
        std::filesystem::create_directories(sub);
        const auto dest = MakeEmptyPrivateFile(sub / "ordinary-empty.pdf");
        struct stat before;
        std::memset(&before, 0, sizeof(before));
        Expect(::stat(dest.c_str(), &before) == 0, "ordinary staging stat before");
        std::string error;
        const bool ok = jpdfium_staging::WriteAndPublish(
            dest.c_str(),
            [](jpdfium_staging::StagedFile& staged) {
                std::fputs("ordinary-content", staged.file);
            },
            &error);
        Expect(ok, "ordinary empty file publish succeeds");
        Expect(Read(dest) == "ordinary-content", "ordinary file content");
        struct stat after;
        std::memset(&after, 0, sizeof(after));
        Expect(::stat(dest.c_str(), &after) == 0, "ordinary staging stat after");
        Expect(after.st_ino != before.st_ino || after.st_dev != before.st_dev,
               "ordinary filename is replaced through sibling staging");
        Expect(OnlyEntry(sub, dest), "ordinary sibling staging leaves no temp file");
    }

    // A readerless FIFO named like a JPDFium staging file must not block and
    // is atomically replaced by a regular file.
    {
        const auto sub = dir / "fifo-staging";
        std::filesystem::create_directories(sub);
        const auto dest = sub / ".jpdfium-save-fifo.pdf";
        Expect(::mkfifo(dest.c_str(), 0600) == 0, "staging FIFO fixture");
        Expect(!std::filesystem::is_regular_file(dest), "staging FIFO fixture is not regular");
        std::string error;
        const bool ok = jpdfium_staging::WriteAndPublish(
            dest.c_str(),
            [](jpdfium_staging::StagedFile& staged) { std::fputs("fifo-replaced", staged.file); },
            &error);
        Expect(ok, "staging-prefixed FIFO publish succeeds without blocking");
        Expect(std::filesystem::is_regular_file(dest),
               "staging-prefixed FIFO is replaced with a regular file");
        Expect(Read(dest) == "fifo-replaced", "replaced FIFO content");
        Expect(OnlyEntry(sub, dest), "FIFO replacement leaves no temp file");
    }
}

void BufferedFdWriterChecks(const std::filesystem::path& dir) {
    const auto sub = dir / "fd-writer";
    std::filesystem::create_directories(sub);

    // Small writes buffer without touching the fd; flush writes them.
    {
        const auto path = sub / "small.bin";
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        Expect(fd >= 0, "BufferedFdWriter create small fixture");
        if (fd >= 0) {
            jpdfium_io::BufferedFdWriter writer(fd);
            const std::string text = "hello buffered fd";
            Expect(writer.write(text.data(), 6), "BufferedFdWriter write part 1");
            Expect(writer.write(text.data() + 6, text.size() - 6), "BufferedFdWriter write part 2");
            struct stat st;
            std::memset(&st, 0, sizeof(st));
            Expect(::fstat(fd, &st) == 0 && st.st_size == 0,
                   "BufferedFdWriter small writes stay buffered before flush");
            Expect(writer.flush(), "BufferedFdWriter flush");
            Expect(::fstat(fd, &st) == 0 && st.st_size == static_cast<off_t>(text.size()),
                   "BufferedFdWriter flush writes buffered bytes");
            Expect(writer.bytesWritten() == text.size(), "BufferedFdWriter byte count");
            Expect(!writer.failed() && writer.writeErrno() == 0, "BufferedFdWriter success state");
            ::close(fd);
            Expect(Read(path) == text, "BufferedFdWriter small content");
        }
    }

    // maxBytes budget enforcement (subtraction form).
    {
        const auto path = sub / "budget.bin";
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        Expect(fd >= 0, "BufferedFdWriter create budget fixture");
        if (fd >= 0) {
            jpdfium_io::BufferedFdWriter writer(fd, 8);
            Expect(writer.write("12345678", 8), "BufferedFdWriter fits exact budget");
            Expect(!writer.write("9", 1), "BufferedFdWriter rejects over-budget write");
            Expect(writer.budgetExceeded() && writer.failed(),
                   "BufferedFdWriter records budget failure");
            Expect(writer.bytesWritten() == 8,
                   "BufferedFdWriter preserves accepted count on budget failure");
            ::close(fd);
        }
    }

    // A write >= 256 KiB bypasses the buffer and is visible before flush.
    {
        const size_t cap = jpdfium_io::BufferedFdWriter::kWriteBufBytes;
        const size_t largeSize = cap + 12345;
        std::vector<unsigned char> large(largeSize);
        for (size_t i = 0; i < largeSize; ++i) {
            large[i] = static_cast<unsigned char>((i * 53 + (i >> 10) * 7 + 19) & 0xff);
        }
        const auto path = sub / "large.bin";
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        Expect(fd >= 0, "BufferedFdWriter create large fixture");
        if (fd >= 0) {
            jpdfium_io::BufferedFdWriter writer(fd);
            // Leave a pending small write so the large write must flush it
            // before bypassing the buffer.
            Expect(writer.write("head", 4), "BufferedFdWriter pending small write");
            Expect(writer.write(large.data(), large.size()), "BufferedFdWriter large direct write");
            struct stat st;
            std::memset(&st, 0, sizeof(st));
            Expect(::fstat(fd, &st) == 0 && st.st_size >= 0 &&
                       static_cast<size_t>(st.st_size) == size_t{4} + largeSize,
                   "BufferedFdWriter >=256 KiB write bypasses the buffer");
            Expect(writer.flush(), "BufferedFdWriter post-large flush");
            Expect(writer.bytesWritten() == 4 + largeSize, "BufferedFdWriter large byte count");
            ::close(fd);
            const std::string content = Read(path);
            Expect(content.size() == 4 + largeSize, "BufferedFdWriter large file size");
            Expect(content.compare(0, 4, "head") == 0 &&
                       std::memcmp(content.data() + 4, large.data(), large.size()) == 0,
                   "BufferedFdWriter large content");
        }
    }
}

void FdStagingChecks(const std::filesystem::path& dir) {
    // Direct private staging writes in place and preserves the exact inode.
    {
        const auto sub = dir / "fd-direct";
        std::filesystem::create_directories(sub);
        const auto dest = MakeEmptyPrivateFile(sub / ".jpdfium-save-fd-direct.pdf");
        struct stat before;
        std::memset(&before, 0, sizeof(before));
        Expect(::stat(dest.c_str(), &before) == 0, "fd direct staging stat before");
        std::string error;
        const bool ok = jpdfium_staging::WriteAndPublishFd(
            dest.c_str(),
            [](int fd, const char*) {
                jpdfium_io::BufferedFdWriter writer(fd);
                const char text[] = "direct-fd";
                if (!writer.write(text, sizeof(text) - 1) || !writer.flush()) {
                    throw std::runtime_error("fd write failed");
                }
            },
            &error);
        Expect(ok, "fd direct private staging publish succeeds");
        Expect(Read(dest) == "direct-fd", "fd direct private staging content");
        struct stat after;
        std::memset(&after, 0, sizeof(after));
        Expect(::stat(dest.c_str(), &after) == 0, "fd direct staging stat after");
        Expect(after.st_ino == before.st_ino && after.st_dev == before.st_dev,
               "fd direct private staging preserves the exact inode");
        Expect(OnlyEntry(sub, dest), "fd direct private staging leaves no sibling temp file");
    }

    // An exception rolls the exact inode back to zero bytes.
    {
        const auto sub = dir / "fd-direct-fail";
        std::filesystem::create_directories(sub);
        const auto dest = MakeEmptyPrivateFile(sub / ".jpdfium-save-fd-fail.pdf");
        struct stat before;
        std::memset(&before, 0, sizeof(before));
        Expect(::stat(dest.c_str(), &before) == 0, "fd direct failure stat before");
        std::string error;
        bool threw = false;
        try {
            (void)jpdfium_staging::WriteAndPublishFd(
                dest.c_str(),
                [](int fd, const char*) {
                    const char partial[] = "partial-fd";
                    const ssize_t n = ::write(fd, partial, sizeof(partial) - 1);
                    (void)n;
                    throw std::runtime_error("simulated fd failure");
                },
                &error);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        Expect(threw, "fd direct staging exception propagates");
        struct stat after;
        std::memset(&after, 0, sizeof(after));
        Expect(::stat(dest.c_str(), &after) == 0, "fd direct failure stat after");
        Expect(after.st_ino == before.st_ino && after.st_dev == before.st_dev,
               "fd direct failure preserves the exact inode");
        Expect(after.st_size == 0 && Read(dest).empty(),
               "fd direct failure rolls the exact inode back to zero bytes");

        // Empty output is rejected and keeps the inode at zero bytes.
        const bool ok =
            jpdfium_staging::WriteAndPublishFd(dest.c_str(), [](int, const char*) {}, &error);
        Expect(!ok, "empty fd direct staging write is rejected");
        struct stat emptyAfter;
        std::memset(&emptyAfter, 0, sizeof(emptyAfter));
        Expect(::stat(dest.c_str(), &emptyAfter) == 0, "fd empty direct staging stat");
        Expect(emptyAfter.st_ino == before.st_ino && emptyAfter.st_dev == before.st_dev &&
                   emptyAfter.st_size == 0,
               "fd empty direct staging keeps the inode at zero bytes");
    }

    // An ordinary empty filename is replaced atomically via sibling staging.
    {
        const auto sub = dir / "fd-ordinary";
        std::filesystem::create_directories(sub);
        const auto dest = MakeEmptyPrivateFile(sub / "ordinary-fd.pdf");
        struct stat before;
        std::memset(&before, 0, sizeof(before));
        Expect(::stat(dest.c_str(), &before) == 0, "fd ordinary stat before");
        const auto shared = std::filesystem::perms::owner_read |
                            std::filesystem::perms::owner_write |
                            std::filesystem::perms::group_read;
        std::filesystem::permissions(dest, shared);
        std::string error;
        const bool ok = jpdfium_staging::WriteAndPublishFd(
            dest.c_str(),
            [](int fd, const char*) {
                const char text[] = "ordinary-fd-content";
                if (::write(fd, text, sizeof(text) - 1) != static_cast<ssize_t>(sizeof(text) - 1)) {
                    throw std::runtime_error("fd ordinary write failed");
                }
            },
            &error);
        Expect(ok, "fd ordinary file publish succeeds");
        Expect(Read(dest) == "ordinary-fd-content", "fd ordinary file content");
        struct stat after;
        std::memset(&after, 0, sizeof(after));
        Expect(::stat(dest.c_str(), &after) == 0, "fd ordinary stat after");
        Expect(after.st_ino != before.st_ino || after.st_dev != before.st_dev,
               "fd ordinary filename is replaced through sibling staging");
        Expect(
            (std::filesystem::status(dest).permissions() & std::filesystem::perms::all) == shared,
            "fd sibling publish preserves destination mode");
        Expect(OnlyEntry(sub, dest), "fd ordinary sibling staging leaves no temp file");
    }

    // A readerless staging-prefixed FIFO must not block and is replaced.
    {
        const auto sub = dir / "fd-fifo";
        std::filesystem::create_directories(sub);
        const auto dest = sub / ".jpdfium-save-fd-fifo.pdf";
        Expect(::mkfifo(dest.c_str(), 0600) == 0, "fd staging FIFO fixture");
        std::string error;
        const bool ok = jpdfium_staging::WriteAndPublishFd(
            dest.c_str(),
            [](int fd, const char*) {
                const char text[] = "fifo-fd-replaced";
                if (::write(fd, text, sizeof(text) - 1) != static_cast<ssize_t>(sizeof(text) - 1)) {
                    throw std::runtime_error("fd fifo write failed");
                }
            },
            &error);
        Expect(ok, "fd staging-prefixed FIFO publish succeeds without blocking");
        Expect(std::filesystem::is_regular_file(dest),
               "fd staging-prefixed FIFO is replaced with a regular file");
        Expect(Read(dest) == "fifo-fd-replaced", "fd replaced FIFO content");
        Expect(OnlyEntry(sub, dest), "fd FIFO replacement leaves no temp file");
    }
}

void PosixChecks(const std::filesystem::path& dir) {
    const auto nothing = [](const std::filesystem::path&) {};
    const std::filesystem::path dest = dir / "out.pdf";
    const std::filesystem::path victim = dir / "victim.txt";
    Write(victim, "keep me");
    Write(dest, "previous");
    const auto swap = [&victim](const std::filesystem::path& staging) {
        std::filesystem::remove(staging);
        std::filesystem::create_symlink(victim, staging);
    };
    Expect(!PublishText(dest, "generated", swap, false),
           "publish refuses a replaced staging entry");
    Expect(Read(victim) == "keep me", "replacement target untouched");
    Expect(Read(dest) == "previous", "destination untouched after refused publish");

    const auto mode = std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
                      std::filesystem::perms::group_read;
    std::filesystem::permissions(dest, mode);
    Expect(PublishText(dest, "generated", nothing, true), "publish with mode");
    Expect((std::filesystem::status(dest).permissions() & std::filesystem::perms::all) == mode,
           "destination mode preserved");

    const auto shared = std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
                        std::filesystem::perms::group_read | std::filesystem::perms::others_read;
    std::filesystem::permissions(dest, shared);
    mode_t during_write = 0;
    std::string error;
    Expect(jpdfium_staging::WriteAndPublish(
               dest.c_str(),
               [&during_write](jpdfium_staging::StagedFile& staged) {
                   struct stat st;
                   if (::fstat(::fileno(staged.file), &st) == 0) during_write = st.st_mode & 07777;
                   std::fputs("private", staged.file);
               },
               &error),
           "write and publish over an existing file");
    Expect(during_write == 0600, "staging file stays owner-only while it is written");
    Expect((std::filesystem::status(dest).permissions() & std::filesystem::perms::all) == shared,
           "published file takes the destination mode");

    const mode_t previous = ::umask(027);
    const std::filesystem::path fresh = dir / "fresh.pdf";
    Expect(PublishText(fresh, "generated", nothing, true), "publish to a new destination");
    ::umask(previous);
    Expect((std::filesystem::status(fresh).permissions() & std::filesystem::perms::all) ==
               (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
                std::filesystem::perms::group_read),
           "new destination gets the umask-derived mode");
}
#endif

int Run() {
    std::random_device rd;
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / ("jpdfium-staging-" + std::to_string(rd()));
    std::filesystem::create_directories(dir);
    PortableChecks(dir);
#if !defined(_WIN32)
    PosixChecks(dir);
    PreadCacheChecks(dir);
    DirectStagingChecks(dir);
    BufferedFdWriterChecks(dir);
    FdStagingChecks(dir);
#endif
    std::filesystem::remove_all(dir);
    if (failures == 0) std::printf("staging_publish: ok\n");
    return failures == 0 ? 0 : 1;
}

}  // namespace

int main() {
    try {
        return Run();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "FAIL: unknown exception\n");
        return 1;
    }
}
