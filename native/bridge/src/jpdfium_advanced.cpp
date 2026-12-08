// jpdfium_advanced.cpp - Pattern matching, font analysis, metadata and text utilities.

#include <epdf_view.h>
#include <fpdf_save.h>

#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jpdfium.h"
#include "jpdfium_internal.h"

// PCRE2 JIT Pattern Engine

#ifdef JPDFIUM_HAS_PCRE2
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

struct Pcre2Pattern8 {
    pcre2_code* code;
    pcre2_match_data* match_data;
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
        pcre2_code* code = pcre2_compile((PCRE2_SPTR)pattern, PCRE2_ZERO_TERMINATED, pcre2_opts,
                                         &errcode, &erroffset, nullptr);

        if (!code) return JPDFIUM_ERR_INVALID;

        // JIT compile for speed - failure is non-fatal (falls back to interpreter)
        pcre2_jit_compile(code, PCRE2_JIT_COMPLETE);

        auto* pw = new Pcre2Pattern8();
        pw->code = code;
        pw->match_data = pcre2_match_data_create_from_pattern(code, nullptr);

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
            int rc = pcre2_match(pw->code, (PCRE2_SPTR)text, subject_len, offset, 0, pw->match_data,
                                 nullptr);
            if (rc < 0) break;

            PCRE2_SIZE* ovector = pcre2_get_ovector_pointer(pw->match_data);
            PCRE2_SIZE start = ovector[0];
            PCRE2_SIZE end = ovector[1];

            if (!first) json += ",";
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

            char buf[256];
            snprintf(buf, sizeof(buf), "{\"start\":%zu,\"end\":%zu,\"match\":\"%s\"}",
                     (size_t)start, (size_t)end, escaped.c_str());
            json += buf;

            offset = (end > start) ? end : end + 1;  // advance past zero-length matches
        }

        json += "]";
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
                if (!first) result += ",";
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

        result += "]";
        return result;
    }
};

}  // anonymous namespace

int32_t jpdfium_flashtext_create(int64_t* handle) {
    try {
        if (!handle) return JPDFIUM_ERR_INVALID;
        auto* ft = new FlashTextProcessor();
        FlashTextHandleRegistry::instance().add(ft);
        *handle = reinterpret_cast<int64_t>(ft);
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
    delete ft;
}

// Font Normalization Pipeline - FreeType + HarfBuzz hb-subset

#if defined(JPDFIUM_HAS_FREETYPE) && defined(JPDFIUM_HAS_HARFBUZZ)

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_SFNT_NAMES_H
#include FT_TRUETYPE_IDS_H
#include FT_TRUETYPE_TABLES_H

#include <fpdf_edit.h>
#include <fpdf_text.h>
#include <hb-subset.h>
#include <hb.h>

#include <set>

#include "jpdfium_internal.h"

static FT_Library ft_lib = nullptr;

static void ensure_freetype_init() {
    if (!ft_lib) FT_Init_FreeType(&ft_lib);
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

        FT_Face face;
        FT_Error err = FT_New_Memory_Face(ft_lib, data, (FT_Long)len, 0, &face);
        if (err) return JPDFIUM_ERR_INVALID;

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

        char buf[512];
        snprintf(buf, sizeof(buf),
                 "{\"type\":\"%s\",\"sfnt\":%s,\"has_cmap\":%s,"
                 "\"num_glyphs\":%ld,\"units_per_em\":%d,\"has_kerning\":%s,"
                 "\"is_subset\":%s,\"family\":\"%s\"}",
                 type_str, sfnt ? "true" : "false", has_cmap ? "true" : "false", face->num_glyphs,
                 (int)face->units_per_EM, has_kerning ? "true" : "false",
                 is_subset ? "true" : "false", face->family_name ? face->family_name : "");

        FT_Done_Face(face);
        *json = strdup(buf);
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

int32_t jpdfium_text_shape(const uint8_t* font_data, int64_t font_len, const char* utf8_text,
                           float font_size, char** json) {
    try {
        // 26.6 scale: reject sizes whose scaled value overflows the int cast.
        if (!font_data || font_len <= 0 || !utf8_text || !json || !std::isfinite(font_size) ||
            font_size <= 0 || font_size * 64.0 > (double)INT32_MAX)
            return JPDFIUM_ERR_INVALID;
        hb_blob_t* blob = hb_blob_create((const char*)font_data, (unsigned int)font_len,
                                         HB_MEMORY_MODE_READONLY, nullptr, nullptr);
        hb_face_t* face = hb_face_create(blob, 0);
        hb_blob_destroy(blob);
        // hb_face_create never fails: corrupt bytes yield an empty face whose
        // every codepoint maps to glyph 0. Reject those, as font_covers_text does.
        if (hb_face_get_glyph_count(face) == 0) {
            hb_face_destroy(face);
            return JPDFIUM_ERR_INVALID;
        }
        hb_font_t* font = hb_font_create(face);
        hb_face_destroy(face);
        // Advances come out in 26.6 fractional points at this scale.
        hb_font_set_scale(font, (int)(font_size * 64), (int)(font_size * 64));

        hb_buffer_t* buf = hb_buffer_create();
        hb_buffer_add_utf8(buf, utf8_text, -1, 0, -1);
        // Script/direction/language default from content; same as plain hb-shape.
        // One buffer is one run: mixed direction/script must be split by the caller.
        hb_buffer_guess_segment_properties(buf);
        hb_shape(font, buf, nullptr, 0);

        unsigned int count = 0;
        hb_glyph_info_t* infos = hb_buffer_get_glyph_infos(buf, &count);
        hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buf, &count);

        std::string out = "[";
        char entry[128];
        for (unsigned int i = 0; i < count; ++i) {
            if (i) out += ",";
            snprintf(entry, sizeof(entry),
                     "{\"g\":%u,\"ax\":%d,\"ay\":%d,\"dx\":%d,\"dy\":%d,\"cluster\":%u}",
                     infos[i].codepoint, pos[i].x_advance, pos[i].y_advance, pos[i].x_offset,
                     pos[i].y_offset, infos[i].cluster);
            out += entry;
        }
        out += "]";
        hb_buffer_destroy(buf);
        hb_font_destroy(font);
        *json = strdup(out.c_str());
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_font_fix_tounicode(int64_t doc, int32_t page_index, int32_t* fonts_fixed) {
    try {
        // Real implementation would:
        // 1. Iterate page objects with FPDFPage_CountObjects / FPDFPage_GetObject
        // 2. For each FPDF_PAGEOBJ_TEXT, get the font via FPDFTextObj_GetFont
        // 3. Extract font data via FPDFFont_GetFontData
        // 4. Load into FreeType, walk FT_Get_First_Char/FT_Get_Next_Char
        // 5. Build correct GID->Unicode map
        // 6. Generate new /ToUnicode CMap stream
        // 7. Replace via qpdf
        (void)doc;
        (void)page_index;
        if (fonts_fixed) *fonts_fixed = 0;
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_font_repair_widths(int64_t doc, int32_t page_index, int32_t* fonts_fixed) {
    try {
        // Real implementation would:
        // 1. For each font, load into FreeType
        // 2. For each glyph: FT_Load_Glyph + linearHoriAdvance
        // 3. Convert to PDF glyph space: (advance * 1000) / units_per_EM
        // 4. Build corrected /W array
        // 5. Replace via qpdf
        (void)doc;
        (void)page_index;
        if (fonts_fixed) *fonts_fixed = 0;
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_font_normalize_page(int64_t doc, int32_t page_index, char** json) {
    try {
        if (!json) return JPDFIUM_ERR_INVALID;

        int32_t tuc_fixed = 0, w_fixed = 0;
        jpdfium_font_fix_tounicode(doc, page_index, &tuc_fixed);
        jpdfium_font_repair_widths(doc, page_index, &w_fixed);

        char buf[256];
        snprintf(buf, sizeof(buf),
                 "{\"fonts_processed\":0,\"tounicode_fixed\":%d,"
                 "\"widths_repaired\":%d,\"type1_converted\":0,\"resubset\":0}",
                 tuc_fixed, w_fixed);
        *json = strdup(buf);
        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_font_subset(const uint8_t* font_data, int64_t font_len, const uint32_t* codepoints,
                            int32_t num_codepoints, int32_t retain_gids, uint8_t** out_data,
                            int64_t* out_len) {
    try {
        if (!font_data || font_len <= 0 || !codepoints || num_codepoints <= 0 || !out_data ||
            !out_len) {
            return JPDFIUM_ERR_INVALID;
        }

        // Create HarfBuzz blob from font data
        hb_blob_t* blob = hb_blob_create((const char*)font_data, (unsigned int)font_len,
                                         HB_MEMORY_MODE_READONLY, nullptr, nullptr);
        hb_face_t* face = hb_face_create(blob, 0);
        hb_blob_destroy(blob);

        if (!face) return JPDFIUM_ERR_INVALID;

        // Create subset input
        hb_subset_input_t* input = hb_subset_input_create_or_fail();
        if (!input) {
            hb_face_destroy(face);
            return JPDFIUM_ERR_NATIVE;
        }

        // Add requested codepoints
        hb_set_t* unicode_set = hb_subset_input_unicode_set(input);
        for (int32_t i = 0; i < num_codepoints; i++) {
            hb_set_add(unicode_set, codepoints[i]);
        }

        // Set flags
        if (retain_gids) {
            hb_subset_input_set_flags(input, HB_SUBSET_FLAGS_RETAIN_GIDS);
        }

        // Perform subsetting
        hb_face_t* subset_face = hb_subset_or_fail(face, input);
        hb_subset_input_destroy(input);
        hb_face_destroy(face);

        if (!subset_face) return JPDFIUM_ERR_NATIVE;

        // Extract result
        hb_blob_t* result_blob = hb_face_reference_blob(subset_face);
        unsigned int result_len;
        const char* result_data = hb_blob_get_data(result_blob, &result_len);

        *out_len = result_len;
        if (result_len == 0) {
            hb_blob_destroy(result_blob);
            hb_face_destroy(subset_face);
            return JPDFIUM_ERR_NATIVE;
        }
        *out_data = (uint8_t*)malloc(result_len);
        if (!*out_data) {
            hb_blob_destroy(result_blob);
            hb_face_destroy(subset_face);
            return JPDFIUM_ERR_ALLOC;
        }
        memcpy(*out_data, result_data, result_len);

        hb_blob_destroy(result_blob);
        hb_face_destroy(subset_face);

        return JPDFIUM_OK;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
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

#include <hb.h>
#include <unicode/ubidi.h>
#include <unicode/unistr.h>

int32_t jpdfium_redact_glyph_aware(int64_t page, const char** words, int32_t word_count,
                                   uint32_t argb, float padding, uint32_t flags,
                                   int32_t* match_count, char** result_json) {
    try {
        if (!words || word_count <= 0 || !match_count || !result_json) return JPDFIUM_ERR_INVALID;

        // Real implementation pipeline:
        // 1. Extract text with FPDFText_GetCharBox() for per-character bounding boxes
        // 2. If JPDFIUM_GLYPH_LIGATURE_AWARE: use HarfBuzz hb_shape() for cluster mapping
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
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFExc.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFWriter.hh>

#include "jpdfium_qpdf_writer_lock.h"

// Save an FPDF_DOCUMENT to a byte vector. Returns JPDFIUM_ERR_TOO_LARGE when the
// output would pass kMaxInMemorySaveBytes, JPDFIUM_ERR_IO for any other failure.
static int32_t qpdf_save_fpdf(FPDF_DOCUMENT doc, std::vector<uint8_t>& out) {
    struct BufWriter : FPDF_FILEWRITE {
        std::vector<uint8_t>* buf;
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
    static uint64_t sequence = 0;
    for (int attempt = 0; attempt < 100; ++attempt) {
        std::filesystem::path candidate =
            dir / (std::string("jpdfium-") + tag + "-" + std::to_string(++sequence) + ".pdf");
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
    if (!f) _close(fd);
    return f;
#else
    const int fd = open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) return nullptr;
    FILE* f = fdopen(fd, "wb");
    if (!f) ::close(fd);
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
        writer.setOutputFile("jpdfium-xmp-out", file.release(), true);
        writer.setLinearization(false);
        writer.setCompressStreams(true);
        writer.setNewlineBeforeEndstream(true);
        jpdfium_qpdf_internal::WriterLock lock{-1};
        writer.write();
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

static void remap_page_state(DocWrapper* w, const std::vector<unsigned int>& oldObjects) {
    if (!w || !w->core || oldObjects.empty()) return;
    const std::vector<unsigned int> freshObjects = page_object_numbers(w->core->doc);
    if (freshObjects.size() != oldObjects.size()) return;
    std::map<unsigned int, unsigned int> remap;
    for (size_t i = 0; i < oldObjects.size(); ++i) {
        if (oldObjects[i] && freshObjects[i]) remap[oldObjects[i]] = freshObjects[i];
    }
    if (remap.empty()) return;
    auto remapKeys = [&](auto& values) {
        if (values.empty()) return;
        std::remove_reference_t<decltype(values)> remapped;
        for (auto& entry : values) {
            auto target = remap.find(entry.first);
            if (target != remap.end())
                remapped.emplace(target->second, std::move(entry.second));
            else
                remapped.emplace(entry.first, std::move(entry.second));
        }
        values = std::move(remapped);
    };
    remapKeys(w->core->redactedMcids);
    remapKeys(w->core->coverTags);
    remapKeys(w->core->nextCoverMcid);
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

    size_t sz = newBytes.size();
    auto* copy = static_cast<uint8_t*>(malloc(sz));
    if (!copy) return JPDFIUM_ERR_NATIVE;
    memcpy(copy, newBytes.data(), sz);

    FPDF_DOCUMENT candidate = FPDF_LoadMemDocument(copy, static_cast<int>(sz), nullptr);
    if (!candidate) {
        free(copy);
        return JPDFIUM_ERR_NATIVE;
    }

    const std::vector<unsigned int> oldPageObjects = page_object_numbers(w->core->doc);
    std::string oldOwned = w->core->ownedPath;
    retire_document_state(w);
    FPDF_CloseDocument(w->core->doc);
    free(w->core->buf);  // free() ignores NULL
    if (!oldOwned.empty()) {
        std::error_code ec;
        std::filesystem::remove(utf8_to_path(oldOwned), ec);
    }
    w->core->doc = candidate;
    w->core->buf = copy;
    w->core->blen = static_cast<int64_t>(sz);
    w->core->ownedPath.clear();
    remap_page_state(w, oldPageObjects);
    // Replacement committed: previously opened pages now point into the freed
    // document. Their wrappers detect the mismatch and refuse use and release.
    ++w->core->generation;
    return JPDFIUM_OK;
}

// File-backed reload for large documents. The output temp file stays alive
// until the document is replaced or freed.
static int32_t docwrapper_reload_file(DocWrapper* w, const std::string& path) {
    if (!w || !w->core || !w->core->doc || path.empty()) return JPDFIUM_ERR_INVALID;
    FPDF_DOCUMENT candidate = FPDF_LoadDocument(path.c_str(), nullptr);
    if (!candidate) return JPDFIUM_ERR_NATIVE;
    const std::vector<unsigned int> oldPageObjects = page_object_numbers(w->core->doc);
    std::string oldOwned = w->core->ownedPath;
    retire_document_state(w);
    FPDF_CloseDocument(w->core->doc);
    free(w->core->buf);
    if (!oldOwned.empty()) {
        std::error_code ec;
        std::filesystem::remove(utf8_to_path(oldOwned), ec);
    }
    w->core->buf = nullptr;
    w->core->blen = 0;
    w->core->doc = candidate;
    w->core->ownedPath = path;
    remap_page_state(w, oldPageObjects);
    ++w->core->generation;
    return JPDFIUM_OK;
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

        return docwrapper_reload(w, qpdf_write(pdf));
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

        return docwrapper_reload(w, qpdf_write(pdf));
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

        // NOLINTNEXTLINE(performance-for-range-copy) - copy is intentional; hasKey/getKey are
        // non-const in libqpdf on Ubuntu 24.04 (qpdf < 11.9 in apt)
        for (auto page : pdf.getAllPages()) {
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

constexpr size_t kMaxXmpRedactBytes = 8 * 1024 * 1024;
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
            return;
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
int XmpPatternMatches(const std::string& value, const std::vector<CompiledPattern>& patterns) {
    if (value.empty()) return 0;
    for (const CompiledPattern& pattern : patterns) {
        const int rc = pcre2_match(pattern.code, reinterpret_cast<PCRE2_SPTR>(value.data()),
                                   value.size(), 0, 0, pattern.match_data, nullptr);
        if (rc >= 0) return 1;
        if (rc != PCRE2_ERROR_NOMATCH) return -1;
    }
    return 0;
}

constexpr char kRdfNamespace[] = "http://www.w3.org/1999/02/22-rdf-syntax-ns#";

bool CollectRdfPrefixes(pugi::xml_node node, std::set<std::string>& prefixes, int depth = 0) {
    if (depth > kMaxXmpRedactDepth) return false;
    for (pugi::xml_attribute attr = node.first_attribute(); attr; attr = attr.next_attribute()) {
        const std::string name = attr.name();
        if (name.rfind("xmlns:", 0) == 0 && std::string(attr.value()) == kRdfNamespace) {
            prefixes.insert(name.substr(6));
        }
    }
    for (pugi::xml_node child = node.first_child(); child; child = child.next_sibling()) {
        if (child.type() == pugi::node_element && !CollectRdfPrefixes(child, prefixes, depth + 1))
            return false;
    }
    return true;
}

bool IsStructuralRdfAttribute(const std::string& name, const std::set<std::string>& rdfPrefixes) {
    // Namespace declarations are never metadata values. Exclude only the exact
    // xmlns name and xmlns:prefix declarations, not a property whose name merely
    // starts with "xmlns".
    if (name == "xmlns" || name.rfind("xmlns:", 0) == 0 || name.rfind("xml:", 0) == 0) return true;
    const auto colon = name.find(':');
    const std::string prefix = colon == std::string::npos ? "" : name.substr(0, colon);
    const std::string local = colon == std::string::npos ? name : name.substr(colon + 1);
    const bool rdfPrefix = prefix.empty() || rdfPrefixes.contains(prefix);
    if (!rdfPrefix) return false;
    // rdf:resource carries the value of a URI-valued property, so it must be
    // redactable. The remaining RDF/XML attributes describe the graph.
    return local == "about" || local == "parseType" || local == "ID" || local == "nodeID" ||
           local == "datatype";
}

int RedactXmpNode(pugi::xml_node node, const std::vector<CompiledPattern>& patterns,
                  const std::set<std::string>& rdfPrefixes, int depth = 0) {
    if (depth > kMaxXmpRedactDepth) return -1;
    int redacted = 0;
    // XML declarations are not element attributes: blanking version="1.0"
    // produces invalid XML without removing any metadata.
    if (node.type() == pugi::node_element) {
        for (pugi::xml_attribute attr = node.first_attribute(); attr;
             attr = attr.next_attribute()) {
            const int match = IsStructuralRdfAttribute(attr.name(), rdfPrefixes)
                                  ? 0
                                  : XmpPatternMatches(attr.value(), patterns);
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
            const int match = XmpPatternMatches(logical, patterns);
            if (match < 0) return -1;
            if (match > 0) {
                for (pugi::xml_node& text : textNodes) text.set_value("");
                ++redacted;
            }
        }
    }
    for (pugi::xml_node child = node.first_child(); child; child = child.next_sibling()) {
        if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata) continue;
        const int childRedacted = RedactXmpNode(child, patterns, rdfPrefixes, depth + 1);
        if (childRedacted < 0) return -1;
        redacted += childRedacted;
    }
    return redacted;
}

}  // namespace

int32_t jpdfium_xmp_redact_patterns(int64_t doc, const char** patterns, int32_t pattern_count,
                                    int32_t* fields_redacted) {
    if (fields_redacted) *fields_redacted = 0;
    if (!fields_redacted || !patterns || pattern_count <= 0) return JPDFIUM_ERR_INVALID;

    DocWrapper* w = decodeDoc(doc);
    if (!w || !w->core || !w->core->doc) return JPDFIUM_ERR_INVALID;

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

        TempPdfFile input;
        input.path = temp_pdf_path("xmp-in");
        if (input.path.empty() || !save_fpdf_to_file(w->core->doc, input.path))
            return JPDFIUM_ERR_IO;
        input.owns = true;

        QPDF pdf;
        pdf.setSuppressWarnings(true);
        pdf.setAttemptRecovery(true);
        FILE* inputFile = open_path_read(input.path);
        if (!inputFile) return JPDFIUM_ERR_IO;
        pdf.processFile("xmp-in", inputFile, true);

        int redacted = 0;
        QPDFObjectHandle root = pdf.getRoot();

        // Catalog and page dictionaries may each carry /Metadata; a shared
        // stream must be rewritten once and every referencing key updated.
        std::map<QPDFObjGen, std::vector<QPDFObjectHandle>> metadataOwners;
        int directSequence = 1;
        auto collectMetadata = [&](QPDFObjectHandle owner) {
            // QPDFObjectHandle::isDictionary() is false for streams even though
            // a stream carries a dictionary. Inspect the dictionary view so
            // /Metadata on image, form, embedded-file and ICC streams is not
            // silently skipped.
            QPDFObjectHandle dict = owner.isStream() ? owner.getDict() : owner;
            if (!dict.isDictionary() || !dict.hasKey("/Metadata")) return;
            QPDFObjectHandle metadata = dict.getKey("/Metadata");
            if (!metadata.isStream()) return;
            QPDFObjGen key =
                metadata.isIndirect() ? metadata.getObjGen() : QPDFObjGen(0, directSequence++);
            metadataOwners[key].push_back(owner);
        };
        collectMetadata(root);
        std::set<QPDFObjGen> seenForms;
        std::function<void(QPDFObjectHandle, int)> collectFormMetadata =
            [&](QPDFObjectHandle resources, int depth) {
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
        for (QPDFObjectHandle page : pdf.getAllPages()) {
            collectMetadata(page);
            collectFormMetadata(page.getKey("/Resources"), 0);
        }
        // Metadata can also hang off annotations, embedded files, structure
        // elements and other indirect objects. Walk every indirect dictionary
        // so a crafted packet cannot bypass redaction.
        for (QPDFObjectHandle object : pdf.getAllObjects()) {
            if (object.isDictionary() || object.isStream()) collectMetadata(object);
        }

        auto ownerDict = [](QPDFObjectHandle owner) {
            return owner.isStream() ? owner.getDict() : owner;
        };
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
                xml.data(), xml.size(), pugi::parse_default | pugi::parse_pi | pugi::parse_comments,
                pugi::encoding_auto);
            if (!parsed) return JPDFIUM_ERR_NATIVE;

            std::set<std::string> rdfPrefixes;
            if (!CollectRdfPrefixes(document, rdfPrefixes)) return JPDFIUM_ERR_NATIVE;
            const int xmp_redacted = RedactXmpNode(document, compiled, rdfPrefixes);
            if (xmp_redacted < 0) return JPDFIUM_ERR_NATIVE;
            if (xmp_redacted == 0) continue;

            std::ostringstream serialized;
            document.save(serialized, "", pugi::format_raw | pugi::format_no_declaration,
                          pugi::encoding_utf8);
            // Rewrite the referenced stream in place. If another key (for
            // example /PrivateXmpCopy) points at the same stream, replacing
            // only the /Metadata keys would leave the original secret behind.
            metadata.replaceStreamData(serialized.str(), QPDFObjectHandle::newNull(),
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
                const int match = XmpPatternMatches(text, compiled);
                if (match < 0) return JPDFIUM_ERR_NATIVE;
                if (match > 0) {
                    info.replaceKey(key, QPDFObjectHandle::newUnicodeString(""));
                    ++redacted;
                }
            }
            pdf.getTrailer().replaceKey("/Info", info);
        }

        if (redacted == 0) return JPDFIUM_OK;

        TempPdfFile output;
        output.path = temp_pdf_path("xmp-out");
        if (output.path.empty() || !qpdf_write_to_file(pdf, output.path)) return JPDFIUM_ERR_NATIVE;
        output.owns = true;
        const int32_t reload = docwrapper_reload_file(w, output.path);
        if (reload != JPDFIUM_OK) return reload;
        output.keep = true;
        // A metadata-only redaction still appends a recoverable revision when
        // saved incrementally, so treat it as content redaction for save gating.
        w->core->contentRedacted = true;
        *fields_redacted = redacted;
        return JPDFIUM_OK;
    } catch (QPDFExc const& e) {
        return e.getErrorCode() == qpdf_e_password ? JPDFIUM_ERR_PASSWORD : JPDFIUM_ERR_NATIVE;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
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

        while (end != icu::BreakIterator::DONE) {
            if (!first) json += ",";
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

        json += "]";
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
