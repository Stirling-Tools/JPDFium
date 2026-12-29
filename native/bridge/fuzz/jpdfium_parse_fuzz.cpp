// jpdfium_fuzz runs repair, zopfli, render, redact and save on every input
// and manages about 1-3 exec/s. This target stops after open, sampled pages
// and text, plus optional render and a save/reopen round-trip. The last
// input byte selects the optional operations.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#else
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <share.h>
#include <sys/stat.h>
#endif

#include "jpdfium.h"

namespace {

constexpr size_t kMaxInputSize = 4 * 1024 * 1024;
bool g_initialized = false;

void ensureInit() {
    if (!g_initialized) {
        jpdfium_init();
        g_initialized = true;
    }
}

void exerciseFileOpen(const uint8_t* data, size_t size) {
    std::string path;
    int rawFd = -1;
#ifndef _WIN32
    path = (std::filesystem::temp_directory_path() / "jpdfium-parse-fuzz-XXXXXX").string();
    rawFd = ::mkstemp(path.data());
    if (rawFd < 0) return;
#else
    static const std::string windowsPath =
        (std::filesystem::temp_directory_path() /
         ("jpdfium-parse-fuzz-" + std::to_string(static_cast<long long>(::_getpid())) + ".pdf"))
            .string();
    path = windowsPath;
    if (::_sopen_s(&rawFd, path.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_NOINHERIT | _O_BINARY,
                   _SH_DENYRW, _S_IREAD | _S_IWRITE) != 0 ||
        rawFd < 0) {
        return;
    }
#endif
#ifndef _WIN32
    FILE* f = ::fdopen(rawFd, "wb");
#else
    FILE* f = ::_fdopen(rawFd, "wb");
#endif
    if (!f) {
#ifndef _WIN32
        ::close(rawFd);
#else
        ::_close(rawFd);
#endif
        std::error_code ec;
        std::filesystem::remove(path, ec);
        return;
    }
    const bool wrote = std::fwrite(data, 1, size, f) == size;
    const bool closed = std::fclose(f) == 0;
    if (wrote && closed) {
        int64_t fdoc = 0;
        if (jpdfium_doc_open(path.c_str(), &fdoc) == JPDFIUM_OK) {
            int32_t count = 0;
            if (jpdfium_doc_page_count(fdoc, &count) == JPDFIUM_OK && count > 0) {
                int64_t page = 0;
                if (jpdfium_page_open(fdoc, 0, &page) == JPDFIUM_OK) {
                    jpdfium_page_close(page);
                }
            }
            jpdfium_doc_close(fdoc);
        }
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 2 || size > kMaxInputSize) return 0;
    ensureInit();
    const uint8_t selector = data[size - 1];

    if ((selector & 0x10) != 0) {
        exerciseFileOpen(data, size);
    }

    int64_t doc = 0;
    if (jpdfium_doc_open_bytes(data, static_cast<int64_t>(size), &doc) != JPDFIUM_OK) return 0;

    int32_t count = 0;
    if (jpdfium_doc_page_count(doc, &count) == JPDFIUM_OK && count > 0) {
        // Sample the first and last page.
        const int32_t sample[2] = {0, count - 1};
        for (int32_t idx : sample) {
            int64_t page = 0;
            if (jpdfium_page_open(doc, idx, &page) != JPDFIUM_OK) continue;
            char* json = nullptr;
            if (jpdfium_text_get_chars(page, &json) == JPDFIUM_OK && json) {
                jpdfium_free_string(json);
                json = nullptr;
            }
            if (selector & 0x01) {
                if (jpdfium_text_get_char_positions(page, &json) == JPDFIUM_OK && json) {
                    jpdfium_free_string(json);
                    json = nullptr;
                }
            }
            if (selector & 0x02) {
                uint8_t* rgba = nullptr;
                int32_t w = 0, h = 0;
                if (jpdfium_render_page(page, 36, &rgba, &w, &h) == JPDFIUM_OK && rgba) {
                    jpdfium_free_buffer(rgba);
                }
            }
            jpdfium_page_close(page);
            if (idx == count - 1) break;  // 1-page documents: open once only
        }

        if (selector & 0x04) {
            // A saved document that cannot be re-opened is a corruption
            // finding even without a crash.
            uint8_t* out = nullptr;
            int64_t outLen = 0;
            if (jpdfium_doc_save_bytes(doc, &out, &outLen) == JPDFIUM_OK && out) {
                int64_t reopened = 0;
                if (jpdfium_doc_open_bytes(out, outLen, &reopened) == JPDFIUM_OK) {
                    jpdfium_doc_close(reopened);
                } else {
                    // Saved bytes that do not re-open are a corruption
                    // finding, exactly like a crash.
                    abort();
                }
                jpdfium_free_buffer(out);
            }
        }
        if (selector & 0x08) {
            char* json = nullptr;
            if (jpdfium_repair_inspect(data, static_cast<int64_t>(size), &json) == JPDFIUM_OK &&
                json) {
                jpdfium_free_string(json);
            }
        }
    }

    jpdfium_doc_close(doc);
    return 0;
}
