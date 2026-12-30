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

    // Multi-block (> 5 * 64 KiB) reads: exercise LRU eviction, reads crossing
    // block boundaries and the direct > 64 KiB bypass.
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
        Expect(cache.allocatedSlotBytes() <= 4 * block,
               "PreadBlockCache slot budget is bounded by four blocks");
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
