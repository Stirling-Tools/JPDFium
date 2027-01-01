// jpdfium_advanced.cpp - Pattern matching, font analysis, metadata and text utilities.

#include <epdf_view.h>
#include <fpdf_save.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iterator>
#include <limits>
#include <optional>
#include <random>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jpdfium.h"
#include "jpdfium_font_encoding.h"
#include "jpdfium_internal.h"
#include "jpdfium_rust.h"

// PCRE2 JIT Pattern Engine

#ifdef JPDFIUM_HAS_PCRE2
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

struct Pcre2Pattern8 {
    pcre2_code* code = nullptr;
    pcre2_match_data* match_data = nullptr;
    bool utf8 = false;
};

int32_t jpdfium_pcre2_compile(const char* pattern, uint32_t flags, int64_t* handle) {
    try {
        if (!pattern || !handle) return JPDFIUM_ERR_INVALID;

        uint32_t pcre2_opts = 0;
        if (flags & JPDFIUM_PCRE2_CASELESS) pcre2_opts |= PCRE2_CASELESS;
        if (flags & JPDFIUM_PCRE2_MULTILINE) pcre2_opts |= PCRE2_MULTILINE;
        if (flags & JPDFIUM_PCRE2_DOTALL) pcre2_opts |= PCRE2_DOTALL;
        if (flags & JPDFIUM_PCRE2_UTF) pcre2_opts |= PCRE2_UTF;
        if (flags & JPDFIUM_PCRE2_UCP) pcre2_opts |= PCRE2_UCP;

        int errcode;
        PCRE2_SIZE erroffset;
        pcre2_code* code =
            pcre2_compile(reinterpret_cast<PCRE2_SPTR>(pattern), PCRE2_ZERO_TERMINATED, pcre2_opts,
                          &errcode, &erroffset, nullptr);

        if (!code) return JPDFIUM_ERR_INVALID;

        // JIT compile for speed - failure is non-fatal (falls back to interpreter)
        pcre2_jit_compile(code, PCRE2_JIT_COMPLETE);

        auto* pw = new Pcre2Pattern8();
        pw->code = code;
        pw->match_data = pcre2_match_data_create_from_pattern(code, nullptr);
        pw->utf8 = (flags & JPDFIUM_PCRE2_UTF) != 0;

        Pcre2HandleRegistry::instance().add(pw);
        *handle = reinterpret_cast<int64_t>(pw);
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_pcre2_match_all(int64_t pattern_handle, const char* text, char** json_result) {
    try {
        if (!text || !json_result) return JPDFIUM_ERR_INVALID;
        auto* pw = reinterpret_cast<Pcre2Pattern8*>(pattern_handle);
        if (!pw || !Pcre2HandleRegistry::instance().contains(pw)) return JPDFIUM_ERR_INVALID;
        if (!pw->code) return JPDFIUM_ERR_INVALID;

        PCRE2_SIZE subject_len = strlen(text);
        std::string json = "[";
        bool first = true;
        PCRE2_SIZE offset = 0;

        while (offset < subject_len) {
            int rc = pcre2_match(pw->code, reinterpret_cast<PCRE2_SPTR>(text), subject_len, offset,
                                 0, pw->match_data, nullptr);
            if (rc == PCRE2_ERROR_NOMATCH) break;
            if (rc < 0) return JPDFIUM_ERR_NATIVE;  // limit/other error: never return partial as OK

            PCRE2_SIZE* ovector = pcre2_get_ovector_pointer(pw->match_data);
            PCRE2_SIZE start = ovector[0];
            PCRE2_SIZE end = ovector[1];

            if (!first) json += ',';
            first = false;

            std::string match_text(text + start, end - start);
            // Escape JSON special characters in the match text
            std::string escaped;
            for (char c : match_text) {
                switch (c) {
                    case '"':
                        escaped += "\\\"";
                        break;
                    case '\\':
                        escaped += "\\\\";
                        break;
                    case '\n':
                        escaped += "\\n";
                        break;
                    case '\r':
                        escaped += "\\r";
                        break;
                    case '\t':
                        escaped += "\\t";
                        break;
                    default:
                        escaped += c;
                }
            }

            json += "{\"start\":" + std::to_string(static_cast<size_t>(start)) +
                    ",\"end\":" + std::to_string(static_cast<size_t>(end)) + ",\"match\":\"" +
                    escaped + "\"}";

            if (end > start) {
                offset = end;
            } else if (pw->utf8 && end < subject_len) {
                // Zero-length match in UTF mode: advance one full code
                // point so the next search starts on a character boundary.
                // Byte+1 can land inside a multibyte character, which
                // PCRE2 rejects with PCRE2_ERROR_BADUTFOFFSET.
                const auto lead = static_cast<unsigned char>(text[end]);
                const PCRE2_SIZE chrLen = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
                offset = end + chrLen;
                if (offset > subject_len) offset = subject_len;
            } else {
                offset = end + 1;  // advance past zero-length matches
            }
        }

        json += ']';
        *json_result = strdup(json.c_str());
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

void jpdfium_pcre2_free(int64_t pattern_handle) noexcept {
    // Membership is checked before any dereference, so a fabricated handle is
    // rejected rather than read. See HandleRegistry for the lifetime contract.
    auto* pw = reinterpret_cast<Pcre2Pattern8*>(pattern_handle);
    if (!pw || !Pcre2HandleRegistry::instance().contains(pw)) return;
    Pcre2HandleRegistry::instance().remove(pw);
    if (pw->match_data) pcre2_match_data_free(pw->match_data);
    if (pw->code) pcre2_code_free(pw->code);
    delete pw;
}

#else  // !JPDFIUM_HAS_PCRE2

int32_t jpdfium_pcre2_compile(const char*, uint32_t, int64_t* handle) {
    if (handle) *handle = 0;
    return JPDFIUM_ERR_NOT_FOUND;
}
int32_t jpdfium_pcre2_match_all(int64_t, const char*, char** json_result) {
    if (json_result) *json_result = strdup("[]");
    return JPDFIUM_ERR_NOT_FOUND;
}
void jpdfium_pcre2_free(int64_t) noexcept {}

#endif  // JPDFIUM_HAS_PCRE2

// Luhn Algorithm - pure C, no dependencies

int32_t jpdfium_luhn_validate(const char* number) {
    try {
        if (!number) return 0;

        int digits[32];
        int n = 0;
        for (const char* p = number; *p && n < 32; ++p) {
            if (*p >= '0' && *p <= '9')
                digits[n++] = *p - '0';
            else if (*p != ' ' && *p != '-')
                return 0;  // invalid character
        }

        // Credit cards: 13-19 digits (Visa 13/16/19, MC/Amex/Discover 15-16)
        if (n < 13 || n > 19) return 0;

        int sum = 0;
        for (int i = n - 1, alt = 0; i >= 0; --i, alt ^= 1) {
            int d = digits[i];
            if (alt) {
                d *= 2;
                if (d > 9) d -= 9;
            }
            sum += d;
        }
        return (sum % 10 == 0) ? 1 : 0;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

// FlashText Trie-based Keyword NER - O(n) matching

namespace {

struct TrieNode {
    std::unordered_map<char, std::unique_ptr<TrieNode>> children;
    std::string keyword;  // non-empty at terminal nodes
    std::string label;    // entity label at terminal nodes
};

struct FlashTextProcessor {
    std::unique_ptr<TrieNode> root;
    bool case_sensitive;

    FlashTextProcessor() : root(std::make_unique<TrieNode>()), case_sensitive(false) {}

    void addKeyword(const char* keyword, const char* label) {
        if (!keyword) return;
        TrieNode* node = root.get();
        for (const char* p = keyword; *p; ++p) {
            char c = case_sensitive
                         ? *p
                         : static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
            auto it = node->children.find(c);
            if (it == node->children.end()) {
                node->children[c] = std::make_unique<TrieNode>();
            }
            node = node->children[c].get();
        }
        node->keyword = keyword;
        node->label = label ? label : "";
    }

    std::string findAll(const char* text) {
        if (!text) return "[]";
        std::string result = "[";
        bool first = true;
        size_t textLen = strlen(text);

        for (size_t i = 0; i < textLen;) {
            TrieNode* node = root.get();
            size_t matchEnd = 0;
            std::string matchKeyword, matchLabel;
            bool found = false;

            for (size_t j = i; j < textLen; ++j) {
                char c = case_sensitive
                             ? text[j]
                             : static_cast<char>(std::tolower(static_cast<unsigned char>(text[j])));
                auto it = node->children.find(c);
                if (it == node->children.end()) break;
                node = it->second.get();
                if (!node->keyword.empty()) {
                    // Check word boundary: must be at start/end or adjacent to non-alphanumeric
                    bool leftBound = (j - (j - i) == 0) || !isalnum(text[j - (j - i) - 1]);
                    bool rightBound = (j + 1 >= textLen) || !isalnum(text[j + 1]);
                    if (leftBound && rightBound) {
                        matchEnd = j + 1;
                        matchKeyword = node->keyword;
                        matchLabel = node->label;
                        found = true;
                    }
                }
            }

            if (found) {
                if (!first) result += ',';
                first = false;
                char buf[512];
                snprintf(buf, sizeof(buf),
                         "{\"start\":%zu,\"end\":%zu,\"keyword\":\"%s\",\"label\":\"%s\"}", i,
                         matchEnd, matchKeyword.c_str(), matchLabel.c_str());
                result += buf;
                i = matchEnd;
            } else {
                ++i;
            }
        }

        result += ']';
        return result;
    }
};

}  // anonymous namespace

int32_t jpdfium_flashtext_create(int64_t* handle) {
    try {
        if (!handle) return JPDFIUM_ERR_INVALID;
        auto ftOwner = std::make_unique<FlashTextProcessor>();
        FlashTextHandleRegistry::instance().add(ftOwner.get());
        *handle = reinterpret_cast<int64_t>(ftOwner.release());
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_flashtext_add_keyword(int64_t handle, const char* keyword, const char* label) {
    try {
        auto* ft = reinterpret_cast<FlashTextProcessor*>(handle);
        if (!ft || !FlashTextHandleRegistry::instance().contains(ft)) return JPDFIUM_ERR_INVALID;
        if (!keyword) return JPDFIUM_ERR_INVALID;
        ft->addKeyword(keyword, label);
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_flashtext_add_keywords_json(int64_t handle, const char* json) {
    try {
        auto* ft = reinterpret_cast<FlashTextProcessor*>(handle);
        if (!ft || !FlashTextHandleRegistry::instance().contains(ft)) return JPDFIUM_ERR_INVALID;
        if (!json) return JPDFIUM_ERR_INVALID;

        // Simple JSON parser for: [{"keyword":"...","label":"..."}, ...]
        const char* p = json;
        while (*p) {
            const char* kw_start = strstr(p, "\"keyword\":\"");
            if (!kw_start) break;
            kw_start += 11;  // skip "keyword":"
            const char* kw_end = strchr(kw_start, '"');
            if (!kw_end) break;
            std::string keyword(kw_start, kw_end - kw_start);

            std::string label;
            const char* lb_start = strstr(kw_end, "\"label\":\"");
            if (lb_start) {
                lb_start += 9;
                const char* lb_end = strchr(lb_start, '"');
                if (lb_end) label.assign(lb_start, lb_end - lb_start);
            }

            ft->addKeyword(keyword.c_str(), label.c_str());
            p = kw_end + 1;
        }
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_flashtext_find(int64_t handle, const char* text, char** json_result) {
    try {
        auto* ft = reinterpret_cast<FlashTextProcessor*>(handle);
        if (!ft || !FlashTextHandleRegistry::instance().contains(ft)) return JPDFIUM_ERR_INVALID;
        if (!json_result) return JPDFIUM_ERR_INVALID;
        std::string result = ft->findAll(text);
        *json_result = strdup(result.c_str());
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

void jpdfium_flashtext_free(int64_t handle) noexcept {
    // Identity checked before the delete; a fabricated handle is a no-op.
    auto* ft = reinterpret_cast<FlashTextProcessor*>(handle);
    if (!ft || !FlashTextHandleRegistry::instance().contains(ft)) return;
    FlashTextHandleRegistry::instance().remove(ft);
    // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDelete)
    delete ft;
}

// Font Normalization Pipeline - FreeType + Rust subsetting (skera)

#if defined(JPDFIUM_HAS_FREETYPE) && defined(JPDFIUM_HAS_HARFBUZZ)

#include <ft2build.h>
#include FT_ADVANCES_H
#include FT_CID_H
#include FT_FONT_FORMATS_H
#include FT_FREETYPE_H
#include FT_SFNT_NAMES_H
#include FT_TRUETYPE_IDS_H
#include FT_TRUETYPE_TABLES_H

#include <fpdf_edit.h>
#include <fpdf_text.h>

#include <set>

#include "jpdfium_internal.h"

#ifdef JPDFIUM_HAS_QPDF
#include <qpdf/Buffer.hh>
#include <qpdf/Pipeline.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFExc.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>

// Defined further down in this translation unit's qpdf section. Declared here
// so the font pipeline below can reuse the same save/reload machinery.
static int32_t qpdf_save_fpdf(FPDF_DOCUMENT doc, std::vector<uint8_t>& out);
static std::vector<uint8_t> qpdf_write(QPDF& pdf);
static int32_t docwrapper_reload(DocWrapper* w, const std::vector<uint8_t>& newBytes);
static int32_t font_normalize_qpdf(DocWrapper* w, int32_t page_index, bool do_fix_tounicode,
                                   bool do_repair_widths, int32_t* fonts_processed,
                                   int32_t* tuc_fixed, int32_t* w_fixed, int32_t* type1_converted,
                                   int32_t* resubset, char** result_json);
#endif

static FT_Library ft_lib = nullptr;

static void ensure_freetype_init() {
    if (!ft_lib) FT_Init_FreeType(&ft_lib);
}

static std::string json_escape_fonts(std::string const& value) {
    std::string out;
    out.reserve(value.size());
    for (unsigned char c : value) {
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
                    char escaped[7];
                    std::snprintf(escaped, sizeof escaped, "\\u%04x", c);
                    out += escaped;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

int32_t jpdfium_font_get_data(int64_t page, int32_t font_index, uint8_t** data, int64_t* len) {
    try {
        PageWrapper* pw = decodePage(page);
        if (!pw || !pw->page || !data || !len) return JPDFIUM_ERR_INVALID;
        *data = nullptr;
        *len = 0;

        // Enumerate unique fonts on the page by walking text objects.
        int objCount = FPDFPage_CountObjects(pw->page);
        std::vector<FPDF_FONT> fonts;  // ordered list of unique fonts
        std::set<FPDF_FONT> seen;

        for (int i = 0; i < objCount; i++) {
            FPDF_PAGEOBJECT obj = FPDFPage_GetObject(pw->page, i);
            if (FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_TEXT) continue;
            FPDF_FONT font = FPDFTextObj_GetFont(obj);
            if (font && seen.insert(font).second) {
                fonts.push_back(font);
            }
        }

        if (font_index < 0 || font_index >= static_cast<int32_t>(fonts.size()))
            return JPDFIUM_ERR_NOT_FOUND;

        FPDF_FONT font = fonts[font_index];

        // Query required buffer size
        size_t buflen = 0;
        if (!FPDFFont_GetFontData(font, nullptr, 0, &buflen) || buflen == 0)
            return JPDFIUM_ERR_NOT_FOUND;

        // Allocate and fill
        uint8_t* buf = static_cast<uint8_t*>(malloc(buflen));
        if (!buf) return JPDFIUM_ERR_NATIVE;

        size_t actual = 0;
        if (!FPDFFont_GetFontData(font, buf, buflen, &actual)) {
            free(buf);
            return JPDFIUM_ERR_NATIVE;
        }

        *data = buf;
        *len = static_cast<int64_t>(actual);
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_font_classify(const uint8_t* data, int64_t len, char** json) {
    try {
        if (!data || len <= 0 || !json) return JPDFIUM_ERR_INVALID;
        ensure_freetype_init();
        if (!ft_lib) return JPDFIUM_ERR_NATIVE;

        FT_Face rawFace = nullptr;
        FT_Error err = FT_New_Memory_Face(ft_lib, data, (FT_Long)len, 0, &rawFace);
        if (err || !rawFace) return JPDFIUM_ERR_INVALID;
        std::unique_ptr<FT_FaceRec, decltype(&FT_Done_Face)> faceOwner(rawFace, FT_Done_Face);
        FT_Face face = faceOwner.get();
        if (face->num_glyphs <= 0) return JPDFIUM_ERR_INVALID;

        const char* type_str;
        bool sfnt = FT_IS_SFNT(face);
        bool has_cmap = (face->num_charmaps > 0);
        bool has_kerning = FT_HAS_KERNING(face);

        // Detect font type
        if (face->face_flags & FT_FACE_FLAG_SFNT) {
            // Check for CFF: presence of CFF table in sfnt container
            FT_ULong cff_len = 0;
            if (FT_Load_Sfnt_Table(face, FT_MAKE_TAG('C', 'F', 'F', ' '), 0, nullptr, &cff_len) ==
                0)
                type_str = "CFF";
            else if (FT_Load_Sfnt_Table(face, FT_MAKE_TAG('C', 'F', 'F', '2'), 0, nullptr,
                                        &cff_len) == 0)
                type_str = "CFF2";
            else
                type_str = "TrueType";
        } else {
            type_str = "Type1";
        }

        // Detect subset prefix (e.g. "ABCDEF+Arial")
        bool is_subset = false;
        if (face->family_name) {
            const char* plus = strchr(face->family_name, '+');
            if (plus && (plus - face->family_name) == 6) {
                is_subset = true;
                for (const char* c = face->family_name; c < plus; ++c) {
                    if (*c < 'A' || *c > 'Z') {
                        is_subset = false;
                        break;
                    }
                }
            }
        }

        std::string family = json_escape_fonts(face->family_name ? face->family_name : "");
        char head[384];
        snprintf(head, sizeof(head),
                 "{\"type\":\"%s\",\"sfnt\":%s,\"has_cmap\":%s,"
                 "\"num_glyphs\":%ld,\"units_per_em\":%d,\"has_kerning\":%s,"
                 "\"is_subset\":%s,\"family\":\"",
                 type_str, sfnt ? "true" : "false", has_cmap ? "true" : "false", face->num_glyphs,
                 (int)face->units_per_EM, has_kerning ? "true" : "false",
                 is_subset ? "true" : "false");
        std::string jsonText = head;
        jsonText += family;
        jsonText += "\"}";

        char* dup = strdup(jsonText.c_str());
        if (!dup) return JPDFIUM_ERR_NATIVE;
        *json = dup;
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_font_covers_text(const uint8_t* data, int64_t len, const int32_t* codepoints,
                                 int32_t count, uint8_t* out_covered) {
    try {
        if (!data || len <= 0 || !codepoints || count <= 0 || !out_covered)
            return JPDFIUM_ERR_INVALID;
        ensure_freetype_init();

        FT_Face face;
        if (FT_New_Memory_Face(ft_lib, data, (FT_Long)len, 0, &face)) return JPDFIUM_ERR_INVALID;
        // Map codepoints, not glyph ids: without this a symbol charmap misreports.
        if (face->num_charmaps > 0) FT_Select_Charmap(face, FT_ENCODING_UNICODE);

        for (int32_t i = 0; i < count; ++i) {
            uint32_t cp = (uint32_t)codepoints[i];
            // Index 0 is the .notdef placeholder, never a real glyph.
            out_covered[i] = (cp <= 0x10FFFF && FT_Get_Char_Index(face, cp) != 0) ? 1 : 0;
        }
        FT_Done_Face(face);
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_text_shape_packed(const uint8_t* font_data, int64_t font_len,
                                                 const char* utf8_text, float font_size, void** out,
                                                 int32_t* count) {
    return jpdfium_rust_text_shape_packed(font_data, font_len, utf8_text, font_size,
                                          reinterpret_cast<jpdfium_shaped_glyph**>(out), count);
}

int32_t jpdfium_text_shape(const uint8_t* font_data, int64_t font_len, const char* utf8_text,
                           float font_size, char** json) {
    if (!json) return JPDFIUM_ERR_INVALID;
    char* out = jpdfium_rust_text_shape(font_data, font_len, utf8_text, font_size);
    if (!out) return JPDFIUM_ERR_INVALID;
    *json = out;
    return JPDFIUM_OK;
}

#ifdef JPDFIUM_HAS_QPDF

// UTF-16BE hex for a PDF /ToUnicode destination. Non-BMP codepoints become a
// surrogate pair, which is what a UCS-2 CMap consumer expects.
static std::string pdf_utf16be_hex(uint32_t codepoint) {
    // FreeType cmap values are untrusted. Never emit a lone surrogate or an
    // out-of-range scalar into a /ToUnicode CMap.
    if (codepoint > 0x10FFFFU || (codepoint >= 0xD800U && codepoint <= 0xDFFFU))
        codepoint = 0xFFFDU;
    char buf[16];
    if (codepoint <= 0xFFFF) {
        std::snprintf(buf, sizeof(buf), "%04X", codepoint);
        return buf;
    }
    uint32_t v = codepoint - 0x10000;
    std::snprintf(buf, sizeof(buf), "%04X%04X", 0xD800 + (v >> 10), 0xDC00 + (v & 0x3FF));
    return buf;
}

// A /ToUnicode destination can be a sequence of scalars (ligatures).
static std::string pdf_utf16be_hex(std::vector<uint32_t> const& codepoints) {
    std::string out;
    for (uint32_t codepoint : codepoints) out += pdf_utf16be_hex(codepoint);
    return out;
}

namespace {

using namespace jpdfium_font_encoding;

FT_UInt glyphForName(FT_Face face, std::string const& name) {
    if (!face) return 0;
    if (FT_HAS_GLYPH_NAMES(face)) {
        if (FT_UInt gid = FT_Get_Name_Index(face, name.c_str())) return gid;
    }
    uint32_t u = unicodeForGlyphName(name);
    if (u && !FT_Select_Charmap(face, FT_ENCODING_UNICODE)) return FT_Get_Char_Index(face, u);
    return 0;
}

FT_UInt gidForUnicode(FT_Face face, uint32_t unicode, bool has_unicode_charmap) {
    if (!face || !has_unicode_charmap || unicode == 0) return 0;
    if (FT_Select_Charmap(face, FT_ENCODING_UNICODE) != 0) return 0;
    return FT_Get_Char_Index(face, unicode);
}

// TrueType symbolic fonts are normally mapped through cmap (3,0), which
// expects byte codes in the 0xF000 private-use range; Apple Roman is the other
// common fallback for simple fonts without a usable Unicode cmap.
FT_UInt gidFromSymbolicCharmaps(FT_Face face, uint32_t code) {
    if (!face) return 0;
    auto tryCharmap = [&](FT_Encoding encoding) -> FT_UInt {
        if (FT_Select_Charmap(face, encoding) != 0) return 0;
        if (FT_UInt gid = FT_Get_Char_Index(face, code)) return gid;
        if (FT_UInt gid = FT_Get_Char_Index(face, 0xF000 | code)) return gid;
        return 0;
    };
    if (FT_UInt gid = tryCharmap(FT_ENCODING_MS_SYMBOL)) return gid;
    if (FT_UInt gid = tryCharmap(FT_ENCODING_APPLE_ROMAN)) return gid;
    for (int i = 0; i < face->num_charmaps; ++i) {
        FT_CharMap cmap = face->charmaps[i];
        if (!cmap || cmap->encoding == FT_ENCODING_UNICODE) continue;
        if (FT_Set_Charmap(face, cmap) != 0) continue;
        if (FT_UInt gid = FT_Get_Char_Index(face, code)) return gid;
        if (FT_UInt gid = FT_Get_Char_Index(face, 0xF000 | code)) return gid;
    }
    return 0;
}

struct SimpleEncoding {
    BaseEncoding base = BaseEncoding::Standard;
    bool hasExplicitEncoding = false;
    bool hasBaseEncoding = false;
    bool unsupportedEncoding = false;
    bool symbolic = false;
    std::map<int, std::string> differences;
};

SimpleEncoding parseSimpleEncoding(QPDFObjectHandle const& font,
                                   QPDFObjectHandle const& descriptor) {
    SimpleEncoding enc;
    QPDFObjectHandle encoding = font.getKey("/Encoding");
    QPDFObjectHandle base;
    if (encoding.isName()) {
        enc.hasExplicitEncoding = true;
        base = encoding;
    } else if (encoding.isDictionary()) {
        enc.hasExplicitEncoding = true;
        base = encoding.getKey("/BaseEncoding");
        QPDFObjectHandle differences = encoding.getKey("/Differences");
        if (differences.isArray()) {
            int code = -1;
            for (auto& item : differences.getArrayAsVector()) {
                if (item.isInteger()) {
                    const long long v = item.getIntValue();
                    code = (v >= 0 && v <= 255) ? static_cast<int>(v) : -1;
                } else if (item.isName()) {
                    if (code >= 0 && code <= 255) enc.differences[code] = item.getName().substr(1);
                    if (code >= 0 && code <= 255) ++code;
                }
            }
        }
    }
    if (base.isName()) {
        if (base.isNameAndEquals("/WinAnsiEncoding")) {
            enc.base = BaseEncoding::WinAnsi;
            enc.hasBaseEncoding = true;
        } else if (base.isNameAndEquals("/MacRomanEncoding")) {
            enc.base = BaseEncoding::MacRoman;
            enc.hasBaseEncoding = true;
        } else if (base.isNameAndEquals("/StandardEncoding")) {
            enc.base = BaseEncoding::Standard;
            enc.hasBaseEncoding = true;
        } else {
            // MacExpertEncoding and other vendor encodings need a name table we
            // do not have; never guess glyph mappings for those fonts.
            enc.unsupportedEncoding = true;
        }
    }
    QPDFObjectHandle flags = descriptor.getKey("/Flags");
    enc.symbolic = flags.isInteger() && (flags.getIntValue() & 4) != 0;
    return enc;
}

struct SimpleGlyph {
    FT_UInt gid = 0;
    uint32_t unicode = 0;
};

// Resolve a byte code through the font program's built-in text encoding.
// Type 1 fonts without a PDF /BaseEncoding keep their glyph order in the
// Adobe custom/standard charmap, or expose it only through glyph names.
FT_UInt gidFromBuiltInEncoding(FT_Face face, uint32_t code) {
    if (!face) return 0;
    auto tryEncoding = [&](FT_Encoding encoding) -> FT_UInt {
        if (FT_Select_Charmap(face, encoding) != 0) return 0;
        return FT_Get_Char_Index(face, code);
    };
    if (FT_UInt gid = tryEncoding(FT_ENCODING_ADOBE_CUSTOM)) return gid;
    if (FT_UInt gid = tryEncoding(FT_ENCODING_ADOBE_STANDARD)) return gid;
    return gidFromSymbolicCharmaps(face, code);
}

uint32_t unicodeFromGlyphNameOnly(FT_Face face, FT_UInt gid) {
    if (!face || !gid || !FT_HAS_GLYPH_NAMES(face)) return 0;
    char name[256];
    if (FT_Get_Glyph_Name(face, gid, name, sizeof(name)) != 0 || !name[0]) return 0;
    return unicodeForGlyphName(name);
}

uint32_t unicodeFromGid(FT_Face face, FT_UInt gid,
                        std::map<uint32_t, uint32_t> const& gid_to_unicode) {
    if (!gid) return 0;
    auto found = gid_to_unicode.find(gid);
    if (found != gid_to_unicode.end()) return found->second;
    return unicodeFromGlyphNameOnly(face, gid);
}

std::vector<SimpleGlyph> resolveSimpleChars(FT_Face face, bool has_unicode_charmap,
                                            std::map<uint32_t, uint32_t> const& gid_to_unicode,
                                            SimpleEncoding const& enc, bool is_type1_family) {
    std::vector<SimpleGlyph> resolved(256);
    // A Type 1 font with no /BaseEncoding must be mapped through its built-in
    // encoding: StandardEncoding is only a PDF fallback, not the program order.
    const bool builtin_encoding = is_type1_family && !enc.hasBaseEncoding;
    const bool non_symbolic_with_base = !enc.symbolic && (enc.hasBaseEncoding || !is_type1_family);
    for (uint32_t code = 0; code <= 0xFF; ++code) {
        SimpleGlyph entry;
        auto diff = enc.differences.find(static_cast<int>(code));
        if (diff != enc.differences.end()) {
            if (diff->second != ".notdef") {
                entry.unicode = unicodeForGlyphName(diff->second);
                entry.gid = glyphForName(face, diff->second);
                if (entry.gid != 0 && entry.unicode == 0)
                    entry.unicode = unicodeFromGid(face, entry.gid, gid_to_unicode);
            }
        } else if (builtin_encoding) {
            entry.gid = gidFromBuiltInEncoding(face, code);
            if (entry.gid != 0) entry.unicode = unicodeFromGid(face, entry.gid, gid_to_unicode);
        } else if (!enc.symbolic || enc.hasExplicitEncoding) {
            entry.unicode = baseEncodingUnicode(enc.base, static_cast<int>(code));
            entry.gid = gidForUnicode(face, entry.unicode, has_unicode_charmap);
            if (entry.gid == 0 && non_symbolic_with_base) {
                // The font may lack the non-breaking space/hyphen scalars but
                // still carry the ASCII glyph. Keep the Unicode value intact.
                uint32_t fallback = entry.unicode == 0xA0 ? 0x20 : entry.unicode == 0xAD ? 0x2D : 0;
                if (fallback) entry.gid = gidForUnicode(face, fallback, has_unicode_charmap);
            } else if (entry.gid == 0) {
                // Symbolic (or Type 1 without a base encoding) fonts commonly
                // expose byte codes through a non-Unicode cmap.
                entry.gid = gidFromSymbolicCharmaps(face, code);
            }
        } else {
            entry.gid = gidFromSymbolicCharmaps(face, code);
            if (entry.gid != 0) entry.unicode = unicodeFromGid(face, entry.gid, gid_to_unicode);
        }
        resolved[code] = entry;
    }
    return resolved;
}

}  // namespace

static bool visit_stream(std::map<QPDFObjGen, int>& seen_streams, QPDFObjectHandle const& stream,
                         int depth) {
    if (!stream.isIndirect()) return true;
    auto [it, inserted] = seen_streams.emplace(stream.getObjGen(), depth);
    if (!inserted && it->second <= depth) return false;
    it->second = depth;
    return true;
}

static void collect_resource_fonts(QPDFObjectHandle resources, int depth,
                                   std::map<QPDFObjGen, int>& seen_resources,
                                   std::set<QPDFObjGen>& seen_fonts,
                                   std::map<QPDFObjGen, int>& expanded_type3,
                                   std::map<QPDFObjGen, int>& seen_streams,
                                   std::vector<QPDFObjectHandle>& fonts) {
    if (!resources.isDictionary() || depth > 32) return;
    if (resources.isIndirect() && !visit_stream(seen_resources, resources, depth)) return;

    QPDFObjectHandle font_dict = resources.getKey("/Font");
    if (font_dict.isDictionary()) {
        for (auto const& name : font_dict.getKeys()) {
            QPDFObjectHandle font = font_dict.getKey(name);
            if (!font.isDictionary()) continue;
            // Shared fonts are reached through several pages/resources; repair
            // each dictionary once, while allowing Type 3 recursion to rerun
            // when reached at a shallower depth.
            const bool isNewFont = !font.isIndirect() || seen_fonts.insert(font.getObjGen()).second;
            if (isNewFont) fonts.push_back(font);
            // Type 3 glyph procedures carry their own resources and can embed
            // further fonts (including Type 3 fonts).
            if (font.getKey("/Subtype").isNameAndEquals("/Type3") &&
                visit_stream(expanded_type3, font, depth)) {
                collect_resource_fonts(font.getKey("/Resources"), depth + 1, seen_resources,
                                       seen_fonts, expanded_type3, seen_streams, fonts);
                QPDFObjectHandle char_procs = font.getKey("/CharProcs");
                if (char_procs.isDictionary()) {
                    for (auto const& glyph_name : char_procs.getKeys()) {
                        QPDFObjectHandle glyph = char_procs.getKey(glyph_name);
                        if (!glyph.isStream()) continue;
                        if (!visit_stream(seen_streams, glyph, depth + 1)) continue;
                        collect_resource_fonts(glyph.getDict().getKey("/Resources"), depth + 1,
                                               seen_resources, seen_fonts, expanded_type3,
                                               seen_streams, fonts);
                    }
                }
            }
        }
    }

    // /ExtGState can reference fonts directly (soft-mask groups and the
    // non-stroking transparency group's /Font array).
    QPDFObjectHandle ext_gstates = resources.getKey("/ExtGState");
    if (ext_gstates.isDictionary()) {
        for (auto const& gs_name : ext_gstates.getKeys()) {
            QPDFObjectHandle gs = ext_gstates.getKey(gs_name);
            if (!gs.isDictionary()) continue;
            QPDFObjectHandle gs_fonts = gs.getKey("/Font");
            if (gs_fonts.isArray()) {
                const int count = gs_fonts.getArrayNItems();
                for (int i = 0; i < count; ++i) {
                    QPDFObjectHandle font = gs_fonts.getArrayItem(i);
                    if (!font.isDictionary()) continue;
                    if (font.isIndirect() && !seen_fonts.insert(font.getObjGen()).second) continue;
                    fonts.push_back(font);
                }
            }
            QPDFObjectHandle smask = gs.getKey("/SMask");
            if (smask.isDictionary()) {
                QPDFObjectHandle group = smask.getKey("/G");
                if (group.isStream() && visit_stream(seen_streams, group, depth + 1))
                    collect_resource_fonts(group.getDict().getKey("/Resources"), depth + 1,
                                           seen_resources, seen_fonts, expanded_type3, seen_streams,
                                           fonts);
            }
        }
    }

    QPDFObjectHandle xobjects = resources.getKey("/XObject");
    if (xobjects.isDictionary()) {
        for (auto const& name : xobjects.getKeys()) {
            QPDFObjectHandle xobject = xobjects.getKey(name);
            if (!xobject.isStream()) continue;
            QPDFObjectHandle subtype = xobject.getDict().getKey("/Subtype");
            if (!subtype.isName() || subtype.getName() != "/Form") continue;
            if (!visit_stream(seen_streams, xobject, depth + 1)) continue;
            collect_resource_fonts(xobject.getDict().getKey("/Resources"), depth + 1,
                                   seen_resources, seen_fonts, expanded_type3, seen_streams, fonts);
        }
    }

    QPDFObjectHandle patterns = resources.getKey("/Pattern");
    if (patterns.isDictionary()) {
        for (auto const& name : patterns.getKeys()) {
            QPDFObjectHandle pattern = patterns.getKey(name);
            if (!pattern.isStream()) continue;
            if (!visit_stream(seen_streams, pattern, depth + 1)) continue;
            collect_resource_fonts(pattern.getDict().getKey("/Resources"), depth + 1,
                                   seen_resources, seen_fonts, expanded_type3, seen_streams, fonts);
        }
    }
}

// Page /Resources inherit from the /Pages tree. Nested form XObjects,
// annotation appearance streams, and patterns carry their own /Resources.
static std::vector<QPDFObjectHandle> collect_page_fonts(QPDFObjectHandle page,
                                                        std::map<QPDFObjGen, int>& seen_resources,
                                                        std::set<QPDFObjGen>& seen_fonts,
                                                        std::map<QPDFObjGen, int>& expanded_type3) {
    std::vector<QPDFObjectHandle> fonts;
    std::map<QPDFObjGen, int> seen_streams;

    QPDFObjectHandle resources = page.getKey("/Resources");
    if (!resources.isDictionary()) {
        QPDFObjectHandle parent = page.getKey("/Parent");
        for (int depth = 0; depth < 32 && parent.isDictionary() && !resources.isDictionary();
             ++depth) {
            resources = parent.getKey("/Resources");
            parent = parent.getKey("/Parent");
        }
    }
    collect_resource_fonts(resources, 0, seen_resources, seen_fonts, expanded_type3, seen_streams,
                           fonts);

    QPDFObjectHandle annots = page.getKey("/Annots");
    if (annots.isArray()) {
        const int annot_count = annots.getArrayNItems();
        for (int i = 0; i < annot_count; ++i) {
            QPDFObjectHandle annot = annots.getArrayItem(i);
            if (!annot.isDictionary()) continue;
            QPDFObjectHandle ap = annot.getKey("/AP");
            if (!ap.isDictionary()) continue;
            for (auto const& key : ap.getKeys()) {
                QPDFObjectHandle appearance = ap.getKey(key);
                if (appearance.isStream()) {
                    collect_resource_fonts(appearance.getDict().getKey("/Resources"), 0,
                                           seen_resources, seen_fonts, expanded_type3, seen_streams,
                                           fonts);
                } else if (appearance.isDictionary()) {
                    for (auto const& state_key : appearance.getKeys()) {
                        QPDFObjectHandle state_stream = appearance.getKey(state_key);
                        if (!state_stream.isStream()) continue;
                        collect_resource_fonts(state_stream.getDict().getKey("/Resources"), 0,
                                               seen_resources, seen_fonts, expanded_type3,
                                               seen_streams, fonts);
                    }
                }
            }
        }
    }
    return fonts;
}

static std::string build_tounicode_cmap(std::map<uint32_t, std::vector<uint32_t>> const& mapping,
                                        bool cid) {
    std::string out;
    out += "/CIDInit /ProcSet findresource begin\n";
    out += "12 dict begin\n";
    out += "begincmap\n";
    out += "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n";
    out += "/CMapName /Adobe-Identity-UCS def\n";
    out += "/CMapType 2 def\n";
    out += "1 begincodespacerange\n";
    out += cid ? "<0000> <FFFF>\n" : "<00> <FF>\n";
    out += "endcodespacerange\n";

    size_t remaining = mapping.size();
    auto it = mapping.begin();
    while (remaining > 0) {
        size_t chunk = remaining > 100 ? 100 : remaining;
        out += std::to_string(chunk) + " beginbfchar\n";
        for (size_t i = 0; i < chunk; ++i, ++it) {
            char code[16];
            if (cid) {
                std::snprintf(code, sizeof(code), "%04X", it->first);
            } else {
                std::snprintf(code, sizeof(code), "%02X", it->first);
            }
            out += "<";
            out += code;
            out += "> <";
            out += pdf_utf16be_hex(it->second);
            out += ">\n";
        }
        out += "endbfchar\n";
        remaining -= chunk;
    }

    out += "endcmap\n";
    out += "CMapName currentdict /CMap defineresource pop\n";
    out += "end\n";
    out += "end\n";
    return out;
}

static bool pdf_width_from_glyph(FT_Face face, FT_UInt gid, int& out_width) {
    if (!face || gid == 0 || face->units_per_EM == 0) return false;
    FT_Fixed advance = 0;
    if (FT_Get_Advance(face, gid, FT_LOAD_NO_SCALE, &advance) != 0) return false;
    const long long units = face->units_per_EM;
    out_width = static_cast<int>((static_cast<long long>(advance) * 1000 + units / 2) / units);
    return true;
}

// A /ToUnicode CMap counts as present only when it actually maps a code. Some
// producers emit the boilerplate prologue with no bfchar/bfrange entries.
static bool cmapSectionHasMapping(std::string const& body) {
    int hexStrings = 0;
    size_t open = 0;
    while ((open = body.find('<', open)) != std::string::npos) {
        const size_t close = body.find('>', open + 1);
        if (close == std::string::npos) break;
        bool non_empty = false;
        for (size_t i = open + 1; i < close; ++i) {
            if (!std::isspace(static_cast<unsigned char>(body[i]))) {
                non_empty = true;
                break;
            }
        }
        if (non_empty) ++hexStrings;
        open = close + 1;
    }
    return hexStrings >= 2;
}

static std::string stripCmapComments(std::string const& text) {
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        if (text[i] == '%') {
            const size_t eol = text.find_first_of("\r\n", i + 1);
            if (eol == std::string::npos) break;
            i = eol;
            continue;
        }
        out.push_back(text[i]);
        ++i;
    }
    return out;
}

class BoundedFontPipeline final : public Pipeline {
   public:
    BoundedFontPipeline(std::string& out, size_t limit)
        : Pipeline("jpdfium-font-limit", nullptr), out_(out), limit_(limit) {}

    void write(unsigned char const* data, size_t len) override {
        if (overflow_) return;
        if (len > limit_ - out_.size()) {
            overflow_ = true;
            out_.clear();
            throw std::length_error("font stream exceeds limit");
        }
        out_.append(reinterpret_cast<char const*>(data), len);
    }

    void finish() override {}
    bool overflow() const {
        return overflow_;
    }

   private:
    std::string& out_;
    size_t limit_;
    bool overflow_ = false;
};

static bool readFontStreamBounded(QPDFObjectHandle stream, size_t maxBytes, std::string& out) {
    out.clear();
    if (!stream.isStream()) return false;
    try {
        BoundedFontPipeline pipeline(out, maxBytes);
        return stream.pipeStreamData(&pipeline, nullptr, 0, qpdf_dl_generalized, true, false) &&
               !pipeline.overflow();
    } catch (...) {
        out.clear();
        return false;
    }
}

constexpr size_t kMaxFontProgramBytes = size_t{64} * size_t{1024} * size_t{1024};
constexpr size_t kMaxToUnicodeBytes = size_t{8} * size_t{1024} * size_t{1024};
constexpr size_t kMaxCidToGidMapBytes = size_t{256} * size_t{1024};

static bool cmapInheritsMappings(std::string const& rawText) {
    const std::string text = stripCmapComments(rawText);
    size_t pos = 0;
    while ((pos = text.find("usecmap", pos)) != std::string::npos) {
        const bool leftOk = pos == 0 || !std::isalnum(static_cast<unsigned char>(text[pos - 1]));
        const size_t after = pos + 7;
        const bool rightOk =
            after >= text.size() || !std::isalnum(static_cast<unsigned char>(text[after]));
        if (leftOk && rightOk) return true;
        pos = after;
    }
    return false;
}

static bool cmapHasMappings(std::string const& rawText) {
    const std::string text = stripCmapComments(rawText);
    for (auto const& section :
         {std::pair<char const*, char const*>("beginbfchar", "endbfchar"),
          std::pair<char const*, char const*>("beginbfrange", "endbfrange")}) {
        // Scan every section, not just the first: a leading empty block must
        // not hide later mappings of the same kind.
        size_t search = 0;
        while ((search = text.find(section.first, search)) != std::string::npos) {
            const size_t begin = search;
            const size_t end = text.find(section.second, begin);
            if (end == std::string::npos) break;
            if (cmapSectionHasMapping(text.substr(begin, end - begin))) return true;
            search = end + std::strlen(section.second);
        }
    }
    return false;
}

struct FontNormalizeState {
    int32_t fonts_processed = 0;
    int32_t tuc_fixed = 0;
    int32_t w_fixed = 0;
    int32_t type1_converted = 0;
    int32_t resubset = 0;
    bool changed = false;
};

static bool isCidKeyedFace(FT_Face face) {
    if (!face) return false;
    if (FT_IS_CID_KEYED(face)) return true;
    // SFNT-wrapped CFF in /CIDFontType0 keeps FT_IS_CID_KEYED false; ask
    // FreeType about the internal CID data instead.
    FT_Bool internal = 0;
    return FT_Get_CID_Is_Internally_CID_Keyed(face, &internal) == 0 && internal != 0;
}

// Synthesize a missing or boilerplate-only /ToUnicode CMap from the resolved
// glyph-to-Unicode mapping when the mapping is unambiguous.
static void repair_font_tounicode(QPDF& pdf, QPDFObjectHandle& font, FT_Face face, bool cid,
                                  QPDFObjectHandle& cid_to_gid, bool cid_identity,
                                  std::map<uint32_t, uint32_t> const& gid_to_cid,
                                  std::map<uint32_t, uint32_t> const& gid_to_unicode,
                                  std::set<uint32_t> const& ambiguous_gids, bool simple_any_gid,
                                  std::vector<SimpleGlyph> const& simple_glyphs,
                                  FontNormalizeState& state) {
    bool has_tounicode = false;
    QPDFObjectHandle to_unicode = font.getKey("/ToUnicode");
    if (to_unicode.isStream()) {
        if (to_unicode.getDict().hasKey("/UseCMap")) {
            has_tounicode = true;
        } else {
            std::string cmap;
            if (readFontStreamBounded(to_unicode, kMaxToUnicodeBytes, cmap) && !cmap.empty()) {
                has_tounicode = cmapInheritsMappings(cmap) || cmapHasMappings(cmap);
            }
        }
    }
    if (has_tounicode) return;

    auto reverse_cid_unicode = [&](uint32_t gid) -> uint32_t {
        if (ambiguous_gids.contains(gid)) return unicodeFromGlyphNameOnly(face, gid);
        auto found = gid_to_unicode.find(gid);
        return found != gid_to_unicode.end() ? found->second : 0;
    };

    std::map<uint32_t, std::vector<uint32_t>> code_to_unicode;
    if (cid) {
        if (cid_to_gid.isStream()) {
            std::string map;
            if (readFontStreamBounded(cid_to_gid, kMaxCidToGidMapBytes, map)) {
                const auto* bytes = reinterpret_cast<const uint8_t*>(map.data());
                const size_t entries = map.size() / 2;
                for (size_t c = 0; c < entries && c <= 0xFFFF; ++c) {
                    const uint32_t g =
                        (static_cast<uint32_t>(bytes[2 * c]) << 8) | bytes[2 * c + 1];
                    uint32_t unicode = reverse_cid_unicode(g);
                    if (unicode)
                        code_to_unicode.emplace(static_cast<uint32_t>(c),
                                                std::vector<uint32_t>{unicode});
                }
            }
        } else if (cid_identity) {
            if (isCidKeyedFace(face)) {
                for (auto const& entry : gid_to_cid) {
                    uint32_t unicode = reverse_cid_unicode(entry.first);
                    if (unicode)
                        code_to_unicode.emplace(entry.second, std::vector<uint32_t>{unicode});
                }
            } else {
                for (auto const& entry : gid_to_unicode) {
                    if (entry.first > 0xFFFF) continue;
                    // For ambiguous GIDs resolve through the glyph name rather
                    // than trusting whichever cmap entry happened to be first.
                    const uint32_t unicode = reverse_cid_unicode(entry.first);
                    if (unicode)
                        code_to_unicode.emplace(entry.first, std::vector<uint32_t>{unicode});
                }
            }
        }
    } else if (simple_any_gid) {
        // Only synthesize when the encoding actually resolves glyphs;
        // never fall back to raw code == glyph id for simple fonts.
        for (uint32_t code = 0; code <= 0xFF; ++code) {
            uint32_t gid = simple_glyphs[code].gid;
            std::vector<uint32_t> sequence;
            // The PDF encoding is authoritative. Prefer the Unicode scalar it
            // resolved (e.g. /uni03A9 or WinAnsi 0xA0) before consulting the
            // embedded program name, which may map Omega to U+2126 or the
            // nonbreaking-space glyph to ASCII space.
            if (simple_glyphs[code].unicode != 0) {
                sequence.push_back(simple_glyphs[code].unicode);
            } else if (gid != 0 && FT_HAS_GLYPH_NAMES(face)) {
                char glyph_name[256];
                if (FT_Get_Glyph_Name(face, gid, glyph_name, sizeof(glyph_name)) == 0 &&
                    glyph_name[0])
                    sequence = unicodeSequenceForGlyphName(glyph_name);
            }
            if (!sequence.empty()) code_to_unicode.emplace(code, std::move(sequence));
        }
    }

    if (!code_to_unicode.empty()) {
        font.replaceKey("/ToUnicode", QPDFObjectHandle::newStream(
                                          &pdf, build_tounicode_cmap(code_to_unicode, cid)));
        ++state.tuc_fixed;
        state.changed = true;
    }
}

// Recompute and repair /Widths on a simple (8-bit) font from FreeType glyph advances,
// preserving existing producer widths for unmapped codes in subsetted faces.
static void repair_simple_font_widths(QPDFObjectHandle& target, FT_Face face,
                                      SimpleEncoding const& simple_encoding, bool simple_any_gid,
                                      std::vector<SimpleGlyph> const& simple_glyphs,
                                      FontNormalizeState& state) {
    if (simple_encoding.unsupportedEncoding || !simple_any_gid) return;
    int first_char = 0;
    int last_char = 255;
    QPDFObjectHandle existing_first = target.getKey("/FirstChar");
    QPDFObjectHandle existing_last = target.getKey("/LastChar");
    if (existing_first.isInteger()) {
        long long value = std::clamp(existing_first.getIntValue(), 0LL, 255LL);
        first_char = static_cast<int>(value);
    }
    if (existing_last.isInteger()) {
        long long value =
            std::clamp(existing_last.getIntValue(), static_cast<long long>(first_char), 255LL);
        last_char = static_cast<int>(value);
    }

    std::vector<QPDFObjectHandle> width_objects;
    std::vector<int> resolved_widths;
    std::vector<bool> resolved_codes;
    width_objects.reserve(static_cast<size_t>(last_char - first_char + 1));
    resolved_widths.reserve(static_cast<size_t>(last_char - first_char + 1));
    resolved_codes.reserve(static_cast<size_t>(last_char - first_char + 1));
    bool any_resolved = false;
    QPDFObjectHandle existing_widths = target.getKey("/Widths");
    const bool has_widths_array = existing_widths.isArray();
    QPDFObjectHandle missing_width = target.getKey("/FontDescriptor").getKey("/MissingWidth");
    if (!missing_width.isNumber()) missing_width = QPDFObjectHandle::newInteger(0);
    for (int code = first_char; code <= last_char; ++code) {
        int width = 0;
        if (simple_glyphs[code].gid != 0 &&
            pdf_width_from_glyph(face, simple_glyphs[code].gid, width)) {
            any_resolved = true;
            width_objects.push_back(QPDFObjectHandle::newInteger(width));
            resolved_widths.push_back(width);
            resolved_codes.push_back(true);
            continue;
        }
        // A re-subset face no longer maps codes whose glyphs were dropped.
        // Preserve the producer's exact width for unresolved codes; fall back
        // to /MissingWidth only when a short /Widths array is already present.
        QPDFObjectHandle preserved =
            has_widths_array ? missing_width : QPDFObjectHandle::newInteger(0);
        if (has_widths_array) {
            const int index = code - first_char;
            if (index >= 0 && index < existing_widths.getArrayNItems()) {
                QPDFObjectHandle item = existing_widths.getArrayItem(index);
                if (item.isNumber()) preserved = item;
            }
        }
        width_objects.push_back(preserved);
        resolved_widths.push_back(0);
        resolved_codes.push_back(false);
    }

    bool differs = !has_widths_array ||
                   existing_widths.getArrayNItems() != static_cast<int>(width_objects.size());
    if (!differs) {
        for (size_t i = 0; i < resolved_widths.size(); ++i) {
            if (!resolved_codes[i]) continue;
            // Accept real-valued widths within one PDF glyph unit of FreeType's rounded advance.
            QPDFObjectHandle item = existing_widths.getArrayItem(static_cast<int>(i));
            if (!item.isNumber() || std::abs(item.getNumericValue() - resolved_widths[i]) > 1.0) {
                differs = true;
                break;
            }
        }
    }

    if (differs && any_resolved) {
        QPDFObjectHandle array = QPDFObjectHandle::newArray();
        for (auto const& width : width_objects) array.appendItem(width);
        target.replaceKey("/FirstChar", QPDFObjectHandle::newInteger(first_char));
        target.replaceKey("/LastChar", QPDFObjectHandle::newInteger(last_char));
        target.replaceKey("/Widths", array);
        ++state.w_fixed;
        state.changed = true;
    }
}

// Synthesize a missing /W array on a horizontal CIDFont from FreeType glyph advances.
static void repair_cid_font_widths(QPDFObjectHandle& font, QPDFObjectHandle& target, FT_Face face,
                                   QPDFObjectHandle& cid_to_gid, bool cid_identity,
                                   std::map<uint32_t, uint32_t> const& gid_to_cid,
                                   FontNormalizeState& state) {
    // Vertical writing uses /DW2 and /W2, not horizontal /W.
    if (font.getKey("/Encoding").isNameAndEquals("/Identity-V")) return;
    QPDFObjectHandle existing_w = target.getKey("/W");
    if (existing_w.isArray() && existing_w.getArrayNItems() > 0) return;

    QPDFObjectHandle dw = target.getKey("/DW");
    const double default_dw = dw.isNumber() ? dw.getNumericValue() : 1000.0;
    auto differs_from_dw = [default_dw](int width) {
        return std::abs(static_cast<double>(width) - default_dw) > 1e-6;
    };
    // /W is keyed by CID, not GID.
    std::map<uint32_t, int> cid_to_width;
    if (cid_to_gid.isStream()) {
        std::string map;
        if (readFontStreamBounded(cid_to_gid, kMaxCidToGidMapBytes, map)) {
            const auto* bytes = reinterpret_cast<const uint8_t*>(map.data());
            const size_t entries = map.size() / 2;
            for (size_t c = 0; c < entries && c <= 0xFFFF; ++c) {
                const uint32_t gid = (static_cast<uint32_t>(bytes[2 * c]) << 8) | bytes[2 * c + 1];
                if (gid == 0) continue;
                int width = 0;
                if (pdf_width_from_glyph(face, gid, width) && width >= 0 && differs_from_dw(width))
                    cid_to_width[static_cast<uint32_t>(c)] = width;
            }
        }
    } else if (cid_identity) {
        if (isCidKeyedFace(face)) {
            for (auto const& entry : gid_to_cid) {
                int width = 0;
                // Raw CID-keyed CFF faces make FT_Get_Advance interpret the
                // glyph argument as a CID; SFNT-wrapped CFF uses glyph index.
                const FT_UInt adv_arg = FT_IS_CID_KEYED(face) ? static_cast<FT_UInt>(entry.second)
                                                              : static_cast<FT_UInt>(entry.first);
                if (pdf_width_from_glyph(face, adv_arg, width) && width >= 0 &&
                    differs_from_dw(width))
                    cid_to_width[entry.second] = width;
            }
        } else {
            const int max_gid = static_cast<int>(
                std::min<FT_Long>(face->num_glyphs - 1, static_cast<FT_Long>(65535)));
            for (int gid = 1; gid <= max_gid; ++gid) {
                int width = 0;
                if (pdf_width_from_glyph(face, (FT_UInt)gid, width) && width >= 0 &&
                    differs_from_dw(width))
                    cid_to_width[static_cast<uint32_t>(gid)] = width;
            }
        }
    }

    if (cid_to_width.empty()) return;
    std::vector<std::pair<uint32_t, int>> entries(cid_to_width.begin(), cid_to_width.end());
    QPDFObjectHandle widths = QPDFObjectHandle::newArray();
    size_t i = 0;
    while (i < entries.size()) {
        size_t j = i + 1;
        bool same_width = true;
        while (j < entries.size() && entries[j].first == entries[j - 1].first + 1) {
            if (entries[j].second != entries[i].second) same_width = false;
            ++j;
        }
        if (j - i >= 2 && same_width) {
            widths.appendItem(QPDFObjectHandle::newInteger(entries[i].first));
            widths.appendItem(QPDFObjectHandle::newInteger(entries[j - 1].first));
            widths.appendItem(QPDFObjectHandle::newInteger(entries[i].second));
        } else {
            widths.appendItem(QPDFObjectHandle::newInteger(entries[i].first));
            QPDFObjectHandle run = QPDFObjectHandle::newArray();
            for (size_t k = i; k < j; ++k)
                run.appendItem(QPDFObjectHandle::newInteger(entries[k].second));
            widths.appendItem(run);
        }
        i = j;
    }
    if (widths.getArrayNItems() > 0) {
        target.replaceKey("/W", widths);
        ++state.w_fixed;
        state.changed = true;
    }
}

// Normalize a single PDF font dictionary across ToUnicode, widths, CFF packaging, and subsetting.
static void process_font(QPDF& pdf, QPDFObjectHandle font, bool do_fix_tounicode,
                         bool do_repair_widths, FontNormalizeState& state) {
    QPDFObjectHandle subtype = font.getKey("/Subtype");
    if (!subtype.isName()) return;
    const std::string subtype_name = subtype.getName();
    const bool cid = subtype_name == "/Type0";
    if (!cid && subtype_name != "/TrueType" && subtype_name != "/Type1" &&
        subtype_name != "/MMType1")
        return;  // Type3 and anything unknown is left untouched.

    QPDFObjectHandle target = font;
    if (cid) {
        QPDFObjectHandle descendants = font.getKey("/DescendantFonts");
        if (!descendants.isArray() || descendants.getArrayNItems() < 1) return;
        target = descendants.getArrayItem(0);
        if (!target.isDictionary()) return;
        // Only Identity-H/V uses two-byte Identity CIDs. A predefined or
        // embedded CMap changes the byte-to-CID mapping, so never assume
        // identity for those fonts.
        QPDFObjectHandle cid_encoding = font.getKey("/Encoding");
        if (!cid_encoding.isName() || (!cid_encoding.isNameAndEquals("/Identity-H") &&
                                       !cid_encoding.isNameAndEquals("/Identity-V")))
            return;
    }

    QPDFObjectHandle descriptor = target.getKey("/FontDescriptor");
    if (!descriptor.isDictionary()) return;

    QPDFObjectHandle stream;
    for (char const* key : {"/FontFile2", "/FontFile3", "/FontFile"}) {
        QPDFObjectHandle candidate = descriptor.getKey(key);
        if (candidate.isStream()) {
            stream = candidate;
            break;
        }
    }
    if (!stream.isStream()) return;  // not embedded: PdfFontEmbedder handles that case

    std::string data;
    if (!readFontStreamBounded(stream, kMaxFontProgramBytes, data) || data.empty()) return;

    ensure_freetype_init();
    if (!ft_lib) return;
    const FT_Long face_index = 0;
    FT_Face raw = nullptr;
    if (FT_New_Memory_Face(ft_lib, reinterpret_cast<const FT_Byte*>(data.data()),
                           static_cast<FT_Long>(data.size()), face_index, &raw) != 0 ||
        !raw)
        return;
    std::unique_ptr<FT_FaceRec, decltype(&FT_Done_Face)> face(raw, FT_Done_Face);
    if (face->num_glyphs <= 0) return;
    ++state.fonts_processed;

    const bool has_unicode_charmap = FT_Select_Charmap(face.get(), FT_ENCODING_UNICODE) == 0;
    std::map<uint32_t, uint32_t> gid_to_unicode;
    std::set<uint32_t> ambiguous_gids;
    auto is_intended_alias = [](uint32_t a, uint32_t b) {
        return (a == 0x20 && b == 0xA0) || (a == 0xA0 && b == 0x20) || (a == 0x2D && b == 0xAD) ||
               (a == 0xAD && b == 0x2D);
    };
    if (has_unicode_charmap) {
        FT_UInt gid = 0;
        FT_ULong codepoint = FT_Get_First_Char(face.get(), &gid);
        while (gid != 0) {
            uint32_t unicode = static_cast<uint32_t>(codepoint);
            auto [it, inserted] = gid_to_unicode.emplace(static_cast<uint32_t>(gid), unicode);
            if (!inserted && it->second != unicode && !is_intended_alias(it->second, unicode))
                ambiguous_gids.insert(static_cast<uint32_t>(gid));
            codepoint = FT_Get_Next_Char(face.get(), codepoint, &gid);
        }
    }

    // Verify how CIDs map to glyphs before trusting CID == GID.
    QPDFObjectHandle cid_to_gid;
    bool cid_identity = false;
    std::map<uint32_t, uint32_t> gid_to_cid;
    if (cid) {
        QPDFObjectHandle cid_subtype = target.getKey("/Subtype");
        cid_to_gid = target.getKey("/CIDToGIDMap");
        if (cid_to_gid.isStream()) {
            // Explicit mapping stream; decoded by the ToUnicode/width helpers.
        } else if (cid_to_gid.isNull() || cid_to_gid.isNameAndEquals("/Identity")) {
            if (isCidKeyedFace(face.get())) {
                if (!cid_subtype.isNameAndEquals("/CIDFontType0")) return;
                for (FT_UInt gid = 0; gid < static_cast<FT_UInt>(face->num_glyphs); ++gid) {
                    FT_UInt cid_value = 0;
                    if (FT_Get_CID_From_Glyph_Index(face.get(), gid, &cid_value) == 0 &&
                        cid_value <= 0xFFFF)
                        gid_to_cid[static_cast<uint32_t>(gid)] = static_cast<uint32_t>(cid_value);
                }
                cid_identity = true;
            } else {
                if (!cid_subtype.isNameAndEquals("/CIDFontType2")) return;
                cid_identity = true;
            }
        } else {
            return;  // Unsupported /CIDToGIDMap value.
        }
    }

    const char* font_format = FT_Get_Font_Format(face.get());
    const bool is_type1_family = subtype_name == "/Type1" || subtype_name == "/MMType1" ||
                                 (font_format && (std::strcmp(font_format, "Type 1") == 0 ||
                                                  std::strcmp(font_format, "CFF") == 0));

    SimpleEncoding simple_encoding;
    std::vector<SimpleGlyph> simple_glyphs;
    bool simple_any_gid = false;
    if (!cid) {
        simple_encoding = parseSimpleEncoding(font, descriptor);
        if (!simple_encoding.unsupportedEncoding) {
            simple_glyphs = resolveSimpleChars(face.get(), has_unicode_charmap, gid_to_unicode,
                                               simple_encoding, is_type1_family);
            for (auto const& glyph : simple_glyphs) {
                if (glyph.gid != 0) {
                    simple_any_gid = true;
                    break;
                }
            }
        }
    }

    if (do_fix_tounicode) {
        repair_font_tounicode(pdf, font, face.get(), cid, cid_to_gid, cid_identity, gid_to_cid,
                              gid_to_unicode, ambiguous_gids, simple_any_gid, simple_glyphs, state);
    }
    if (do_repair_widths && face->units_per_EM > 0) {
        if (!cid) {
            repair_simple_font_widths(target, face.get(), simple_encoding, simple_any_gid,
                                      simple_glyphs, state);
        } else {
            repair_cid_font_widths(font, target, face.get(), cid_to_gid, cid_identity, gid_to_cid,
                                   state);
        }
    }
}

static int32_t font_normalize_qpdf(DocWrapper* w, int32_t page_index, bool do_fix_tounicode,
                                   bool do_repair_widths, int32_t* fonts_processed,
                                   int32_t* tuc_fixed, int32_t* w_fixed, int32_t* type1_converted,
                                   int32_t* resubset, char** result_json) {
    if (!w || !w->core || !w->core->doc || !fonts_processed || !tuc_fixed || !w_fixed ||
        !type1_converted || !resubset)
        return JPDFIUM_ERR_INVALID;
    *fonts_processed = 0;
    *tuc_fixed = 0;
    *w_fixed = 0;
    *type1_converted = 0;
    *resubset = 0;

    const int page_count = FPDF_GetPageCount(w->core->doc);
    if (page_index < -1 || page_index >= page_count) return JPDFIUM_ERR_INVALID;

    std::vector<uint8_t> pdf_bytes;
    if (int32_t rc = qpdf_save_fpdf(w->core->doc, pdf_bytes); rc != JPDFIUM_OK) return rc;

    try {
        QPDF pdf;
        pdf.setSuppressWarnings(true);
        pdf.setAttemptRecovery(true);
        pdf.processMemoryFile("font_normalize", reinterpret_cast<const char*>(pdf_bytes.data()),
                              pdf_bytes.size());

        std::vector<QPDFObjectHandle> pages = pdf.getAllPages();
        if (page_index >= static_cast<int>(pages.size())) return JPDFIUM_ERR_INVALID;

        FontNormalizeState state;

        // page_index == -1 means every page in one qpdf pass. Shared resources
        // and fonts are visited once, and the document is written back once.
        if (page_index == -1) {
            std::map<QPDFObjGen, int> seen_resources;
            std::set<QPDFObjGen> seen_fonts;
            std::map<QPDFObjGen, int> expanded_type3;
            for (auto& page : pages) {
                std::vector<QPDFObjectHandle> fonts =
                    collect_page_fonts(page, seen_resources, seen_fonts, expanded_type3);
                for (auto& font : fonts) {
                    try {
                        process_font(pdf, font, do_fix_tounicode, do_repair_widths, state);
                    } catch (...) {
                        // One malformed font must not abort the rest of the document.
                    }
                }
            }
            // AcroForm default resources can carry fonts used by form fields
            // that never appear in a page's /Resources.
            std::vector<QPDFObjectHandle> form_fonts;
            std::map<QPDFObjGen, int> form_streams;
            collect_resource_fonts(pdf.getRoot().getKey("/AcroForm").getKey("/DR"), 0,
                                   seen_resources, seen_fonts, expanded_type3, form_streams,
                                   form_fonts);
            for (auto& font : form_fonts) {
                try {
                    process_font(pdf, font, do_fix_tounicode, do_repair_widths, state);
                } catch (...) {
                    // One malformed font must not abort the rest of the document.
                }
            }
        } else {
            std::map<QPDFObjGen, int> seen_resources;
            std::set<QPDFObjGen> seen_fonts;
            std::map<QPDFObjGen, int> expanded_type3;
            std::vector<QPDFObjectHandle> fonts =
                collect_page_fonts(pages[page_index], seen_resources, seen_fonts, expanded_type3);
            for (auto& font : fonts) {
                try {
                    process_font(pdf, font, do_fix_tounicode, do_repair_widths, state);
                } catch (...) {
                    // One malformed font must not abort the rest of the page.
                }
            }
        }

        *fonts_processed = state.fonts_processed;
        *tuc_fixed = state.tuc_fixed;
        *w_fixed = state.w_fixed;
        *type1_converted = state.type1_converted;
        *resubset = state.resubset;

        // Reserve the caller-visible result before the destructive reload.
        std::unique_ptr<char, decltype(&std::free)> report(nullptr, &std::free);
        if (result_json) {
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "{\"fonts_processed\":%d,\"tounicode_fixed\":%d,"
                          "\"widths_repaired\":%d,\"type1_converted\":%d,\"resubset\":%d}",
                          *fonts_processed, *tuc_fixed, *w_fixed, *type1_converted, *resubset);
            report.reset(strdup(buf));
            if (!report) return JPDFIUM_ERR_NATIVE;
        }
        if (state.changed) {
            const int32_t reload = docwrapper_reload(w, qpdf_write(pdf));
            if (reload != JPDFIUM_OK) return reload;
        }
        if (result_json) *result_json = report.release();
        return JPDFIUM_OK;
    } catch (QPDFExc const& e) {
        return e.getErrorCode() == qpdf_e_password ? JPDFIUM_ERR_PASSWORD : JPDFIUM_ERR_INVALID;
    } catch (std::exception&) {
        return JPDFIUM_ERR_INVALID;
    }
}

#endif  // JPDFIUM_HAS_QPDF

int32_t jpdfium_font_fix_tounicode(int64_t doc, int32_t page_index, int32_t* fonts_fixed) {
    try {
        int32_t ignored = 0;
        int32_t* fixed = fonts_fixed ? fonts_fixed : &ignored;
        *fixed = 0;
        DocWrapper* w = decodeDoc(doc);
        if (!w || !w->core || !w->core->doc) return JPDFIUM_ERR_INVALID;
#ifdef JPDFIUM_HAS_QPDF
        int32_t processed = 0;
        int32_t widths = 0;
        int32_t type1 = 0;
        int32_t resubset = 0;
        return font_normalize_qpdf(w, page_index, true, false, &processed, fixed, &widths, &type1,
                                   &resubset, nullptr);
#else
        (void)page_index;
        return JPDFIUM_ERR_NOT_FOUND;
#endif
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_font_repair_widths(int64_t doc, int32_t page_index, int32_t* fonts_fixed) {
    try {
        int32_t ignored = 0;
        int32_t* fixed = fonts_fixed ? fonts_fixed : &ignored;
        *fixed = 0;
        DocWrapper* w = decodeDoc(doc);
        if (!w || !w->core || !w->core->doc) return JPDFIUM_ERR_INVALID;
#ifdef JPDFIUM_HAS_QPDF
        int32_t processed = 0;
        int32_t tounicode = 0;
        int32_t type1 = 0;
        int32_t resubset = 0;
        return font_normalize_qpdf(w, page_index, false, true, &processed, &tounicode, fixed,
                                   &type1, &resubset, nullptr);
#else
        (void)page_index;
        return JPDFIUM_ERR_NOT_FOUND;
#endif
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_font_normalize_page(int64_t doc, int32_t page_index, char** json) {
    try {
        if (!json) return JPDFIUM_ERR_INVALID;
        *json = nullptr;

        DocWrapper* w = decodeDoc(doc);
        if (!w || !w->core || !w->core->doc) return JPDFIUM_ERR_INVALID;

        int32_t processed = 0, tuc_fixed = 0, w_fixed = 0;
        int32_t type1_converted = 0, resubset = 0;
#ifdef JPDFIUM_HAS_QPDF
        return font_normalize_qpdf(w, page_index, true, true, &processed, &tuc_fixed, &w_fixed,
                                   &type1_converted, &resubset, json);
#else
        (void)page_index;
        return JPDFIUM_ERR_NOT_FOUND;
#endif

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_font_subset(const uint8_t* font_data, int64_t font_len, const uint32_t* codepoints,
                            int32_t num_codepoints, int32_t retain_gids, uint8_t** out_data,
                            int64_t* out_len) {
    return jpdfium_rust_font_subset(font_data, font_len, codepoints, num_codepoints, retain_gids,
                                    out_data, out_len);
}

#else  // !FREETYPE || !HARFBUZZ

int32_t jpdfium_font_get_data(int64_t, int32_t, uint8_t** data, int64_t* len) {
    if (data) *data = nullptr;
    if (len) *len = 0;
    return JPDFIUM_ERR_NOT_FOUND;
}
int32_t jpdfium_font_classify(const uint8_t*, int64_t, char** json) {
    if (json) *json = strdup("{\"type\":\"unknown\",\"error\":\"FreeType not available\"}");
    return JPDFIUM_ERR_NOT_FOUND;
}
int32_t jpdfium_font_covers_text(const uint8_t*, int64_t, const int32_t*, int32_t, uint8_t*) {
    return JPDFIUM_ERR_NOT_FOUND;
}
int32_t jpdfium_text_shape(const uint8_t*, int64_t, const char*, float, char** json) {
    if (json) *json = nullptr;
    return JPDFIUM_ERR_NOT_FOUND;
}
int32_t jpdfium_font_fix_tounicode(int64_t, int32_t, int32_t* f) {
    if (f) *f = 0;
    return JPDFIUM_ERR_NOT_FOUND;
}
int32_t jpdfium_font_repair_widths(int64_t, int32_t, int32_t* f) {
    if (f) *f = 0;
    return JPDFIUM_ERR_NOT_FOUND;
}
int32_t jpdfium_font_normalize_page(int64_t, int32_t, char** json) {
    if (json) *json = strdup("{\"error\":\"FreeType/HarfBuzz not available\"}");
    return JPDFIUM_ERR_NOT_FOUND;
}
int32_t jpdfium_font_subset(const uint8_t*, int64_t, const uint32_t*, int32_t, int32_t,
                            uint8_t** out, int64_t* len) {
    if (out) *out = nullptr;
    if (len) *len = 0;
    return JPDFIUM_ERR_NOT_FOUND;
}

#endif  // JPDFIUM_HAS_FREETYPE && JPDFIUM_HAS_HARFBUZZ

// Glyph-Level Redaction

#if defined(JPDFIUM_HAS_HARFBUZZ) && defined(JPDFIUM_HAS_ICU)

#include <unicode/ubidi.h>
#include <unicode/unistr.h>

int32_t jpdfium_redact_glyph_aware(int64_t page, const char** words, int32_t word_count,
                                   uint32_t argb, float padding, uint32_t flags,
                                   int32_t* match_count, char** result_json) {
    try {
        if (!words || word_count <= 0 || !match_count || !result_json) return JPDFIUM_ERR_INVALID;

        // Real implementation pipeline:
        // 1. Extract text with FPDFText_GetCharBox() for per-character bounding boxes
        // 2. If JPDFIUM_GLYPH_LIGATURE_AWARE: use shaped clusters for cluster mapping
        // 3. If JPDFIUM_GLYPH_BIDI_AWARE: ICU BiDi for visual order resolution
        // 4. If JPDFIUM_GLYPH_GRAPHEME_SAFE: grapheme cluster boundaries
        // 5. Match words against extracted text
        // 6. Compute precise redact rectangles from glyph advances
        // 7. If JPDFIUM_GLYPH_REMOVE_STREAM: qpdf structural content removal
        // 8. Paint filled rectangles

        (void)page;
        (void)argb;
        (void)padding;
        (void)flags;
        *match_count = 0;
        *result_json = strdup("[]");
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

#else

int32_t jpdfium_redact_glyph_aware(int64_t, const char**, int32_t, uint32_t, float, uint32_t,
                                   int32_t* match_count, char** result_json) {
    if (match_count) *match_count = 0;
    if (result_json) *result_json = strdup("[]");
    return JPDFIUM_ERR_NOT_FOUND;
}

#endif

// XMP Metadata Redaction + Font Strip - qpdf

#ifdef JPDFIUM_HAS_QPDF

#include <qpdf/Buffer.hh>
#include <qpdf/Pipeline.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFExc.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFWriter.hh>

#include "jpdfium_qpdf_writer_lock.h"

// Save an FPDF_DOCUMENT to a byte vector. Returns JPDFIUM_ERR_TOO_LARGE when the
// output would pass kMaxInMemorySaveBytes, JPDFIUM_ERR_IO for any other failure.
static int32_t qpdf_save_fpdf(FPDF_DOCUMENT doc, std::vector<uint8_t>& out) {
    struct BufWriter : FPDF_FILEWRITE {
        std::vector<uint8_t>* buf = nullptr;
        bool overflowed = false;
        static int Write(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
            auto* bw = static_cast<BufWriter*>(self);
            if (!inMemorySaveFits(bw->buf->size(), size)) {
                bw->overflowed = true;
                return 0;
            }
            try {
                const auto* src = static_cast<const uint8_t*>(data);
                bw->buf->insert(bw->buf->end(), src, src + size);
                return 1;
            } catch (...) {
                return 0;  // never let exceptions cross the C callback
            }
        }
    } bw;
    bw.version = 1;
    bw.WriteBlock = BufWriter::Write;
    bw.buf = &out;
    const bool ok = FPDF_SaveAsCopy(doc, &bw, FPDF_NO_INCREMENTAL) != 0;
    if (bw.overflowed) return JPDFIUM_ERR_TOO_LARGE;
    return ok ? JPDFIUM_OK : JPDFIUM_ERR_IO;
}

// Write a QPDF document to a byte vector.
static std::vector<uint8_t> qpdf_write(QPDF& pdf) {
    QPDFWriter writer(pdf);
    writer.setOutputMemory();
    writer.setLinearization(false);
    writer.setCompressStreams(true);
    // Keep regenerated font streams PDF/A compliant: ISO 19005 6.1.7.1-2
    // requires an EOL before the endstream keyword.
    writer.setNewlineBeforeEndstream(true);
    jpdfium_qpdf_internal::WriterLock lock{-1};
    writer.write();
    std::shared_ptr<Buffer> buf = writer.getBufferSharedPointer();
    std::vector<uint8_t> result(buf->getSize());
    memcpy(result.data(), buf->getBuffer(), buf->getSize());
    return result;
}

// File-backed variants avoid materializing a document-sized byte vector for
// large PDFs. The input and output are temp files owned by the caller.
static std::filesystem::path utf8_to_path(const std::string& path) {
    return std::filesystem::path(
        std::u8string(reinterpret_cast<const char8_t*>(path.data()),
                      reinterpret_cast<const char8_t*>(path.data()) + path.size()));
}

static std::string path_to_utf8(const std::filesystem::path& path) {
#ifdef _WIN32
    const auto u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
#else
    return path.string();
#endif
}

struct TempPdfFile {
    std::string path;
    bool keep = false;
    bool owns = false;
    // NOLINTNEXTLINE(bugprone-exception-escape)
    ~TempPdfFile() {
        if (keep || !owns || path.empty()) return;
        std::error_code ec;
        std::filesystem::remove(utf8_to_path(path), ec);
    }
};

static std::string temp_pdf_path(const char* tag) {
    std::error_code ec;
    std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
    if (ec) dir = ".";
    // A process-local atomic counter prevents two threads from choosing the
    // same name. A per-process random nonce prevents collisions with stale
    // files left by a previous process or another process in the same /tmp.
    static std::atomic<uint64_t> sequence{0};
    static const uint64_t nonce = [] {
        std::random_device random;
        return (static_cast<uint64_t>(random()) << 32) ^ static_cast<uint64_t>(random());
    }();
    for (int attempt = 0; attempt < 100; ++attempt) {
        const uint64_t id = nonce ^ sequence.fetch_add(1, std::memory_order_relaxed);
        std::filesystem::path candidate =
            dir / (std::string("jpdfium-") + tag + "-" + std::to_string(id) + ".pdf");
        if (!std::filesystem::exists(candidate, ec)) return path_to_utf8(candidate);
    }
    return {};
}

static FILE* open_temp_pdf(const std::string& path) {
#ifdef _WIN32
    const std::wstring wide = utf8_to_path(path).wstring();
    const int fd =
        _wopen(wide.c_str(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY, _S_IREAD | _S_IWRITE);
    if (fd < 0) return nullptr;
    FILE* f = _fdopen(fd, "wb");
    if (!f) {
        _close(fd);
        std::error_code ec;
        std::filesystem::remove(utf8_to_path(path), ec);
    }
    return f;
#else
    const int fd = open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) return nullptr;
    FILE* f = fdopen(fd, "wb");
    if (!f) {
        ::close(fd);
        std::error_code ec;
        std::filesystem::remove(utf8_to_path(path), ec);
    }
    return f;
#endif
}

static FILE* open_path_read(const std::string& path) {
#ifdef _WIN32
    const std::wstring wide = utf8_to_path(path).wstring();
    return _wfopen(wide.c_str(), L"rb");
#else
    return fopen(path.c_str(), "rb");
#endif
}

static bool save_fpdf_to_file(FPDF_DOCUMENT doc, const std::string& path) {
    std::unique_ptr<FILE, int (*)(FILE*)> file(open_temp_pdf(path), &std::fclose);
    if (!file) return false;
    struct FileWriter : FPDF_FILEWRITE {
        FILE* file;
        static int Write(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
            auto* fw = static_cast<FileWriter*>(self);
            return std::fwrite(data, 1, size, fw->file) == size ? 1 : 0;
        }
    } fw;
    fw.version = 1;
    fw.WriteBlock = FileWriter::Write;
    fw.file = file.get();
    const bool ok = FPDF_SaveAsCopy(doc, &fw, FPDF_NO_INCREMENTAL) != 0;
    if (std::fclose(file.release()) != 0 || !ok) {
        std::error_code ec;
        std::filesystem::remove(utf8_to_path(path), ec);
        return false;
    }
    return true;
}

static bool qpdf_write_to_file(QPDF& pdf, const std::string& path) {
    std::unique_ptr<FILE, int (*)(FILE*)> file(open_temp_pdf(path), &std::fclose);
    if (!file) return false;
    try {
        QPDFWriter writer(pdf);
        // setOutputFilename uses fopen with the process umask (typically 0644).
        // Hand qpdf the descriptor opened 0600 instead so a document being
        // redacted is never world-readable, even before the rewrite completes.
        FILE* raw = file.get();
        // QPDFWriter ignores Pl_StdioFile::finish()/fclose() errors, so keep
        // ownership here and check the flush and close explicitly before the
        // candidate can replace the live document.
        writer.setOutputFile("jpdfium-xmp-out", raw, false);
        writer.setLinearization(false);
        writer.setCompressStreams(true);
        writer.setNewlineBeforeEndstream(true);
        jpdfium_qpdf_internal::WriterLock lock{-1};
        writer.write();
        if (std::fflush(raw) != 0 || std::ferror(raw) != 0) {
            std::fclose(file.release());
            std::error_code ec;
            std::filesystem::remove(utf8_to_path(path), ec);
            return false;
        }
        if (std::fclose(file.release()) != 0) {
            std::error_code ec;
            std::filesystem::remove(utf8_to_path(path), ec);
            return false;
        }
        return true;
    } catch (...) {
        std::error_code ec;
        std::filesystem::remove(utf8_to_path(path), ec);
        return false;
    }
}

// Retire native state tied to the old document before committing a
// replacement. Redaction audit state is preserved across the round trip.
static void retire_document_state(DocWrapper* w) {
    // Page wrappers keep FPDF_PAGE handles into the document being replaced.
    // Close the ones belonging to this document before freeing it; their
    // destructors run later and see page == nullptr.
    std::vector<const void*> livePages;
    PageHandleRegistry::instance().snapshot(livePages);
    for (const void* raw : livePages) {
        auto* pw = const_cast<PageWrapper*>(static_cast<const PageWrapper*>(raw));
        if (pw && pw->core.get() == w->core.get() && pw->page && !pw->stale()) {
            jpdfium_render_abandon_progressive(pw->page);
            FPDF_ClosePage(pw->page);
            pw->page = nullptr;
        }
    }
    for (FPDF_FONT f : w->core->loadedFonts) FPDFFont_Close(f);
    w->core->loadedFonts.clear();
    w->core->clearRedactPatternCache();
    w->core->touchedFontsSet.clear();
    w->core->touchedFontNames.clear();
    w->core->sanitizeReport.clear();
    w->core->sourcePath.clear();
}

static std::vector<unsigned int> page_object_numbers(FPDF_DOCUMENT doc) {
    std::vector<unsigned int> result;
    if (!doc) return result;
    const int count = FPDF_GetPageCount(doc);
    result.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) result.push_back(EPDFDoc_GetPageObjectNumberByIndex(doc, i));
    return result;
}

struct PageState {
    std::map<unsigned int, std::set<int>> redactedMcids;
    std::map<unsigned int, std::vector<RedactionCoverTag>> coverTags;
    std::map<unsigned int, int> nextCoverMcid;
};

// Prepare every allocation needed by the page-state remap before the old
// document is retired. A null result leaves the live document untouched.
static std::optional<PageState> prepare_page_state(DocCore& core, FPDF_DOCUMENT candidate,
                                                   const std::vector<unsigned int>& oldObjects) {
    const std::vector<unsigned int> freshObjects = page_object_numbers(candidate);
    if (freshObjects.size() != oldObjects.size()) return std::nullopt;
    std::map<unsigned int, unsigned int> remap;
    for (size_t i = 0; i < oldObjects.size(); ++i) {
        if (oldObjects[i] && freshObjects[i]) remap[oldObjects[i]] = freshObjects[i];
    }
    auto remapKeys = [&](const auto& values) {
        using Map = std::remove_cvref_t<decltype(values)>;
        Map remapped;
        for (const auto& entry : values) {
            auto target = remap.find(entry.first);
            // Stale keys belong to pages that no longer exist. Keeping them
            // lets a remapped fresh page collide with an old value.
            if (target != remap.end()) remapped.emplace(target->second, entry.second);
        }
        return remapped;
    };
    PageState state;
    state.redactedMcids = remapKeys(core.redactedMcids);
    state.coverTags = remapKeys(core.coverTags);
    state.nextCoverMcid = remapKeys(core.nextCoverMcid);
    return state;
}

static void commit_page_state(DocCore& core, PageState&& state) noexcept {
    core.redactedMcids.swap(state.redactedMcids);
    core.coverTags.swap(state.coverTags);
    core.nextCoverMcid.swap(state.nextCoverMcid);
}

// Replace the FPDF_DOCUMENT inside a DocWrapper with a document loaded from new
// bytes. The DocWrapper pointer itself is unchanged, so the Java-side handle
// remains valid.
//
// Strong failure contract: the candidate is fully prepared, loaded, and
// validated before anything is retired. If any step fails, the original
// document is left untouched and usable. Only after a valid candidate exists
// are the old resources retired and the replacement committed.
static int32_t docwrapper_reload(DocWrapper* w, const std::vector<uint8_t>& newBytes) {
    if (!w || !w->core || !w->core->doc) return JPDFIUM_ERR_INVALID;
    if (newBytes.empty() || newBytes.size() > static_cast<size_t>(INT32_MAX))
        return JPDFIUM_ERR_INVALID;

    const size_t sz = newBytes.size();
    auto* copy = static_cast<uint8_t*>(malloc(sz));
    if (!copy) return JPDFIUM_ERR_NATIVE;
    memcpy(copy, newBytes.data(), sz);

    FPDF_DOCUMENT candidate = FPDF_LoadMemDocument(copy, static_cast<int>(sz), nullptr);
    if (!candidate) {
        free(copy);
        return JPDFIUM_ERR_NATIVE;
    }

    try {
        const std::vector<unsigned int> oldPageObjects = page_object_numbers(w->core->doc);
        const std::string oldOwned = w->core->ownedPath;
        const std::filesystem::path oldOwnedPath =
            oldOwned.empty() ? std::filesystem::path{} : utf8_to_path(oldOwned);
        std::optional<PageState> state = prepare_page_state(*w->core, candidate, oldPageObjects);
        if (!state) {
            FPDF_CloseDocument(candidate);
            free(copy);
            return JPDFIUM_ERR_NATIVE;
        }

        // Everything that can allocate is prepared. From here through the
        // generation bump the commit is non-throwing, so a failure cannot
        // leave Java handles pointing at a retired document.
        retire_document_state(w);
        FPDF_CloseDocument(w->core->doc);
        w->core->doc = nullptr;
        free(w->core->buf);
        w->core->buf = nullptr;
        if (!oldOwnedPath.empty()) {
            std::error_code ec;
            std::filesystem::remove(oldOwnedPath, ec);
        }

        w->core->doc = candidate;
        candidate = nullptr;
        w->core->buf = copy;
        copy = nullptr;
        w->core->blen = static_cast<int64_t>(sz);
        w->core->ownedPath.clear();
        commit_page_state(*w->core, std::move(*state));
        // Replacement committed: previously opened pages now point into the
        // freed document. Their wrappers detect the mismatch and refuse use.
        ++w->core->generation;
        return JPDFIUM_OK;
    } catch (...) {
        if (candidate) FPDF_CloseDocument(candidate);
        free(copy);
        return JPDFIUM_ERR_NATIVE;
    }
}

// File-backed reload for large documents. The output temp file stays alive
// until the document is replaced or freed.
static int32_t docwrapper_reload_file(DocWrapper* w, const std::string& path) {
    if (!w || !w->core || !w->core->doc || path.empty()) return JPDFIUM_ERR_INVALID;
    FPDF_DOCUMENT candidate = FPDF_LoadDocument(path.c_str(), nullptr);
    if (!candidate) return JPDFIUM_ERR_NATIVE;

    try {
        const std::vector<unsigned int> oldPageObjects = page_object_numbers(w->core->doc);
        const std::string oldOwned = w->core->ownedPath;
        const std::filesystem::path oldOwnedPath =
            oldOwned.empty() ? std::filesystem::path{} : utf8_to_path(oldOwned);
        std::string newOwned = path;
        std::optional<PageState> state = prepare_page_state(*w->core, candidate, oldPageObjects);
        if (!state) {
            FPDF_CloseDocument(candidate);
            return JPDFIUM_ERR_NATIVE;
        }

        retire_document_state(w);
        FPDF_CloseDocument(w->core->doc);
        w->core->doc = nullptr;
        free(w->core->buf);
        w->core->buf = nullptr;
        if (!oldOwnedPath.empty()) {
            std::error_code ec;
            std::filesystem::remove(oldOwnedPath, ec);
        }

        w->core->doc = candidate;
        candidate = nullptr;
        // File-backed reload owns no in-memory PDF bytes. The only remaining
        // readers of buf/blen are the memory-open path and save writers; both
        // handle a null buffer as a file-backed document.
        w->core->blen = 0;
        w->core->ownedPath.swap(newOwned);
        commit_page_state(*w->core, std::move(*state));
        ++w->core->generation;
        return JPDFIUM_OK;
    } catch (...) {
        if (candidate) FPDF_CloseDocument(candidate);
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_metadata_strip(int64_t doc, const char** keys, int32_t key_count) {
    DocWrapper* w = decodeDoc(doc);
    if (!w || !w->core->doc || !keys || key_count <= 0) return JPDFIUM_ERR_INVALID;

    std::vector<uint8_t> pdfBytes;
    if (int32_t rc = qpdf_save_fpdf(w->core->doc, pdfBytes); rc != JPDFIUM_OK) return rc;

    try {
        QPDF pdf;
        pdf.setSuppressWarnings(true);
        pdf.setAttemptRecovery(true);
        pdf.processMemoryFile("strip", reinterpret_cast<const char*>(pdfBytes.data()),
                              pdfBytes.size());

        QPDFObjectHandle trailer = pdf.getTrailer();
        if (trailer.hasKey("/Info")) {
            QPDFObjectHandle info = trailer.getKey("/Info");
            if (info.isDictionary()) {
                for (int i = 0; i < key_count; i++) {
                    std::string qkey = std::string("/") + keys[i];
                    if (info.hasKey(qkey)) info.removeKey(qkey);
                }
            }
        }

        const int32_t rc = docwrapper_reload(w, qpdf_write(pdf));
        if (rc == JPDFIUM_OK) ++w->core->metadataRevision;
        return rc;
    } catch (std::exception&) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_metadata_strip_all(int64_t doc) {
    DocWrapper* w = decodeDoc(doc);
    if (!w || !w->core->doc) return JPDFIUM_ERR_INVALID;

    std::vector<uint8_t> pdfBytes;
    if (int32_t rc = qpdf_save_fpdf(w->core->doc, pdfBytes); rc != JPDFIUM_OK) return rc;

    try {
        QPDF pdf;
        pdf.setSuppressWarnings(true);
        pdf.setAttemptRecovery(true);
        pdf.processMemoryFile("strip_all", reinterpret_cast<const char*>(pdfBytes.data()),
                              pdfBytes.size());

        QPDFObjectHandle trailer = pdf.getTrailer();
        if (trailer.hasKey("/Info")) trailer.removeKey("/Info");

        QPDFObjectHandle root = pdf.getRoot();
        if (root.hasKey("/Metadata")) root.removeKey("/Metadata");
        if (root.hasKey("/MarkInfo")) root.removeKey("/MarkInfo");

        const int32_t rc = docwrapper_reload(w, qpdf_write(pdf));
        if (rc == JPDFIUM_OK) ++w->core->metadataRevision;
        return rc;
    } catch (std::exception&) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_strip_fonts(int64_t doc, int32_t* fonts_removed) {
    DocWrapper* w = decodeDoc(doc);
    if (!w || !w->core->doc || !fonts_removed) return JPDFIUM_ERR_INVALID;

    std::vector<uint8_t> pdfBytes;
    if (int32_t rc = qpdf_save_fpdf(w->core->doc, pdfBytes); rc != JPDFIUM_OK) return rc;

    try {
        QPDF pdf;
        pdf.setSuppressWarnings(true);
        pdf.setAttemptRecovery(true);
        pdf.processMemoryFile("strip_fonts", reinterpret_cast<const char*>(pdfBytes.data()),
                              pdfBytes.size());

        int count = 0;
        std::set<int> processed;  // object IDs of shared resource dicts already stripped

        for (const auto& page : pdf.getAllPages()) {
            if (!page.hasKey("/Resources")) continue;
            QPDFObjectHandle resources = page.getKey("/Resources");
            if (!resources.isDictionary()) continue;

            // Shared indirect resource dicts appear on multiple pages; strip only once.
            if (resources.isIndirect()) {
                int objid = resources.getObjectID();
                if (processed.count(objid)) continue;
                processed.insert(objid);
            }

            if (!resources.hasKey("/Font")) continue;
            QPDFObjectHandle fonts = resources.getKey("/Font");
            if (!fonts.isDictionary()) continue;

            count += static_cast<int>(fonts.getKeys().size());
            resources.removeKey("/Font");
        }

        *fonts_removed = count;
        return docwrapper_reload(w, qpdf_write(pdf));
    } catch (std::exception&) {
        return JPDFIUM_ERR_NATIVE;
    }
}

#else

int32_t jpdfium_metadata_strip(int64_t, const char**, int32_t) {
    return JPDFIUM_ERR_NOT_FOUND;
}
int32_t jpdfium_metadata_strip_all(int64_t) {
    return JPDFIUM_ERR_NOT_FOUND;
}
int32_t jpdfium_strip_fonts(int64_t, int32_t* fonts_removed) {
    if (fonts_removed) *fonts_removed = 0;
    return JPDFIUM_ERR_NOT_FOUND;
}

#endif

// XMP pattern redaction requires pugixml in addition to qpdf

#if defined(JPDFIUM_HAS_PUGIXML) && defined(JPDFIUM_HAS_QPDF) && defined(JPDFIUM_HAS_PCRE2)

#include <pugixml.hpp>

namespace {

constexpr size_t kMaxXmpRedactBytes = 8ull * 1024 * 1024;
// replaceStreamData retains every replacement until qpdf writes the final
// output. Bound the sum across all metadata streams, not just one packet.
constexpr size_t kMaxXmpReplacementBytes = 64ull * 1024 * 1024;
constexpr int kMaxXmpRedactDepth = 256;

// Bound decoded metadata while qpdf streams it. getStreamData(qpdf_dl_all)
// materializes the whole decoded packet first, so a small compressed stream
// could expand past the 8 MiB budget before the check ran.
class LimitedXmpPipeline final : public Pipeline {
   public:
    LimitedXmpPipeline(std::string& out, size_t limit)
        : Pipeline("jpdfium-xmp-limit", nullptr), out_(out), limit_(limit) {}

    void write(unsigned char const* data, size_t len) override {
        if (overflow_) return;
        if (len > limit_ - out_.size()) {
            overflow_ = true;
            out_.clear();
            // Pipeline::write has no error return. QPDF propagates this
            // exception out of pipeStreamData, so decompression stops at the
            // first over-limit packet instead of inflating the rest while the
            // PDFium execution domain is held.
            throw std::length_error("XMP metadata exceeds limit");
        }
        out_.append(reinterpret_cast<char const*>(data), len);
    }

    void finish() override {}
    bool overflow() const {
        return overflow_;
    }

   private:
    std::string& out_;
    size_t limit_;
    bool overflow_ = false;
};

struct CompiledPattern {
    pcre2_code* code = nullptr;
    pcre2_match_data* match_data = nullptr;

    ~CompiledPattern() {
        if (match_data) pcre2_match_data_free(match_data);
        if (code) pcre2_code_free(code);
    }

    CompiledPattern(const CompiledPattern&) = delete;
    CompiledPattern& operator=(const CompiledPattern&) = delete;
    CompiledPattern() = default;
    CompiledPattern(CompiledPattern&& other) noexcept
        : code(other.code), match_data(other.match_data) {
        other.code = nullptr;
        other.match_data = nullptr;
    }
    CompiledPattern& operator=(CompiledPattern&&) = delete;
};

// 1 = match, 0 = no match, -1 = pattern evaluation error. Only
// PCRE2_ERROR_NOMATCH is a non-match; match/depth/UTF errors must fail the
// redaction rather than leave metadata in place with a success report.
int XmpPatternMatches(const std::string& value, const std::vector<CompiledPattern>& patterns,
                      pcre2_match_context* matchContext) {
    if (value.empty()) return 0;
    for (const CompiledPattern& pattern : patterns) {
        const int rc = pcre2_match(pattern.code, reinterpret_cast<PCRE2_SPTR>(value.data()),
                                   value.size(), 0, 0, pattern.match_data, matchContext);
        if (rc >= 0) return 1;
        if (rc != PCRE2_ERROR_NOMATCH) return -1;
    }
    return 0;
}

constexpr char kRdfNamespace[] = "http://www.w3.org/1999/02/22-rdf-syntax-ns#";

using NamespaceMap = std::map<std::string, std::string>;

bool IsStructuralRdfAttribute(pugi::xml_attribute attr, const NamespaceMap& namespaces) {
    const std::string name = attr.name();
    // Namespace declarations are never metadata values. Exclude only exact
    // xmlns/xml names, not a property whose name merely starts with "xmlns".
    if (name == "xmlns" || name.rfind("xmlns:", 0) == 0 || name.rfind("xml:", 0) == 0) return true;
    const auto colon = name.find(':');
    if (colon == std::string::npos) {
        // The default namespace does not apply to attributes. An unprefixed
        // attribute named "ID" is ordinary metadata, not rdf:ID.
        return false;
    }
    const std::string prefix = name.substr(0, colon);
    auto binding = namespaces.find(prefix);
    if (binding == namespaces.end() || binding->second != kRdfNamespace) return false;
    const std::string local = name.substr(colon + 1);
    // rdf:resource carries the value of a URI-valued property, so it must be
    // redactable. The remaining RDF/XML attributes describe the graph.
    return local == "about" || local == "parseType" || local == "ID" || local == "nodeID" ||
           local == "datatype";
}

// Applies only the declarations made on one element and restores the prior
// bindings on exit. Copying the full inherited map for every child turns a
// shallow wide XML packet into quadratic work.
class NamespaceScope {
   public:
    explicit NamespaceScope(NamespaceMap& bindings) : bindings_(bindings) {}
    // NOLINTNEXTLINE(bugprone-exception-escape)
    ~NamespaceScope() {
        for (auto it = saved_.rbegin(); it != saved_.rend(); ++it) {
            if (it->hadPrevious)
                bindings_[it->prefix] = it->previous;
            else
                bindings_.erase(it->prefix);
        }
    }
    void declare(const std::string& prefix, const std::string& uri) {
        const auto found = bindings_.find(prefix);
        saved_.push_back({prefix, found != bindings_.end(),
                          found == bindings_.end() ? std::string{} : found->second});
        bindings_[prefix] = uri;
    }

   private:
    struct Saved {
        std::string prefix;
        bool hadPrevious = false;
        std::string previous;
    };
    NamespaceMap& bindings_;
    std::vector<Saved> saved_;
};

int RedactXmpNode(pugi::xml_node node, const std::vector<CompiledPattern>& patterns,
                  pcre2_match_context* matchContext, NamespaceMap& namespaces, int depth = 0) {
    if (depth > kMaxXmpRedactDepth) return -1;
    int redacted = 0;
    NamespaceScope scope(namespaces);
    if (node.type() == pugi::node_element) {
        // Index the element's namespace declarations once. Resolving every
        // prefixed attribute with attribute("xmlns:...") rescans the whole
        // attribute list and turns a wide element into quadratic work.
        for (pugi::xml_attribute attr = node.first_attribute(); attr;
             attr = attr.next_attribute()) {
            const std::string name = attr.name();
            constexpr char kXmlnsPrefix[] = "xmlns:";
            if (name.rfind(kXmlnsPrefix, 0) == 0)
                scope.declare(name.substr(sizeof(kXmlnsPrefix) - 1), attr.value());
        }
        for (pugi::xml_attribute attr = node.first_attribute(); attr;
             attr = attr.next_attribute()) {
            const int match = IsStructuralRdfAttribute(attr, namespaces)
                                  ? 0
                                  : XmpPatternMatches(attr.value(), patterns, matchContext);
            if (match < 0) return -1;
            if (match > 0) {
                attr.set_value("");
                ++redacted;
            }
        }
        // Adjacent text and CDATA nodes form one logical metadata value.
        std::string logical;
        std::vector<pugi::xml_node> textNodes;
        for (pugi::xml_node child = node.first_child(); child; child = child.next_sibling()) {
            if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata) {
                logical += child.value();
                textNodes.push_back(child);
            }
        }
        if (!logical.empty()) {
            const int match = XmpPatternMatches(logical, patterns, matchContext);
            if (match < 0) return -1;
            if (match > 0) {
                for (pugi::xml_node& text : textNodes) text.set_value("");
                ++redacted;
            }
        }
    } else if (node.type() == pugi::node_pi) {
        // xpacket processing instructions are framing, not metadata. Other
        // PIs can carry a secret and are redacted like text.
        if (std::string(node.name()) != "xpacket") {
            const int match = XmpPatternMatches(node.value(), patterns, matchContext);
            if (match < 0) return -1;
            if (match > 0) {
                node.set_value("");
                ++redacted;
            }
        }
    } else if (node.type() == pugi::node_comment) {
        // Comments are normally omitted by the parser; handle them anyway so
        // a future parser flag change cannot leave a secret in a comment.
        const int match = XmpPatternMatches(node.value(), patterns, matchContext);
        if (match < 0) return -1;
        if (match > 0) {
            node.set_value("");
            ++redacted;
        }
    }
    for (pugi::xml_node child = node.first_child(); child; child = child.next_sibling()) {
        if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata) continue;
        const int childRedacted =
            RedactXmpNode(child, patterns, matchContext, namespaces, depth + 1);
        if (childRedacted < 0) return -1;
        redacted += childRedacted;
    }
    return redacted;
}

}  // namespace

static bool IsInfoMetadataKey(const std::string& key) {
    return key == "/Author" || key == "/Creator" || key == "/Producer" || key == "/Subject" ||
           key == "/Title" || key == "/Keywords";
}

static int32_t xmp_redact_file_impl(const std::string& inputPath, const char** patterns,
                                    int32_t pattern_count, std::string& outputPath,
                                    int32_t* fields_redacted) {
    outputPath.clear();
    if (fields_redacted) *fields_redacted = 0;
    if (!fields_redacted || !patterns || pattern_count <= 0) return JPDFIUM_ERR_INVALID;

    try {
        std::vector<CompiledPattern> compiled;
        compiled.reserve(static_cast<size_t>(pattern_count));
        for (int32_t i = 0; i < pattern_count; ++i) {
            if (!patterns[i] || patterns[i][0] == '\0') return JPDFIUM_ERR_INVALID;
            int errcode = 0;
            PCRE2_SIZE erroffset = 0;
            CompiledPattern pattern;
            pattern.code =
                pcre2_compile(reinterpret_cast<PCRE2_SPTR>(patterns[i]), PCRE2_ZERO_TERMINATED,
                              PCRE2_UTF | PCRE2_UCP, &errcode, &erroffset, nullptr);
            if (!pattern.code) return JPDFIUM_ERR_INVALID;
            pattern.match_data = pcre2_match_data_create_from_pattern(pattern.code, nullptr);
            if (!pattern.match_data) return JPDFIUM_ERR_ALLOC;
            compiled.push_back(std::move(pattern));
        }

        struct MatchContextDeleter {
            void operator()(pcre2_match_context* context) const {
                if (context) pcre2_match_context_free(context);
            }
        };
        std::unique_ptr<pcre2_match_context, MatchContextDeleter> matchContext(
            pcre2_match_context_create(nullptr));
        if (!matchContext) return JPDFIUM_ERR_ALLOC;
        if (pcre2_set_match_limit(matchContext.get(), 1'000'000) != 0 ||
            pcre2_set_depth_limit(matchContext.get(), 1'000) != 0)
            return JPDFIUM_ERR_NATIVE;

        if (inputPath.empty()) return JPDFIUM_ERR_IO;
        // Keep the input FILE owned until after QPDF is destroyed; QPDF may
        // read lazily during teardown, and close_file=true cannot clean up if
        // FileInputSource construction fails.
        std::unique_ptr<FILE, int (*)(FILE*)> inputFile(open_path_read(inputPath), &std::fclose);
        if (!inputFile) return JPDFIUM_ERR_IO;
        QPDF pdf;
        pdf.setSuppressWarnings(true);
        pdf.setAttemptRecovery(true);
        pdf.processFile("xmp-in", inputFile.get(), false);

        int redacted = 0;
        QPDFObjectHandle root = pdf.getRoot();

        // Catalog and page dictionaries may each carry /Metadata; a shared
        // stream must be rewritten once and every referencing key updated.
        std::map<QPDFObjGen, std::vector<QPDFObjectHandle>> metadataOwners;
        auto collectMetadata = [&](const QPDFObjectHandle& owner) {
            // QPDFObjectHandle::isDictionary() is false for streams even though
            // a stream carries a dictionary. Inspect the dictionary view so
            // /Metadata on image, form, embedded-file and ICC streams is not
            // silently skipped.
            QPDFObjectHandle dict = owner.isStream() ? owner.getDict() : owner;
            if (!dict.isDictionary() || !dict.hasKey("/Metadata")) return;
            QPDFObjectHandle metadata = dict.getKey("/Metadata");
            if (!metadata.isStream()) return;
            if (!metadata.isIndirect()) return;
            metadataOwners[metadata.getObjGen()].push_back(owner);
        };
        collectMetadata(root);
        // The trailer is not part of getAllObjects/pages and may be the only
        // owner of a /Metadata stream.
        collectMetadata(pdf.getTrailer());
        std::set<QPDFObjGen> seenForms;
        std::function<void(QPDFObjectHandle, int)> collectFormMetadata =
            [&](const QPDFObjectHandle& resources, int depth) {
                if (!resources.isDictionary() || depth > 32) return;
                QPDFObjectHandle xobjects = resources.getKey("/XObject");
                if (!xobjects.isDictionary()) return;
                for (const std::string& name : xobjects.getKeys()) {
                    QPDFObjectHandle form = xobjects.getKey(name);
                    if (!form.isStream() ||
                        !form.getDict().getKey("/Subtype").isNameAndEquals("/Form"))
                        continue;
                    if (form.isIndirect() && !seenForms.insert(form.getObjGen()).second) continue;
                    collectMetadata(form);
                    collectFormMetadata(form.getDict().getKey("/Resources"), depth + 1);
                }
            };
        for (const QPDFObjectHandle& page : pdf.getAllPages()) {
            collectMetadata(page);
            collectFormMetadata(page.getKey("/Resources"), 0);
        }
        // Metadata can also hang off annotations, embedded files, structure
        // elements and other indirect objects. Walk every indirect dictionary
        // so a crafted packet cannot bypass redaction.
        for (const QPDFObjectHandle& object : pdf.getAllObjects()) {
            if (object.isDictionary() || object.isStream()) collectMetadata(object);
        }

        auto ownerDict = [](const QPDFObjectHandle& owner) {
            return owner.isStream() ? owner.getDict() : owner;
        };
        size_t retainedReplacements = 0;
        for (auto& [objgen, owners] : metadataOwners) {
            (void)objgen;
            QPDFObjectHandle metadata = ownerDict(owners.front()).getKey("/Metadata");
            std::string xml;
            LimitedXmpPipeline pipeline(xml, kMaxXmpRedactBytes);
            if (!metadata.pipeStreamData(&pipeline, nullptr, 0, qpdf_dl_all, true, false) ||
                pipeline.overflow()) {
                return JPDFIUM_ERR_NATIVE;
            }
            if (xml.empty()) continue;
            pugi::xml_document document;
            const pugi::xml_parse_result parsed = document.load_buffer(
                xml.data(), xml.size(),
                pugi::parse_default | pugi::parse_pi | pugi::parse_comments | pugi::parse_ws_pcdata,
                pugi::encoding_auto);
            if (!parsed) return JPDFIUM_ERR_NATIVE;

            NamespaceMap namespaces;
            const int xmp_redacted =
                RedactXmpNode(document, compiled, matchContext.get(), namespaces);
            if (xmp_redacted < 0) return JPDFIUM_ERR_NATIVE;
            if (xmp_redacted == 0) continue;

            std::ostringstream serialized;
            document.save(serialized, "", pugi::format_raw | pugi::format_no_declaration,
                          pugi::encoding_utf8);
            // Rewrite the referenced stream in place. If another key (for
            // example /PrivateXmpCopy) points at the same stream, replacing
            // only the /Metadata keys would leave the original secret behind.
            const std::string replacement = serialized.str();
            if (replacement.size() > kMaxXmpReplacementBytes - retainedReplacements)
                return JPDFIUM_ERR_NATIVE;
            retainedReplacements += replacement.size();
            metadata.replaceStreamData(replacement, QPDFObjectHandle::newNull(),
                                       QPDFObjectHandle::newNull());
            redacted += xmp_redacted;
        }
        QPDFObjectHandle info = pdf.getTrailer().getKey("/Info");
        if (info.isDictionary()) {
            if (!info.isIndirect()) info = pdf.makeIndirectObject(info);
            for (const std::string& key : info.getKeys()) {
                QPDFObjectHandle value = info.getKey(key);
                if (!value.isString()) continue;
                std::string text = value.getUTF8Value();
                const int match = XmpPatternMatches(text, compiled, matchContext.get());
                if (match < 0) return JPDFIUM_ERR_NATIVE;
                if (match > 0) {
                    info.replaceKey(key, QPDFObjectHandle::newUnicodeString(""));
                    ++redacted;
                }
            }
            pdf.getTrailer().replaceKey("/Info", info);
        }
        // A matched string may be indirect and referenced from other
        // dictionaries. Blank every matching string value, not just the
        // /Info key that happened to be visited first.
        for (const QPDFObjectHandle& object : pdf.getAllObjects()) {
            QPDFObjectHandle dict = object.isStream() ? object.getDict() : object;
            if (!dict.isDictionary()) continue;
            for (const std::string& key : dict.getKeys()) {
                if (!IsInfoMetadataKey(key)) continue;
                QPDFObjectHandle value = dict.getKey(key);
                if (!value.isString()) continue;
                const std::string text = value.getUTF8Value();
                const int match = XmpPatternMatches(text, compiled, matchContext.get());
                if (match < 0) return JPDFIUM_ERR_NATIVE;
                if (match > 0) {
                    dict.replaceKey(key, QPDFObjectHandle::newUnicodeString(""));
                    ++redacted;
                }
            }
        }

        if (redacted == 0) return JPDFIUM_OK;

        TempPdfFile output;
        output.path = temp_pdf_path("xmp-out");
        if (output.path.empty() || !qpdf_write_to_file(pdf, output.path)) return JPDFIUM_ERR_NATIVE;
        output.owns = true;
        outputPath = output.path;
        output.keep = true;
        *fields_redacted = redacted;
        return JPDFIUM_OK;
    } catch (QPDFExc const& e) {
        return e.getErrorCode() == qpdf_e_password ? JPDFIUM_ERR_PASSWORD : JPDFIUM_ERR_NATIVE;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

// Snapshot the live document under PDFium admission. The returned path is
// owned by the caller and must be freed with jpdfium_free_string.
int32_t jpdfium_xmp_redact_snapshot(int64_t doc, char** path, int64_t* mutation_revision) {
    if (!path || !mutation_revision) return JPDFIUM_ERR_INVALID;
    *path = nullptr;
    *mutation_revision = 0;
    try {
        DocWrapper* w = decodeDoc(doc);
        if (!w || !w->core || !w->core->doc) return JPDFIUM_ERR_INVALID;
        TempPdfFile snapshot;
        snapshot.path = temp_pdf_path("xmp-in");
        if (snapshot.path.empty() || !save_fpdf_to_file(w->core->doc, snapshot.path))
            return JPDFIUM_ERR_IO;
        snapshot.owns = true;
        *mutation_revision = w->core->metadataRevision;
        *path = strdup(snapshot.path.c_str());
        if (!*path) return JPDFIUM_ERR_ALLOC;
        snapshot.keep = true;
        return JPDFIUM_OK;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

// QPDF/pugixml phase. This function deliberately touches no PDFium handle:
// callers may run it outside the PDFium execution domain. The returned path is
// owned by the caller and must be freed with jpdfium_free_string.
int32_t jpdfium_xmp_redact_file(const char* inputPath, const char** patterns, int32_t pattern_count,
                                char** outputPath, int32_t* fields_redacted) {
    if (!outputPath || !fields_redacted) return JPDFIUM_ERR_INVALID;
    *outputPath = nullptr;
    std::string candidate;
    const int32_t rc = xmp_redact_file_impl(inputPath ? inputPath : "", patterns, pattern_count,
                                            candidate, fields_redacted);
    if (rc != JPDFIUM_OK || candidate.empty()) return rc;
    *outputPath = strdup(candidate.c_str());
    if (!*outputPath) {
        std::error_code ec;
        std::filesystem::remove(utf8_to_path(candidate), ec);
        return JPDFIUM_ERR_ALLOC;
    }
    return JPDFIUM_OK;
}

// Commit phase. Called under PDFium admission after jpdfium_xmp_redact_file.
int32_t jpdfium_xmp_redact_commit(int64_t doc, const char* outputPath, int64_t mutation_revision,
                                  int32_t* fields_redacted) {
    if (!outputPath || !fields_redacted) return JPDFIUM_ERR_INVALID;
    try {
        DocWrapper* w = decodeDoc(doc);
        if (!w || !w->core || !w->core->doc) return JPDFIUM_ERR_INVALID;
        if (w->core->metadataRevision != mutation_revision) {
            std::error_code ec;
            std::filesystem::remove(utf8_to_path(outputPath), ec);
            return JPDFIUM_ERR_CONTENT_MUTATED;
        }
        const int32_t reload = docwrapper_reload_file(w, outputPath);
        if (reload != JPDFIUM_OK) {
            std::error_code ec;
            std::filesystem::remove(utf8_to_path(outputPath), ec);
            return reload;
        }
        // docwrapper_reload_file transfers ownership of outputPath to the
        // document. Do not unlink it here; DocCore removes it on retirement.
        ++w->core->metadataRevision;
        // A metadata-only redaction still appends a recoverable revision when
        // saved incrementally, so treat it as content redaction for save gating.
        w->core->contentRedacted = true;
        return JPDFIUM_OK;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_xmp_redact_patterns(int64_t doc, const char** patterns, int32_t pattern_count,
                                    int32_t* fields_redacted) {
    if (fields_redacted) *fields_redacted = 0;
    if (!fields_redacted || !patterns || pattern_count <= 0) return JPDFIUM_ERR_INVALID;
    char* snapshot = nullptr;
    int64_t mutationRevision = 0;
    int32_t rc = jpdfium_xmp_redact_snapshot(doc, &snapshot, &mutationRevision);
    if (rc != JPDFIUM_OK) return rc;
    char* candidate = nullptr;
    rc = jpdfium_xmp_redact_file(snapshot, patterns, pattern_count, &candidate, fields_redacted);
    std::error_code ec;
    std::filesystem::remove(utf8_to_path(snapshot), ec);
    jpdfium_free_string(snapshot);
    if (rc != JPDFIUM_OK) return rc;
    if (!candidate) return JPDFIUM_OK;
    rc = jpdfium_xmp_redact_commit(doc, candidate, mutationRevision, fields_redacted);
    jpdfium_free_string(candidate);
    return rc;
}

#else

int32_t jpdfium_xmp_redact_patterns(int64_t, const char**, int32_t, int32_t* f) {
    if (f) *f = 0;
    return JPDFIUM_ERR_NOT_FOUND;
}

#endif

// ICU4C Text Processing

#ifdef JPDFIUM_HAS_ICU

#include <unicode/brkiter.h>
#include <unicode/normlzr.h>
#include <unicode/ubidi.h>
#include <unicode/unistr.h>

void ensureIcuInit();

int32_t jpdfium_icu_normalize_nfc(const char* text, char** result) {
    try {
        if (!text || !result) return JPDFIUM_ERR_INVALID;

        UErrorCode status = U_ZERO_ERROR;
        icu::UnicodeString src = icu::UnicodeString::fromUTF8(text);
        icu::UnicodeString dst;
        icu::Normalizer::normalize(src, UNORM_NFC, 0, dst, status);

        if (U_FAILURE(status)) {
            *result = strdup(text);  // fallback to original
            return JPDFIUM_OK;
        }

        std::string utf8;
        dst.toUTF8String(utf8);
        *result = strdup(utf8.c_str());
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_icu_break_sentences(const char* text, char** json_result) {
    try {
        if (!text || !json_result) return JPDFIUM_ERR_INVALID;

        ensureIcuInit();
        UErrorCode status = U_ZERO_ERROR;
        std::unique_ptr<icu::BreakIterator> bi(
            icu::BreakIterator::createSentenceInstance(icu::Locale::getDefault(), status));

        if (U_FAILURE(status)) {
            *json_result = strdup("[]");
            return JPDFIUM_ERR_NATIVE;
        }

        icu::UnicodeString utext = icu::UnicodeString::fromUTF8(text);
        bi->setText(utext);

        std::string json = "[";
        bool first = true;
        int32_t start = bi->first();
        int32_t end = bi->next();

        // NOLINTNEXTLINE(bugprone-infinite-loop)
        while (end != icu::BreakIterator::DONE) {
            if (!first) json += ',';
            first = false;

            icu::UnicodeString segment;
            utext.extractBetween(start, end, segment);
            std::string segUtf8;
            segment.toUTF8String(segUtf8);

            // Escape for JSON
            std::string escaped;
            for (char c : segUtf8) {
                switch (c) {
                    case '"':
                        escaped += "\\\"";
                        break;
                    case '\\':
                        escaped += "\\\\";
                        break;
                    case '\n':
                        escaped += "\\n";
                        break;
                    case '\r':
                        escaped += "\\r";
                        break;
                    case '\t':
                        escaped += "\\t";
                        break;
                    default:
                        escaped += c;
                }
            }

            char buf[4096];
            snprintf(buf, sizeof(buf), "{\"start\":%d,\"end\":%d,\"text\":\"%s\"}", start, end,
                     escaped.c_str());
            json += buf;

            start = end;
            end = bi->next();
        }

        json += ']';
        *json_result = strdup(json.c_str());
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_icu_bidi_reorder(const char* text, char** result) {
    try {
        if (!text || !result) return JPDFIUM_ERR_INVALID;

        icu::UnicodeString utext = icu::UnicodeString::fromUTF8(text);
        int32_t length = utext.length();
        if (length == 0) {
            *result = strdup("");
            return JPDFIUM_OK;
        }

        UErrorCode status = U_ZERO_ERROR;
        UBiDi* bidi = ubidi_open();
        ubidi_setPara(bidi, utext.getBuffer(), length, UBIDI_DEFAULT_LTR, nullptr, &status);

        if (U_FAILURE(status)) {
            ubidi_close(bidi);
            *result = strdup(text);
            return JPDFIUM_OK;
        }

        // Get visual ordering
        icu::UnicodeString visual(length, 0, 0);
        int32_t runCount = ubidi_countRuns(bidi, &status);
        int32_t visPos = 0;

        for (int32_t i = 0; i < runCount; i++) {
            int32_t logStart, runLen;
            UBiDiDirection dir = ubidi_getVisualRun(bidi, i, &logStart, &runLen);
            if (dir == UBIDI_RTL) {
                for (int32_t j = logStart + runLen - 1; j >= logStart; --j) {
                    visual.setCharAt(visPos++, utext.charAt(j));
                }
            } else {
                for (int32_t j = logStart; j < logStart + runLen; ++j) {
                    visual.setCharAt(visPos++, utext.charAt(j));
                }
            }
        }

        ubidi_close(bidi);

        std::string utf8;
        visual.toUTF8String(utf8);
        *result = strdup(utf8.c_str());
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

#else  // !JPDFIUM_HAS_ICU

int32_t jpdfium_icu_normalize_nfc(const char* text, char** result) {
    if (result) *result = strdup(text ? text : "");
    return JPDFIUM_ERR_NOT_FOUND;
}
int32_t jpdfium_icu_break_sentences(const char*, char** json_result) {
    if (json_result) *json_result = strdup("[]");
    return JPDFIUM_ERR_NOT_FOUND;
}
int32_t jpdfium_icu_bidi_reorder(const char* text, char** result) {
    if (result) *result = strdup(text ? text : "");
    return JPDFIUM_ERR_NOT_FOUND;
}

#endif  // JPDFIUM_HAS_ICU
