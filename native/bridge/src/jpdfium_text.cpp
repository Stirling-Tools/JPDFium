// jpdfium_text.cpp - Text extraction and search.

#include <fpdf_text.h>
#include <fpdfview.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jpdfium.h"
#include "jpdfium_internal.h"

// Bound JSON text extraction output. Per-char JSON size varies with font
// name length, so the loops below check the accumulated size periodically
// and fail instead of growing the string without limit on hostile inputs.
constexpr size_t kMaxTextJsonBytes = 256u * 1024u * 1024u;
// Append JSON scalars without std::ostringstream, which formats through the
// locale facet and allocates on every value.
static void appendJsonInt(std::string& out, int value) {
    char buf[16];
    auto result = std::to_chars(buf, buf + sizeof(buf), value);
    out.append(buf, result.ptr);
}

// Cursor variants write into a caller-sized stack buffer, so a char costs
// one string append instead of about thirteen.
template <size_t N>
static char* putJsonLit(char* cur, const char (&lit)[N]) {
    std::memcpy(cur, lit, N - 1);
    return cur + N - 1;
}

static char* putJsonInt(char* cur, char* end, int value) {
    auto result = std::to_chars(cur, end, value);
    return result.ec == std::errc() ? result.ptr : cur;
}

static char* putJsonUint(char* cur, char* end, unsigned value) {
    auto result = std::to_chars(cur, end, value);
    return result.ec == std::errc() ? result.ptr : cur;
}

static char* putJsonDouble(char* cur, char* end, double value) {
    if (cur >= end) return cur;
    const size_t avail = static_cast<size_t>(end - cur);
    if (!std::isfinite(value)) {
        if (avail > 1) {
            *cur++ = '0';
        }
        return cur;
    }
    // Precision 6 general format matches the previous "%g" output.
    auto result = std::to_chars(cur, end, value, std::chars_format::general, 6);
    if (result.ec == std::errc()) return result.ptr;
    int n = std::snprintf(cur, avail, "%g", value);
    if (n <= 0) return cur;
    return static_cast<size_t>(n) < avail ? cur + n : cur + avail - 1;
}

static void appendJsonEscapedStr(std::string& out, const char* s) {
    static constexpr char kHex[] = "0123456789abcdef";
    for (const char* p = s; *p; ++p) {
        const auto c = static_cast<unsigned char>(*p);
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out.push_back(kHex[(c >> 4) & 0x0F]);
                    out.push_back(kHex[c & 0x0F]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
}

// UTF-8 -> UTF-16LE for FPDFText_FindStart (PDFium expects UTF-16LE, not wchar_t).
// Truncated sequences yield U+FFFD instead of reading past the terminator: a
// lead byte near the end of the buffer must not consume the NUL and keep
// scanning arbitrary adjacent memory.
static std::vector<uint16_t> utf8_to_utf16le(const char* utf8) {
    std::vector<uint16_t> result;
    const size_t len = std::strlen(utf8);
    const auto* s = reinterpret_cast<const uint8_t*>(utf8);
    size_t i = 0;
    while (i < len) {
        uint32_t cp;
        size_t extra;
        // Smallest value each length may legally encode. Without this an
        // overlong sequence such as C0 80 / E0 80 80 / F0 80 80 80 decodes to
        // U+0000, and the embedded NUL would terminate the search string that
        // FPDFText_FindStart receives.
        uint32_t minCp;
        uint8_t lead = s[i];
        if (lead < 0x80) {
            cp = lead;
            extra = 0;
            minCp = 0;
        } else if ((lead & 0xE0) == 0xC0) {
            cp = lead & 0x1Fu;
            extra = 1;
            minCp = 0x80;
        } else if ((lead & 0xF0) == 0xE0) {
            cp = lead & 0x0Fu;
            extra = 2;
            minCp = 0x800;
        } else if ((lead & 0xF8) == 0xF0) {
            cp = lead & 0x07u;
            extra = 3;
            minCp = 0x10000;
        } else {
            // Continuation byte or invalid lead: resynchronise on U+FFFD.
            ++i;
            result.push_back(0xFFFD);
            continue;
        }
        if (i + extra >= len) {  // truncated sequence at the end of the buffer
            ++i;
            result.push_back(0xFFFD);
            continue;
        }
        bool ok = true;
        for (size_t k = 1; k <= extra; ++k) {
            uint8_t cont = s[i + k];
            if ((cont & 0xC0) != 0x80) {
                ok = false;
                break;
            }
            cp = (cp << 6) | (cont & 0x3Fu);
        }
        if (!ok) {
            ++i;
            result.push_back(0xFFFD);
            continue;
        }
        i += extra + 1;
        if (cp < minCp || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
        if (cp <= 0xFFFF) {
            result.push_back(static_cast<uint16_t>(cp));
        } else {
            cp -= 0x10000;
            result.push_back(static_cast<uint16_t>(0xD800 | (cp >> 10)));
            result.push_back(static_cast<uint16_t>(0xDC00 | (cp & 0x3FF)));
        }
    }
    result.push_back(0);
    return result;
}

int32_t jpdfium_text_get_char_positions(int64_t page, char** json) {
    try {
        PageWrapper* pw = decodePage(page);
        if (!pw || !pw->page || !json) return JPDFIUM_ERR_INVALID;

        UniqueTextPage tp(FPDFText_LoadPage(pw->page));
        if (!tp) return JPDFIUM_ERR_NATIVE;

        int count = FPDFText_CountChars(tp.get());
        std::string out;
        out.reserve(static_cast<size_t>(count > 0 ? count : 0) * 112 + 2);
        out.push_back('[');
        bool first = true;

        for (int i = 0; i < count; ++i) {
            if ((i & 0xFFF) == 0 && out.size() > kMaxTextJsonBytes) {
                return JPDFIUM_ERR_TOO_LARGE;
            }
            unsigned int uni = FPDFText_GetUnicode(tp.get(), i);
            if (uni == 0) continue;

            double l = 0, r = 0, b = 0, t = 0;
            if (!FPDFText_GetCharBox(tp.get(), i, &l, &r, &b, &t)) {
                l = r = b = t = 0.0;
            }

            double ox = l, oy = b;
            if (!FPDFText_GetCharOrigin(tp.get(), i, &ox, &oy)) {
                ox = l;
                oy = b;
            }

            // Worst case is about 150 bytes: keys, two ints and five
            // precision-6 doubles at 16 bytes each.
            char tmp[192];
            char* cur = tmp;
            char* const tmpEnd = tmp + sizeof(tmp);
            if (!first) out.push_back(',');
            first = false;
            cur = putJsonLit(cur, "{\"i\":");
            cur = putJsonInt(cur, tmpEnd, i);
            cur = putJsonLit(cur, ",\"u\":");
            cur = putJsonUint(cur, tmpEnd, uni);
            cur = putJsonLit(cur, ",\"ox\":");
            cur = putJsonDouble(cur, tmpEnd, ox);
            cur = putJsonLit(cur, ",\"oy\":");
            cur = putJsonDouble(cur, tmpEnd, oy);
            cur = putJsonLit(cur, ",\"l\":");
            cur = putJsonDouble(cur, tmpEnd, l);
            cur = putJsonLit(cur, ",\"r\":");
            cur = putJsonDouble(cur, tmpEnd, r);
            cur = putJsonLit(cur, ",\"b\":");
            cur = putJsonDouble(cur, tmpEnd, b);
            cur = putJsonLit(cur, ",\"t\":");
            cur = putJsonDouble(cur, tmpEnd, t);
            *cur++ = '}';
            out.append(tmp, static_cast<size_t>(cur - tmp));
        }
        out.push_back(']');

        char* raw = static_cast<char*>(malloc(out.size() + 1));
        if (!raw) return JPDFIUM_ERR_NATIVE;
        memcpy(raw, out.c_str(), out.size() + 1);
        *json = raw;
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_text_get_chars(int64_t page, char** json) {
    try {
        PageWrapper* pw = decodePage(page);
        // decodePage() rejects a stale page (one whose document was freed and
        // replaced) instead of letting the caller dereference freed PDFium state.
        if (!pw || !pw->page) return JPDFIUM_ERR_INVALID;
        // Validate the out-pointer before doing any work: it is dereferenced on
        // the way out, so a null value would be a crash, not an error return.
        if (!json) return JPDFIUM_ERR_INVALID;

        UniqueTextPage tp(FPDFText_LoadPage(pw->page));
        if (!tp) return JPDFIUM_ERR_NATIVE;

        int count = FPDFText_CountChars(tp.get());
        std::string out;
        if (count > 0) {
            const size_t est = std::min<size_t>(static_cast<size_t>(count) * 96 + 2,
                                                size_t{16} * size_t{1024} * size_t{1024});
            out.reserve(est);
        }
        out.push_back('[');
        bool first = true;

        char fontbuf[256];
        for (int i = 0; i < count; ++i) {
            if ((i & 0xFFF) == 0 && out.size() > kMaxTextJsonBytes) {
                return JPDFIUM_ERR_TOO_LARGE;
            }
            unsigned int uni = FPDFText_GetUnicode(tp.get(), i);
            if (uni == 0) continue;

            double l = 0, r = 0, b = 0, t = 0;
            // FPDFText_GetCharBox leaves the outputs untouched when it fails,
            // so report a zero box rather than indeterminate coordinates.
            if (!FPDFText_GetCharBox(tp.get(), i, &l, &r, &b, &t)) {
                l = r = b = t = 0.0;
            }

            // FPDFText_GetFontInfo returns 0 and leaves the buffer untouched when
            // the name does not fit or the page has no font info; zero it so the
            // JSON never carries uninitialised stack bytes.
            std::memset(fontbuf, 0, sizeof(fontbuf));
            FPDFText_GetFontInfo(tp.get(), i, fontbuf, sizeof(fontbuf), nullptr);
            fontbuf[sizeof(fontbuf) - 1] = '\0';
            float size = static_cast<float>(FPDFText_GetFontSize(tp.get(), i));

            char tmp[256];
            char* cur = tmp;
            char* const tmpEnd = tmp + sizeof(tmp);
            if (!first) out.push_back(',');
            first = false;
            cur = putJsonLit(cur, "{\"i\":");
            cur = putJsonInt(cur, tmpEnd, i);
            cur = putJsonLit(cur, ",\"u\":");
            cur = putJsonUint(cur, tmpEnd, uni);
            cur = putJsonLit(cur, ",\"x\":");
            cur = putJsonDouble(cur, tmpEnd, l);
            cur = putJsonLit(cur, ",\"y\":");
            cur = putJsonDouble(cur, tmpEnd, b);
            cur = putJsonLit(cur, ",\"w\":");
            cur = putJsonDouble(cur, tmpEnd, r - l);
            cur = putJsonLit(cur, ",\"h\":");
            cur = putJsonDouble(cur, tmpEnd, t - b);
            cur = putJsonLit(cur, ",\"font\":\"");
            out.append(tmp, static_cast<size_t>(cur - tmp));
            appendJsonEscapedStr(out, fontbuf);
            cur = tmp;
            cur = putJsonLit(cur, "\",\"size\":");
            cur = putJsonDouble(cur, tmpEnd, static_cast<double>(size));
            *cur++ = '}';
            out.append(tmp, static_cast<size_t>(cur - tmp));
        }
        out.push_back(']');

        char* raw = static_cast<char*>(malloc(out.size() + 1));
        if (!raw) return JPDFIUM_ERR_NATIVE;
        memcpy(raw, out.c_str(), out.size() + 1);
        *json = raw;
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

namespace {

static_assert(std::endian::native == std::endian::little,
              "jpdfium_text_get_chars_packed writes host byte order and documents little-endian");

constexpr int64_t kPackedRecordBytes = 32;
constexpr int64_t kPackedMaxBytes = std::numeric_limits<int32_t>::max();

void writeI32(uint8_t*& cursor, int32_t value) {
    std::memcpy(cursor, &value, 4);
    cursor += 4;
}

void writeF32(uint8_t*& cursor, float value) {
    std::memcpy(cursor, &value, 4);
    cursor += 4;
}

}  // namespace

int32_t jpdfium_text_get_chars_packed(int64_t page, uint8_t** data, int64_t* len) {
    try {
        PageWrapper* pw = decodePage(page);
        if (!pw || !pw->page || !data || !len) return JPDFIUM_ERR_INVALID;

        UniqueTextPage tp(FPDFText_LoadPage(pw->page));
        if (!tp) return JPDFIUM_ERR_NATIVE;

        int count = FPDFText_CountChars(tp.get());
        int64_t recordCapacity =
            8 + static_cast<int64_t>(count > 0 ? count : 0) * kPackedRecordBytes;
        if (recordCapacity > kPackedMaxBytes) return JPDFIUM_ERR_TOO_LARGE;

        auto* raw = static_cast<uint8_t*>(malloc(static_cast<size_t>(recordCapacity)));
        if (!raw) return JPDFIUM_ERR_NATIVE;
        // Freed on every return path below, including a throw from the
        // font-table allocations.
        std::unique_ptr<uint8_t, void (*)(void*)> buf(raw, &free);

        uint8_t* cursor = buf.get() + 8;
        std::vector<std::string> fonts;
        std::unordered_map<std::string, int32_t> fontIndex;
        int32_t lastFontId = -1;
        int32_t emitted = 0;

        char fontbuf[256];
        for (int i = 0; i < count; ++i) {
            unsigned int uni = FPDFText_GetUnicode(tp.get(), i);
            if (uni == 0) continue;

            double l = 0, r = 0, b = 0, t = 0;
            if (!FPDFText_GetCharBox(tp.get(), i, &l, &r, &b, &t)) {
                l = r = b = t = 0.0;
            }
            std::memset(fontbuf, 0, sizeof(fontbuf));
            FPDFText_GetFontInfo(tp.get(), i, fontbuf, sizeof(fontbuf), nullptr);
            fontbuf[sizeof(fontbuf) - 1] = '\0';
            float size = static_cast<float>(FPDFText_GetFontSize(tp.get(), i));

            // Fonts repeat across long runs, so a last-font check avoids
            // the map on the common path; on a miss the durable index
            // keeps interleaved multi-font pages linear instead of
            // rescanning every distinct font. Keys are copied strings:
            // fontName views into the reused stack fontbuf.
            const std::string_view fontName(fontbuf);
            int32_t fontId = lastFontId;
            if (fontId < 0 || fontName != fonts[static_cast<size_t>(fontId)]) {
                auto it = fontIndex.find(std::string(fontName));
                if (it != fontIndex.end()) {
                    fontId = it->second;
                } else {
                    fontId = static_cast<int32_t>(fonts.size());
                    fonts.emplace_back(fontName);
                    fontIndex.emplace(fonts.back(), fontId);
                }
                lastFontId = fontId;
            }

            writeI32(cursor, i);
            writeI32(cursor, static_cast<int32_t>(uni));
            writeF32(cursor, static_cast<float>(l));
            writeF32(cursor, static_cast<float>(b));
            writeF32(cursor, static_cast<float>(r - l));
            writeF32(cursor, static_cast<float>(t - b));
            writeF32(cursor, size);
            writeI32(cursor, fontId);
            ++emitted;
        }

        int64_t total = static_cast<int64_t>(cursor - buf.get());
        for (const std::string& f : fonts) total += 4 + static_cast<int64_t>(f.size());
        if (total > kPackedMaxBytes) return JPDFIUM_ERR_TOO_LARGE;
        if (total > recordCapacity) {
            // release() first: realloc may move the block, and reset() would
            // free the stale pointer a second time.
            uint8_t* released = buf.release();
            auto* grown = static_cast<uint8_t*>(realloc(released, static_cast<size_t>(total)));
            if (!grown) {
                free(released);
                return JPDFIUM_ERR_NATIVE;
            }
            buf.reset(grown);
        }

        uint8_t* header = buf.get();
        writeI32(header, emitted);
        writeI32(header, static_cast<int32_t>(fonts.size()));
        cursor = buf.get() + 8 + static_cast<int64_t>(emitted) * kPackedRecordBytes;
        for (const std::string& f : fonts) {
            writeI32(cursor, static_cast<int32_t>(f.size()));
            std::memcpy(cursor, f.data(), f.size());
            cursor += f.size();
        }
        *data = buf.release();
        *len = total;
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_text_find(int64_t page, const char* query, char** json) {
    try {
        PageWrapper* pw = decodePage(page);
        if (!pw || !pw->page) return JPDFIUM_ERR_INVALID;
        // utf8_to_utf16le calls strlen(), so a null query must be rejected here.
        if (!query || !json) return JPDFIUM_ERR_INVALID;

        UniqueTextPage tp(FPDFText_LoadPage(pw->page));
        if (!tp) return JPDFIUM_ERR_NATIVE;

        auto wq = utf8_to_utf16le(query);
        UniqueSch sch(
            FPDFText_FindStart(tp.get(), reinterpret_cast<FPDF_WIDESTRING>(wq.data()), 0, 0));

        std::string out("[");
        bool first = true;
        while (sch && FPDFText_FindNext(sch.get())) {
            int matchStart = FPDFText_GetSchResultIndex(sch.get());
            int matchLen = FPDFText_GetSchCount(sch.get());
            if (!first) out.push_back(',');
            first = false;
            out += "{\"start\":";
            appendJsonInt(out, matchStart);
            out += ",\"len\":";
            appendJsonInt(out, matchLen);
            out.push_back('}');
        }
        out.push_back(']');

        // sch and tp release themselves; the search handle must go first, so it
        // is declared after the text page and destroyed before it.

        char* raw = static_cast<char*>(malloc(out.size() + 1));
        if (!raw) return JPDFIUM_ERR_NATIVE;
        memcpy(raw, out.c_str(), out.size() + 1);
        *json = raw;
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

void jpdfium_free_string(char* str) noexcept {
    free(str);
}
