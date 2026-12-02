// jpdfium_text.cpp - Text extraction and search.

#include <fpdf_text.h>
#include <fpdfview.h>

#include <bit>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

#include "jpdfium.h"
#include "jpdfium_internal.h"

// Append JSON scalars without std::ostringstream, which formats through the
// locale facet and allocates on every value.
static void appendJsonInt(std::string& out, int value) {
    char buf[16];
    auto result = std::to_chars(buf, buf + sizeof(buf), value);
    out.append(buf, result.ptr);
}

static void appendJsonUint(std::string& out, unsigned value) {
    char buf[16];
    auto result = std::to_chars(buf, buf + sizeof(buf), value);
    out.append(buf, result.ptr);
}

static void appendJsonDouble(std::string& out, double value) {
    char buf[32];
    int n = std::snprintf(buf, sizeof(buf), "%g", value);
    if (n > 0) out.append(buf, static_cast<size_t>(n));
}

static void appendJsonFloat(std::string& out, float value) {
    appendJsonDouble(out, static_cast<double>(value));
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

            if (!first) out.push_back(',');
            first = false;
            out += "{\"i\":";
            appendJsonInt(out, i);
            out += ",\"u\":";
            appendJsonUint(out, uni);
            out += ",\"ox\":";
            appendJsonDouble(out, ox);
            out += ",\"oy\":";
            appendJsonDouble(out, oy);
            out += ",\"l\":";
            appendJsonDouble(out, l);
            out += ",\"r\":";
            appendJsonDouble(out, r);
            out += ",\"b\":";
            appendJsonDouble(out, b);
            out += ",\"t\":";
            appendJsonDouble(out, t);
            out.push_back('}');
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
        if (!pw || !pw->page || !json) return JPDFIUM_ERR_INVALID;

        UniqueTextPage tp(FPDFText_LoadPage(pw->page));
        if (!tp) return JPDFIUM_ERR_NATIVE;

        int count = FPDFText_CountChars(tp.get());
        std::string out;
        out.reserve(static_cast<size_t>(count > 0 ? count : 0) * 96 + 2);
        out.push_back('[');
        bool first = true;

        char fontbuf[256];
        for (int i = 0; i < count; ++i) {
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
            float size = static_cast<float>(FPDFText_GetFontSize(tp.get(), i));

            if (!first) out.push_back(',');
            first = false;
            out += "{\"i\":";
            appendJsonInt(out, i);
            out += ",\"u\":";
            appendJsonUint(out, uni);
            out += ",\"x\":";
            appendJsonDouble(out, l);
            out += ",\"y\":";
            appendJsonDouble(out, b);
            out += ",\"w\":";
            appendJsonDouble(out, r - l);
            out += ",\"h\":";
            appendJsonDouble(out, t - b);
            out += ",\"font\":\"";
            for (const char* c = fontbuf; *c; ++c) {
                if (*c == '"' || *c == '\\') out.push_back('\\');
                out.push_back(*c);
            }
            out += "\",\"size\":";
            appendJsonFloat(out, size);
            out.push_back('}');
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

        auto* buf = static_cast<uint8_t*>(malloc(static_cast<size_t>(recordCapacity)));
        if (!buf) return JPDFIUM_ERR_NATIVE;

        uint8_t* cursor = buf + 8;
        std::unordered_map<std::string, int32_t> fontIds;
        std::vector<std::string> fonts;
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

            auto [it, inserted] = fontIds.try_emplace(fontbuf, static_cast<int32_t>(fonts.size()));
            if (inserted) fonts.emplace_back(fontbuf);

            writeI32(cursor, i);
            writeI32(cursor, static_cast<int32_t>(uni));
            writeF32(cursor, static_cast<float>(l));
            writeF32(cursor, static_cast<float>(b));
            writeF32(cursor, static_cast<float>(r - l));
            writeF32(cursor, static_cast<float>(t - b));
            writeF32(cursor, size);
            writeI32(cursor, it->second);
            ++emitted;
        }

        int64_t total = static_cast<int64_t>(cursor - buf);
        for (const std::string& f : fonts) total += 4 + static_cast<int64_t>(f.size());
        if (total > kPackedMaxBytes) {
            free(buf);
            return JPDFIUM_ERR_TOO_LARGE;
        }
        if (total > recordCapacity) {
            auto* grown = static_cast<uint8_t*>(realloc(buf, static_cast<size_t>(total)));
            if (!grown) {
                free(buf);
                return JPDFIUM_ERR_NATIVE;
            }
            buf = grown;
        }

        uint8_t* header = buf;
        writeI32(header, emitted);
        writeI32(header, static_cast<int32_t>(fonts.size()));
        cursor = buf + 8 + static_cast<int64_t>(emitted) * kPackedRecordBytes;
        for (const std::string& f : fonts) {
            writeI32(cursor, static_cast<int32_t>(f.size()));
            std::memcpy(cursor, f.data(), f.size());
            cursor += f.size();
        }
        *data = buf;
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
