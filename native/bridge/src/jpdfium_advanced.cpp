// jpdfium_advanced.cpp - Font inspection, text shaping, metadata stripping,
// XMP redaction, and ICU text processing.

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
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jpdfium.h"
#include "jpdfium_font_internal.h"
#include "jpdfium_internal.h"
#include "jpdfium_qpdf_internal.h"
#include "jpdfium_rust.h"

// Font Inspection, Coverage & Standalone Subsetting

#if defined(JPDFIUM_HAS_FREETYPE) && defined(JPDFIUM_HAS_HARFBUZZ)

#include <fpdf_edit.h>
#include <fpdf_text.h>
#ifndef JPDFIUM_HAS_RUST_HARFBUZZ
#include <hb-subset.h>
#include <hb.h>
#endif

#include <set>

#include "jpdfium_internal.h"

#ifdef JPDFIUM_HAS_QPDF
#include <qpdf/Buffer.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFExc.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>

// Defined further down in this translation unit's qpdf section. Declared here
// so the font pipeline below can reuse the same save/reload machinery.
static int32_t qpdf_save_fpdf(FPDF_DOCUMENT doc, std::vector<uint8_t>& out);
static std::vector<uint8_t> qpdf_write(QPDF& pdf);
static int32_t docwrapper_reload(DocWrapper* w, const std::vector<uint8_t>& newBytes);
#endif

namespace {

struct ShapeEntry {
    hb_codepoint_t glyph = 0;
    unsigned int cluster = 0;
    int32_t ax = 0;
    int32_t ay = 0;
    int32_t dx = 0;
    int32_t dy = 0;
};

bool sameShaping(const ShapeEntry& x, const ShapeEntry& y) {
    return x.glyph == y.glyph && x.cluster == y.cluster && x.ax == y.ax && x.ay == y.ay &&
           x.dx == y.dx && x.dy == y.dy;
}

// Shapes text[itemOffset, itemOffset + itemLength) under the given segment
// properties. Clusters stay absolute byte offsets into text (HarfBuzz
// itemization semantics), so pieces concatenate comparably with a full run.
bool shapeSlice(hb_font_t* font, const char* text, int textLen, unsigned itemOffset, int itemLength,
                const hb_segment_properties_t* props, std::vector<ShapeEntry>* out) {
    hb_buffer_t* buf = hb_buffer_create();
    if (!buf) return false;
    hb_buffer_set_segment_properties(buf, props);
#if JPDFIUM_HB_HAS_UNSAFE_TO_CONCAT
    hb_buffer_set_flags(buf, HB_BUFFER_FLAG_PRODUCE_UNSAFE_TO_CONCAT);
#endif
    hb_buffer_add_utf8(buf, text, textLen, itemOffset, itemLength);
    hb_shape(font, buf, nullptr, 0);
    unsigned int count = 0;
    hb_glyph_info_t* infos = hb_buffer_get_glyph_infos(buf, &count);
    hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buf, &count);
    for (unsigned int i = 0; i < count; i++) {
        out->push_back(ShapeEntry{infos[i].codepoint, infos[i].cluster, pos[i].x_advance,
                                  pos[i].y_advance, pos[i].x_offset, pos[i].y_offset});
    }
    hb_buffer_destroy(buf);
    return true;
}

}  // namespace

int32_t jpdfium_font_get_data(int64_t page, int32_t font_index, uint8_t** data, int64_t* len) {
    try {
        PageWrapper* pw = decodePage(page);
        if (!pw || !pw->page || !data || !len) return JPDFIUM_ERR_INVALID;
        *data = nullptr;
        *len = 0;

        int objCount = FPDFPage_CountObjects(pw->page);
        std::vector<FPDF_FONT> fonts;
        std::set<FPDF_FONT> seen;

        for (int i = 0; i < objCount; i++) {
            FPDF_PAGEOBJECT obj = FPDFPage_GetObject(pw->page, i);
            if (FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_TEXT) continue;
            FPDF_FONT font = FPDFTextObj_GetFont(obj);
            if (font && seen.insert(font).second) fonts.push_back(font);
        }

        if (font_index < 0 || font_index >= static_cast<int32_t>(fonts.size()))
            return JPDFIUM_ERR_NOT_FOUND;

        FPDF_FONT font = fonts[static_cast<size_t>(font_index)];
        size_t buflen = 0;
        if (!FPDFFont_GetFontData(font, nullptr, 0, &buflen) || buflen == 0)
            return JPDFIUM_ERR_NOT_FOUND;

        auto* buf = static_cast<uint8_t*>(malloc(buflen));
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
        jpdfium::font::FreeTypeSession ft;
        if (!ft.init()) return JPDFIUM_ERR_NATIVE;

        FT_Face rawFace = nullptr;
        if (FT_New_Memory_Face(ft.lib, data, static_cast<FT_Long>(len), 0, &rawFace) != 0 ||
            !rawFace)
            return JPDFIUM_ERR_INVALID;
        jpdfium::font::FtFaceGuard guard(rawFace);
        if (rawFace->num_glyphs <= 1) return JPDFIUM_ERR_INVALID;

        const char* typeStr;
        const bool sfnt = FT_IS_SFNT(rawFace);
        const bool hasCmap = rawFace->num_charmaps > 0;
        const bool hasKerning = FT_HAS_KERNING(rawFace);

        if (rawFace->face_flags & FT_FACE_FLAG_SFNT) {
            FT_ULong cffLen = 0;
            if (FT_Load_Sfnt_Table(rawFace, FT_MAKE_TAG('C', 'F', 'F', ' '), 0, nullptr, &cffLen) ==
                0)
                typeStr = "CFF";
            else if (FT_Load_Sfnt_Table(rawFace, FT_MAKE_TAG('C', 'F', 'F', '2'), 0, nullptr,
                                        &cffLen) == 0)
                typeStr = "CFF2";
            else
                typeStr = "TrueType";
        } else {
            typeStr = "Type1";
        }

        const bool isSubset =
            rawFace->family_name && jpdfium::font::hasSubsetTag(rawFace->family_name);
        std::string family =
            jpdfium::font::jsonEscape(rawFace->family_name ? rawFace->family_name : "");

        char head[384];
        std::snprintf(head, sizeof(head),
                      "{\"type\":\"%s\",\"sfnt\":%s,\"has_cmap\":%s,"
                      "\"num_glyphs\":%ld,\"units_per_em\":%d,\"has_kerning\":%s,"
                      "\"is_subset\":%s,\"family\":\"",
                      typeStr, sfnt ? "true" : "false", hasCmap ? "true" : "false",
                      rawFace->num_glyphs, static_cast<int>(rawFace->units_per_EM),
                      hasKerning ? "true" : "false", isSubset ? "true" : "false");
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
        jpdfium::font::FreeTypeSession ft;
        if (!ft.init()) return JPDFIUM_ERR_NATIVE;

        FT_Face rawFace = nullptr;
        if (FT_New_Memory_Face(ft.lib, data, static_cast<FT_Long>(len), 0, &rawFace) != 0 ||
            !rawFace)
            return JPDFIUM_ERR_INVALID;
        jpdfium::font::FtFaceGuard guard(rawFace);
        if (rawFace->num_charmaps > 0) FT_Select_Charmap(rawFace, FT_ENCODING_UNICODE);

        for (int32_t i = 0; i < count; ++i) {
            uint32_t cp = static_cast<uint32_t>(codepoints[i]);
            out_covered[i] = (cp <= 0x10FFFF && FT_Get_Char_Index(rawFace, cp) != 0) ? 1 : 0;
        }
        return JPDFIUM_OK;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

#ifdef JPDFIUM_HAS_RUST_HARFBUZZ
// Backend-specific packed entry point. Only exported when the Rust shaping
// backend is selected, so Java falls back to the system HarfBuzz JSON path in
// a system build even though the Rust static library is linked.
JPDFIUM_EXPORT int32_t jpdfium_text_shape_packed(const uint8_t* font_data, int64_t font_len,
                                                 const char* utf8_text, float font_size, void** out,
                                                 int32_t* count) {
    return jpdfium_rust_text_shape_packed(font_data, font_len, utf8_text, font_size,
                                          reinterpret_cast<jpdfium_shaped_glyph**>(out), count);
}
#endif

int32_t jpdfium_text_shape(const uint8_t* font_data, int64_t font_len, const char* utf8_text,
                           float font_size, char** json) {
#ifdef JPDFIUM_HAS_RUST_HARFBUZZ
    if (!json) return JPDFIUM_ERR_INVALID;
    char* out = jpdfium_rust_text_shape(font_data, font_len, utf8_text, font_size);
    if (!out) return JPDFIUM_ERR_INVALID;
    *json = out;
    return JPDFIUM_OK;
#else
    try {
        if (!font_data || font_len <= 0 || !utf8_text || !json || !std::isfinite(font_size) ||
            font_size <= 0 || font_size * 64.0 > static_cast<double>(INT32_MAX))
            return JPDFIUM_ERR_INVALID;
        hb_blob_t* blob = hb_blob_create(reinterpret_cast<const char*>(font_data),
                                         static_cast<unsigned int>(font_len),
                                         HB_MEMORY_MODE_READONLY, nullptr, nullptr);
        hb_face_t* face = hb_face_create(blob, 0);
        hb_blob_destroy(blob);
        if (hb_face_get_glyph_count(face) <= 1) {
            hb_face_destroy(face);
            return JPDFIUM_ERR_INVALID;
        }
        hb_font_t* font = hb_font_create(face);
        hb_face_destroy(face);
        hb_font_set_scale(font, static_cast<int>(font_size * 64), static_cast<int>(font_size * 64));

        hb_buffer_t* buf = hb_buffer_create();
        hb_buffer_add_utf8(buf, utf8_text, -1, 0, -1);
        hb_buffer_guess_segment_properties(buf);
#if JPDFIUM_HB_HAS_UNSAFE_TO_CONCAT
        hb_buffer_set_flags(buf, HB_BUFFER_FLAG_PRODUCE_UNSAFE_TO_CONCAT);
#endif
        hb_shape(font, buf, nullptr, 0);

        unsigned int count = 0;
        hb_glyph_info_t* infos = hb_buffer_get_glyph_infos(buf, &count);
        hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buf, &count);

        std::string out = "[";
        char entry[160];
        for (unsigned int i = 0; i < count; ++i) {
            if (i) out += ',';
            std::snprintf(entry, sizeof(entry),
                          "{\"g\":%u,\"ax\":%d,\"ay\":%d,\"dx\":%d,\"dy\":%d,\"cluster\":%u,"
                          "\"f\":%u}",
                          infos[i].codepoint, pos[i].x_advance, pos[i].y_advance, pos[i].x_offset,
                          pos[i].y_offset, infos[i].cluster,
                          hb_glyph_info_get_glyph_flags(&infos[i]));
            out += entry;
        }
        out += ']';
        hb_buffer_destroy(buf);
        hb_font_destroy(font);
        *json = strdup(out.c_str());
        return JPDFIUM_OK;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
#endif
}

// Empirically verifies shaping safety at a text edit boundary using the same
// re-shape-and-compare approach as `hb-shape --verify`: the full run is shaped
// once, the edited pieces are re-shaped under the full run's segment
// properties, and the glyph sequences must agree in glyph id, cluster,
// advance and offset. This is the authoritative check behind HarfBuzz's
// conservative UNSAFE_TO_BREAK / UNSAFE_TO_CONCAT glyph flags, which are also
// reported for diagnostics.
//
//   mode 0: is splitting the text at byte offset `a` shape-safe?
//   mode 1: is removing the span [a, b) shape-safe for the surviving glyphs?
int32_t jpdfium_shape_verify(const uint8_t* font_data, int64_t font_len, const char* utf8_text,
                             int32_t mode, int32_t a, int32_t b, char** json) {
    try {
        if (!font_data || font_len <= 0 || !utf8_text || !json) return JPDFIUM_ERR_INVALID;
        if (mode != 0 && mode != 1) return JPDFIUM_ERR_INVALID;
        int n = static_cast<int>(std::strlen(utf8_text));
        if (n <= 0) return JPDFIUM_ERR_INVALID;
        if (mode == 0) {
            if (a < 0 || a > n) return JPDFIUM_ERR_INVALID;
        } else if (a < 0 || b <= a || b > n) {
            return JPDFIUM_ERR_INVALID;
        }

        hb_blob_t* blob = hb_blob_create(reinterpret_cast<const char*>(font_data),
                                         static_cast<unsigned int>(font_len),
                                         HB_MEMORY_MODE_READONLY, nullptr, nullptr);
        hb_face_t* face = hb_face_create(blob, 0);
        hb_blob_destroy(blob);
        if (hb_face_get_glyph_count(face) <= 1) {
            hb_face_destroy(face);
            return JPDFIUM_ERR_INVALID;
        }
        hb_font_t* font = hb_font_create(face);
        hb_face_destroy(face);
        hb_font_set_scale(font, 64, 64);

        // Full reference run: glyph sequence plus HarfBuzz safety flags.
        hb_buffer_t* fullBuf = hb_buffer_create();
        hb_buffer_add_utf8(fullBuf, utf8_text, n, 0, n);
        hb_buffer_guess_segment_properties(fullBuf);
#if JPDFIUM_HB_HAS_UNSAFE_TO_CONCAT
        hb_buffer_set_flags(fullBuf, HB_BUFFER_FLAG_PRODUCE_UNSAFE_TO_CONCAT);
#endif
        hb_shape(font, fullBuf, nullptr, 0);
        hb_segment_properties_t props;
        hb_buffer_get_segment_properties(fullBuf, &props);
        unsigned int fullCount = 0;
        hb_glyph_info_t* fullInfos = hb_buffer_get_glyph_infos(fullBuf, &fullCount);
        hb_glyph_position_t* fullPos = hb_buffer_get_glyph_positions(fullBuf, &fullCount);
        std::vector<ShapeEntry> full;
        std::vector<unsigned int> fullFlags;
        std::set<unsigned int> clusterStarts;
        unsigned int unsafeBreak = 0;
        unsigned int unsafeConcat = 0;
        for (unsigned int i = 0; i < fullCount; i++) {
            unsigned int flags = hb_glyph_info_get_glyph_flags(&fullInfos[i]);
            fullFlags.push_back(flags);
            if (flags & HB_GLYPH_FLAG_UNSAFE_TO_BREAK) unsafeBreak++;
#if JPDFIUM_HB_HAS_UNSAFE_TO_CONCAT
            if (flags & HB_GLYPH_FLAG_UNSAFE_TO_CONCAT) unsafeConcat++;
#endif
            clusterStarts.insert(fullInfos[i].cluster);
            full.push_back(ShapeEntry{fullInfos[i].codepoint, fullInfos[i].cluster,
                                      fullPos[i].x_advance, fullPos[i].y_advance,
                                      fullPos[i].x_offset, fullPos[i].y_offset});
        }
        hb_buffer_destroy(fullBuf);

        bool safe = false;
        std::string reason = "unknown";
        int diff = -1;
        std::vector<ShapeEntry> part;
        if (mode == 0) {
            if (a == 0 || a == n) {
                safe = true;
                reason = "empty side";
            } else if (clusterStarts.find(static_cast<unsigned int>(a)) == clusterStarts.end()) {
                reason = "split inside cluster";
            } else {
                std::vector<ShapeEntry> head;
                if (!shapeSlice(font, utf8_text, n, 0, a, &props, &head)) {
                    hb_font_destroy(font);
                    return JPDFIUM_ERR_NATIVE;
                }
                std::vector<ShapeEntry> tail;
                if (!shapeSlice(font, utf8_text, n, static_cast<unsigned int>(a), n - a, &props,
                                &tail)) {
                    hb_font_destroy(font);
                    return JPDFIUM_ERR_NATIVE;
                }
                // HarfBuzz returns RTL runs in visual order, so the tail must
                // precede the head when the two slices are concatenated.
                if (props.direction == HB_DIRECTION_RTL) {
                    part = std::move(tail);
                    part.insert(part.end(), head.begin(), head.end());
                } else {
                    part = std::move(head);
                    part.insert(part.end(), tail.begin(), tail.end());
                }
                if (part.size() != full.size()) {
                    reason = "glyph count differs after split";
                    for (size_t i = 0; i < part.size() && i < full.size(); i++) {
                        if (!sameShaping(part[i], full[i])) {
                            diff = static_cast<int>(i);
                            break;
                        }
                    }
                } else {
                    for (size_t i = 0; i < full.size(); i++) {
                        if (!sameShaping(part[i], full[i])) {
                            diff = static_cast<int>(i);
                            break;
                        }
                    }
                    if (diff < 0) {
                        safe = true;
                        reason = "identical";
                    } else {
                        reason = "glyph mismatch after split";
                    }
                }
            }
        } else {
            if (a == 0 && b == n) {
                safe = true;
                reason = "nothing remains";
            } else {
                // Span boundaries may sit at any cluster start or at the text edges.
                bool aIsBoundary = a == 0 || clusterStarts.find(static_cast<unsigned int>(a)) !=
                                                 clusterStarts.end();
                bool bIsBoundary = b == n || clusterStarts.find(static_cast<unsigned int>(b)) !=
                                                 clusterStarts.end();
                if (!aIsBoundary || !bIsBoundary) {
                    reason = "span boundary inside cluster";
                } else {
                    // Expected survivors: before-part unchanged, after-part
                    // shifted by the removed byte count.
                    std::vector<ShapeEntry> expected;
                    for (const ShapeEntry& e : full) {
                        if (e.cluster < static_cast<unsigned int>(a)) {
                            expected.push_back(e);
                        } else if (e.cluster >= static_cast<unsigned int>(b)) {
                            ShapeEntry shifted = e;
                            shifted.cluster -= static_cast<unsigned int>(b - a);
                            expected.push_back(shifted);
                        }
                    }
                    std::string remaining(utf8_text, utf8_text + a);
                    remaining.append(utf8_text + b, utf8_text + n);
                    if (!shapeSlice(font, remaining.c_str(), static_cast<int>(remaining.size()), 0,
                                    static_cast<int>(remaining.size()), &props, &part)) {
                        hb_font_destroy(font);
                        return JPDFIUM_ERR_NATIVE;
                    }
                    if (part.size() != expected.size()) {
                        reason = "glyph count differs after removal";
                        for (size_t i = 0; i < part.size() && i < expected.size(); i++) {
                            if (!sameShaping(part[i], expected[i])) {
                                diff = static_cast<int>(i);
                                break;
                            }
                        }
                    } else {
                        for (size_t i = 0; i < expected.size(); i++) {
                            if (!sameShaping(part[i], expected[i])) {
                                diff = static_cast<int>(i);
                                break;
                            }
                        }
                        if (diff < 0) {
                            safe = true;
                            reason = "identical";
                        } else {
                            reason = "glyph mismatch after removal";
                        }
                    }
                }
            }
        }

        // HarfBuzz's own prediction at the edit boundary (diagnostic only:
        // the flags are conservative, the re-shape comparison above decides).
        bool hbPredicted = false;
        if (mode == 0) {
            for (size_t i = 0; i < full.size(); i++) {
                if (full[i].cluster == static_cast<unsigned int>(a) &&
                    (fullFlags[i] & HB_GLYPH_FLAG_UNSAFE_TO_BREAK)) {
                    hbPredicted = true;
                    break;
                }
            }
        } else {
            for (size_t i = 0; i < full.size(); i++) {
                unsigned int cluster = full[i].cluster;
                if ((cluster == static_cast<unsigned int>(a) ||
                     cluster == static_cast<unsigned int>(b)) &&
                    (fullFlags[i] & HB_GLYPH_FLAG_UNSAFE_TO_CONCAT)) {
                    hbPredicted = true;
                    break;
                }
            }
        }

        char verdict[512];
        std::snprintf(verdict, sizeof(verdict),
                      "{\"safe\":%s,\"mode\":%d,\"reason\":\"%s\",\"diff\":%d,"
                      "\"full_glyphs\":%zu,\"part_glyphs\":%zu,\"hb_predicted\":%s,"
                      "\"unsafe_break_glyphs\":%u,\"unsafe_concat_glyphs\":%u}",
                      safe ? "true" : "false", mode, reason.c_str(), diff, full.size(), part.size(),
                      hbPredicted ? "true" : "false", unsafeBreak, unsafeConcat);
        hb_font_destroy(font);
        *json = strdup(verdict);
        return JPDFIUM_OK;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_font_subset(const uint8_t* font_data, int64_t font_len, const uint32_t* codepoints,
                            int32_t num_codepoints, int32_t retain_gids, uint8_t** out_data,
                            int64_t* out_len) {
#ifdef JPDFIUM_HAS_RUST_HARFBUZZ
    return jpdfium_rust_font_subset(font_data, font_len, codepoints, num_codepoints, retain_gids,
                                    out_data, out_len);
#else
    try {
        if (!font_data || font_len <= 0 || !codepoints || num_codepoints <= 0 || !out_data ||
            !out_len) {
            return JPDFIUM_ERR_INVALID;
        }
        std::string sanitized(reinterpret_cast<const char*>(font_data),
                              static_cast<size_t>(font_len));
        jpdfium::font::sanitizeSfntForSubset(sanitized);
        jpdfium::font::ensureUnicodeMicrosoftCmap(sanitized);

        hb_blob_t* blob =
            hb_blob_create(sanitized.data(), static_cast<unsigned int>(sanitized.size()),
                           HB_MEMORY_MODE_READONLY, nullptr, nullptr);
        hb_face_t* face = hb_face_create(blob, 0);
        hb_blob_destroy(blob);
        if (!face) return JPDFIUM_ERR_INVALID;

        hb_subset_input_t* input = hb_subset_input_create_or_fail();
        if (!input) {
            hb_face_destroy(face);
            return JPDFIUM_ERR_NATIVE;
        }

        hb_set_t* unicodeSet = hb_subset_input_unicode_set(input);
        for (int32_t i = 0; i < num_codepoints; i++) hb_set_add(unicodeSet, codepoints[i]);
        jpdfium::font::addDefaultSubsetDropTags(input);

        unsigned int flags = HB_SUBSET_FLAGS_GLYPH_NAMES | HB_SUBSET_FLAGS_NOTDEF_OUTLINE;
        if (retain_gids) flags |= HB_SUBSET_FLAGS_RETAIN_GIDS;
        hb_subset_input_set_flags(input, flags);

        hb_face_t* subsetFace = hb_subset_or_fail(face, input);
        hb_subset_input_destroy(input);
        hb_face_destroy(face);
        if (!subsetFace) return JPDFIUM_ERR_NATIVE;

        hb_blob_t* resultBlob = hb_face_reference_blob(subsetFace);
        unsigned int resultLen = 0;
        const char* resultData = hb_blob_get_data(resultBlob, &resultLen);

        *out_len = resultLen;
        if (resultLen == 0) {
            hb_blob_destroy(resultBlob);
            hb_face_destroy(subsetFace);
            return JPDFIUM_ERR_NATIVE;
        }
        *out_data = static_cast<uint8_t*>(malloc(resultLen));
        if (!*out_data) {
            hb_blob_destroy(resultBlob);
            hb_face_destroy(subsetFace);
            return JPDFIUM_ERR_ALLOC;
        }
        memcpy(*out_data, resultData, resultLen);

        hb_blob_destroy(resultBlob);
        hb_face_destroy(subsetFace);
        return JPDFIUM_OK;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
#endif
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
int32_t jpdfium_font_subset(const uint8_t*, int64_t, const uint32_t*, int32_t, int32_t,
                            uint8_t** out, int64_t* len) {
    if (out) *out = nullptr;
    if (len) *len = 0;
    return JPDFIUM_ERR_NOT_FOUND;
}

#endif  // JPDFIUM_HAS_FREETYPE && JPDFIUM_HAS_HARFBUZZ

// Glyph-Level Redaction

#if defined(JPDFIUM_HAS_HARFBUZZ) && defined(JPDFIUM_HAS_ICU)

#ifndef JPDFIUM_HAS_RUST_HARFBUZZ
#include <hb.h>
#include <unicode/ubidi.h>
#include <unicode/unistr.h>
#endif

int32_t jpdfium_redact_glyph_aware(int64_t page, const char** words, int32_t word_count,
                                   uint32_t argb, float padding, uint32_t flags,
                                   int32_t* match_count, char** result_json) {
    try {
        if (!words || word_count <= 0 || !match_count || !result_json) return JPDFIUM_ERR_INVALID;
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
                return 0;
            }
        }
    } bw{};
    bw.version = 1;
    bw.WriteBlock = BufWriter::Write;
    bw.buf = &out;
    const bool ok = FPDF_SaveAsCopy(doc, &bw, FPDF_NO_INCREMENTAL) != 0;
    if (bw.overflowed) return JPDFIUM_ERR_TOO_LARGE;
    return ok ? JPDFIUM_OK : JPDFIUM_ERR_IO;
}

static std::vector<uint8_t> qpdf_write(QPDF& pdf) {
    QPDFWriter writer(pdf);
    writer.setOutputMemory();
    writer.setLinearization(false);
    writer.setCompressStreams(true);
    // Keep regenerated font streams PDF/A compliant: ISO 19005 6.1.7.1-2
    // requires an EOL before the endstream keyword.
    writer.setNewlineBeforeEndstream(true);
    jpdfium_qpdf_internal::WriterLock lock{9};
    writer.write();
    std::shared_ptr<Buffer> buf = writer.getBufferSharedPointer();
    if (!buf) return {};
    size_t sz = buf->getSize();
    std::vector<uint8_t> result(sz);
    if (sz > 0) memcpy(result.data(), buf->getBuffer(), sz);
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

// qpdf_detail entry points used by jpdfium_qpdf_cmap.cpp and
// jpdfium_font_normalizer.cpp; delegate to the implementations above.
namespace jpdfium::qpdf_detail {
bool qpdfSaveFpdf(DocWrapper* w, std::vector<uint8_t>& out) {
    return w && w->core && w->core->doc && qpdf_save_fpdf(w->core->doc, out) == JPDFIUM_OK;
}
std::vector<uint8_t> qpdfWriteBytes(QPDF& pdf) {
    return qpdf_write(pdf);
}
int32_t docwrapperReload(DocWrapper* w, std::vector<uint8_t> const& newBytes) {
    return docwrapper_reload(w, newBytes);
}
}  // namespace jpdfium::qpdf_detail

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
        std::set<int> processed;
        // NOLINTNEXTLINE(performance-for-range-copy) - libqpdf < 11.9 getKey/hasKey are non-const
        for (auto page : pdf.getAllPages()) {
            if (!page.hasKey("/Resources")) continue;
            QPDFObjectHandle resources = page.getKey("/Resources");
            if (!resources.isDictionary()) continue;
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

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include <pugixml.hpp>

namespace {

constexpr size_t kMaxXmpRedactBytes = 8 * 1024 * 1024;
// replaceStreamData retains every replacement until qpdf writes the final
// output. Bound the sum across all metadata streams, not just one packet.
constexpr size_t kMaxXmpReplacementBytes = 64 * 1024 * 1024;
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
        bool hadPrevious;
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
        auto collectMetadata = [&](QPDFObjectHandle owner) {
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
        for (QPDFObjectHandle object : pdf.getAllObjects()) {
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
            *result = strdup(text);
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
            if (!first) json += ',';
            first = false;

            icu::UnicodeString segment;
            utext.extractBetween(start, end, segment);
            std::string segUtf8;
            segment.toUTF8String(segUtf8);
            std::string escaped = jpdfium::font::jsonEscape(segUtf8);

            char buf[4096];
            std::snprintf(buf, sizeof(buf), "{\"start\":%d,\"end\":%d,\"text\":\"%s\"}", start, end,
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

        icu::UnicodeString visual(length, 0, 0);
        int32_t runCount = ubidi_countRuns(bidi, &status);
        int32_t visPos = 0;

        for (int32_t i = 0; i < runCount; i++) {
            int32_t logStart = 0, runLen = 0;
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

#else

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
