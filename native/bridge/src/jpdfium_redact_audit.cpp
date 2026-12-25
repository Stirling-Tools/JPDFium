// jpdfium_redact_audit.cpp - audits and the crop operation.
//
// Post-pass audits proving no content survives where it must not, plus
// jpdfium_crop_remove_content, which shares their geometry helpers.

#include <epdf_redact.h>
#include <fpdf_annot.h>
#include <fpdf_edit.h>
#include <fpdf_flatten.h>
#include <fpdf_save.h>
#include <fpdf_text.h>
#include <fpdfview.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "jpdfium.h"
#include "jpdfium_internal.h"
#include "jpdfium_redact_internal.h"

bool auditNoSurvivorsInRegion(FPDF_PAGE page, const std::vector<FS_RECTF>& regions,
                              const std::vector<FPDF_PAGEOBJECT>& exclude) {
    if (regions.empty()) return true;
    std::unordered_set<FPDF_PAGEOBJECT> excluded(exclude.begin(), exclude.end());

    auto checkObj = [&](auto& self, FPDF_PAGEOBJECT obj, const FS_MATRIX& toPage,
                        int depth) -> bool {
        if (!obj || depth > kMaxFormNesting || excluded.count(obj)) return true;
        int type = FPDFPageObj_GetType(obj);
        if (type != FPDF_PAGEOBJ_TEXT && type != FPDF_PAGEOBJ_IMAGE && type != FPDF_PAGEOBJ_PATH &&
            type != FPDF_PAGEOBJ_SHADING && type != FPDF_PAGEOBJ_FORM)
            return true;

        if (type == FPDF_PAGEOBJ_PATH) {
            int fillMode = 0;
            FPDF_BOOL stroke = 0;
            if (FPDFPath_GetDrawMode(obj, &fillMode, &stroke) && fillMode == FPDF_FILLMODE_NONE &&
                !stroke) {
                return true;
            }
        }

        if (type == FPDF_PAGEOBJ_FORM) {
            int childCount = FPDFFormObj_CountObjects(obj);
            FS_MATRIX childToPage = toPage;
            FS_MATRIX own;
            if (FPDFPageObj_GetMatrix(obj, &own)) childToPage = concatMatrix(own, toPage);
            for (int ci = 0; ci < childCount; ci++) {
                FPDF_PAGEOBJECT child = FPDFFormObj_GetObject(obj, ci);
                if (!child) continue;
                if (!self(self, child, childToPage, depth + 1)) return false;
            }
            return true;
        }

        float ol, ob, or_, ot;
        if (!FPDFPageObj_GetBounds(obj, &ol, &ob, &or_, &ot)) return true;
        float tol = ol, tob = ob, tor = or_, tot = ot;
        if (depth > 0) {
            const float corners[4][2] = {{ol, ob}, {or_, ob}, {or_, ot}, {ol, ot}};
            tol = std::numeric_limits<float>::max();
            tob = std::numeric_limits<float>::max();
            tor = std::numeric_limits<float>::lowest();
            tot = std::numeric_limits<float>::lowest();
            for (const auto& c : corners) {
                float tx = toPage.a * c[0] + toPage.c * c[1] + toPage.e;
                float ty = toPage.b * c[0] + toPage.d * c[1] + toPage.f;
                tol = std::min(tol, tx);
                tob = std::min(tob, ty);
                tor = std::max(tor, tx);
                tot = std::max(tot, ty);
            }
        }

        for (auto& r : regions) {
            if (isFullyContained(tol, tob, tor, tot, r.left, r.bottom, r.right, r.top)) {
                return false;
            }
            if (type == FPDF_PAGEOBJ_TEXT &&
                overlapRatio(tol, tob, tor, tot, r.left, r.bottom, r.right, r.top) > 0.50f) {
                return false;
            }
        }
        return true;
    };

    int objCount = FPDFPage_CountObjects(page);
    for (int i = 0; i < objCount; i++) {
        FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
        if (!obj) continue;
        if (!checkObj(checkObj, obj, kIdentityMatrix, 0)) return false;
    }
    return true;
}

// Redaction

// Crop fast-path test: every content-bearing leaf must lie inside the crop.
// Form objects are never bound-tested (FPDFPageObj_GetBounds is unreliable
// for them); their children are checked recursively instead.
static bool pageContentInsideCrop(FPDF_PAGEOBJECT obj, const FS_MATRIX& toPage, float l, float b,
                                  float r, float t, int depth) {
    if (!obj || depth > kMaxFormNesting) return false;
    if (FPDFPageObj_GetType(obj) == FPDF_PAGEOBJ_FORM) {
        int children = FPDFFormObj_CountObjects(obj);
        if (children <= 0) return false;  // empty or unparsed: cannot verify
        FS_MATRIX own;
        if (!FPDFPageObj_GetMatrix(obj, &own)) return false;
        FS_MATRIX childToPage = concatMatrix(own, toPage);
        for (int i = 0; i < children; i++) {
            if (!pageContentInsideCrop(FPDFFormObj_GetObject(obj, i), childToPage, l, b, r, t,
                                       depth + 1)) {
                return false;
            }
        }
        return true;
    }
    float cl, cb, cr, ct;
    if (!FPDFPageObj_GetBounds(obj, &cl, &cb, &cr, &ct)) return false;
    const float corners[4][2] = {{cl, cb}, {cr, cb}, {cr, ct}, {cl, ct}};
    float tl = std::numeric_limits<float>::max();
    float tb = std::numeric_limits<float>::max();
    float tr = std::numeric_limits<float>::lowest();
    float tt = std::numeric_limits<float>::lowest();
    for (const auto& c : corners) {
        float tx = toPage.a * c[0] + toPage.c * c[1] + toPage.e;
        float ty = toPage.b * c[0] + toPage.d * c[1] + toPage.f;
        tl = std::min(tl, tx);
        tb = std::min(tb, ty);
        tr = std::max(tr, tx);
        tt = std::max(tt, ty);
    }
    return isFullyContained(tl, tb, tr, tt, l, b, r, t);
}

// A word is a run of printable, non-generated characters. Removal decisions use
// the word's aggregate bounds, not individual glyph origins: a word that is
// only partly outside the keep region survives whole.
struct TextWord {
    int firstChar = 0;
    int charCount = 0;
    float l = std::numeric_limits<float>::max();
    float b = std::numeric_limits<float>::max();
    float r = std::numeric_limits<float>::lowest();
    float t = std::numeric_limits<float>::lowest();
    bool reliable = true;  // false when a glyph box fell back to its origin
};

// Char indices live in one contiguous vector rather than one vector per word:
// a page with hundreds of words otherwise allocates once per word.
struct TextWords {
    std::vector<TextWord> words;
    std::vector<int> charIndices;
};

static bool addCharToWord(FPDF_TEXTPAGE textPage, int ci, TextWord& word, TextWords& all) {
    double dl, dr, db, dt;
    float l, r, b, t;
    bool haveBox = FPDFText_GetCharBox(textPage, ci, &dl, &dr, &db, &dt);
    if (haveBox) {
        l = static_cast<float>(dl);
        r = static_cast<float>(dr);
        b = static_cast<float>(db);
        t = static_cast<float>(dt);
    } else {
        double ox, oy;
        if (!FPDFText_GetCharOrigin(textPage, ci, &ox, &oy)) return false;
        l = r = static_cast<float>(ox);
        b = t = static_cast<float>(oy);
        word.reliable = false;
    }
    word.l = std::min(word.l, l);
    word.b = std::min(word.b, b);
    word.r = std::max(word.r, r);
    word.t = std::max(word.t, t);
    all.charIndices.push_back(ci);
    ++word.charCount;
    return true;
}

static void buildTextWords(FPDF_TEXTPAGE textPage, TextWords& all) {
    all.words.clear();
    all.charIndices.clear();
    if (!textPage) return;
    const int count = FPDFText_CountChars(textPage);
    all.words.reserve(static_cast<size_t>(count) / 8 + 1);
    all.charIndices.reserve(static_cast<size_t>(count));
    TextWord current;
    FPDF_PAGEOBJECT currentObject = nullptr;
    auto flush = [&] {
        if (current.charCount > 0) {
            all.words.push_back(current);
            current = TextWord();
        }
        currentObject = nullptr;
    };
    for (int ci = 0; ci < count; ci++) {
        const unsigned int unicode = FPDFText_GetUnicode(textPage, ci);
        if (FPDFText_IsGenerated(textPage, ci) == 1 || unicode <= 0x20 || unicode == 0xA0) {
            flush();
            continue;
        }
        // A new text object starts a new word: separate BT/ET blocks without
        // an explicit space must not merge into one huge bbox.
        FPDF_PAGEOBJECT object = FPDFText_GetTextObject(textPage, ci);
        if (currentObject && object != currentObject) flush();
        currentObject = object;
        if (current.charCount == 0) current.firstChar = static_cast<int>(all.charIndices.size());
        if (!addCharToWord(textPage, ci, current, all)) flush();
    }
    flush();
}

static bool fullyOutside(float l, float b, float r, float t, const FS_RECTF& keep) {
    return !rectsOverlap(l, b, r, t, keep.left, keep.bottom, keep.right, keep.top);
}

// After the fission pass nothing may remain fully outside the keep region:
// every word must intersect it and every content-bearing object (clip paths
// exempt) must too. A false result is a loud REDACT_INCOMPLETE at the call site.
static bool auditNoContentOutsideCrop(FPDF_PAGE page, const FS_RECTF& keep,
                                      FPDF_TEXTPAGE textPage) {
    // 1. Words: a word that touches the keep region may retain glyphs outside
    //    it (straddling words are preserved whole); a word wholly outside must
    //    be gone.
    if (textPage) {
        TextWords textWords;
        buildTextWords(textPage, textWords);
        for (const TextWord& word : textWords.words) {
            if (fullyOutside(word.l, word.b, word.r, word.t, keep)) return false;
        }
    }

    // 2. Objects: every content-bearing object must intersect the crop
    //    (pixel-erased images keep their bounds).
    //    A generic recursive lambda (not std::function) keeps this allocation
    //    free, matching the rest of the crop hot path.
    auto walk = [&](auto& self, FPDF_PAGEOBJECT obj, const FS_MATRIX& toPage, int depth) -> bool {
        if (depth > kMaxFormNesting) return true;
        int type = FPDFPageObj_GetType(obj);
        if (type != FPDF_PAGEOBJ_TEXT && type != FPDF_PAGEOBJ_IMAGE && type != FPDF_PAGEOBJ_PATH &&
            type != FPDF_PAGEOBJ_SHADING && type != FPDF_PAGEOBJ_FORM) {
            return true;
        }
        if (type == FPDF_PAGEOBJ_PATH) {
            int fillMode = 0;
            FPDF_BOOL stroke = 0;
            if (FPDFPath_GetDrawMode(obj, &fillMode, &stroke) && fillMode == FPDF_FILLMODE_NONE &&
                !stroke) {
                return true;  // clip path: paints nothing
            }
        }
        if (type == FPDF_PAGEOBJ_FORM) {
            // FPDFPageObj_GetBounds is unreliable for form objects (it can
            // return a degenerate box), so the form's own bbox is not
            // audited; every content-bearing child is checked recursively
            // with its reliable bounds instead.
            int childCount = FPDFFormObj_CountObjects(obj);
            FS_MATRIX childToPage = toPage;
            FS_MATRIX own;
            if (FPDFPageObj_GetMatrix(obj, &own)) childToPage = concatMatrix(own, toPage);
            for (int ci = 0; ci < childCount; ci++) {
                FPDF_PAGEOBJECT child = FPDFFormObj_GetObject(obj, ci);
                if (!child) continue;
                if (!self(self, child, childToPage, depth + 1)) return false;
            }
            return true;
        }
        float l, b, r, t;
        if (!FPDFPageObj_GetBounds(obj, &l, &b, &r, &t)) return true;
        // A text object with a zero-width or zero-height box has no painted
        // glyphs left (EPDF can leave an empty shell after removing its
        // chars). The word audit above covers every real character.
        if (type == FPDF_PAGEOBJ_TEXT && ((r - l) <= 0.01f || (t - b) <= 0.01f)) return true;
        if (!((r - l) <= 0.01f && (t - b) <= 0.01f)) {
            const float corners[4][2] = {{l, b}, {r, b}, {r, t}, {l, t}};
            float tMinX = std::numeric_limits<float>::max();
            float tMinY = std::numeric_limits<float>::max();
            float tMaxX = std::numeric_limits<float>::lowest();
            float tMaxY = std::numeric_limits<float>::lowest();
            for (const auto& c : corners) {
                float tx = toPage.a * c[0] + toPage.c * c[1] + toPage.e;
                float ty = toPage.b * c[0] + toPage.d * c[1] + toPage.f;
                if (tx < tMinX) tMinX = tx;
                if (ty < tMinY) tMinY = ty;
                if (tx > tMaxX) tMaxX = tx;
                if (ty > tMaxY) tMaxY = ty;
            }
            if (!rectsOverlap(tMinX, tMinY, tMaxX, tMaxY, keep.left, keep.bottom, keep.right,
                              keep.top)) {
                return false;
            }
        }
        return true;
    };

    int objCount = FPDFPage_CountObjects(page);
    for (int i = 0; i < objCount; i++) {
        FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
        if (!obj) continue;
        if (!walk(walk, obj, kIdentityMatrix, 0)) return false;
    }
    return true;
}

int32_t jpdfium_crop_remove_content_ex(int64_t page, float x, float y, float w, float h,
                                       float margin) noexcept {
    PageWrapper* pw = decodePage(page);
    if (!pw || !pw->page) return JPDFIUM_ERR_INVALID;
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h) ||
        w <= 0.0f || h <= 0.0f || !std::isfinite(margin) || margin < 0.0f)
        return JPDFIUM_ERR_INVALID;
    if (!pageTreeGenerateSafe(pw->core.get())) return JPDFIUM_ERR_NATIVE;

    try {
        const float cL = x, cB = y, cR = x + w, cT = y + h;
        // Content whose bounds touch this region is kept; only content wholly
        // outside it is removed. AUTO (margin 0) protects every word or object
        // that straddles the crop edge.
        const float kL = cL - margin, kB = cB - margin;
        const float kR = cR + margin, kT = cT + margin;
        if (!std::isfinite(cL) || !std::isfinite(cB) || !std::isfinite(cR) || !std::isfinite(cT) ||
            !std::isfinite(kL) || !std::isfinite(kB) || !std::isfinite(kR) || !std::isfinite(kT)) {
            return JPDFIUM_ERR_INVALID;
        }
        const FS_RECTF keepRect = makePageRect(kL, kB, kR, kT);

        const int fastObjCount = FPDFPage_CountObjects(pw->page);
        bool allInside = true;
        for (int i = 0; i < fastObjCount; ++i) {
            FPDF_PAGEOBJECT obj = FPDFPage_GetObject(pw->page, i);
            if (!obj) continue;
            if (!pageContentInsideCrop(obj, kIdentityMatrix, kL, kB, kR, kT, 0)) {
                allInside = false;
                break;
            }
        }
        if (allInside) return JPDFIUM_OK;
        // Wrap tp in a unique_ptr so it is closed on every exit path, including
        // exceptions from objectFissionRedact or vector growth (std::bad_alloc).
        struct TextPageDeleter {
            void operator()(FPDF_TEXTPAGE p) const noexcept {
                if (p) FPDFText_ClosePage(p);
            }
        };
        using TextPagePtr =
            std::unique_ptr<std::remove_pointer<FPDF_TEXTPAGE>::type, TextPageDeleter>;
        TextPagePtr tp(FPDFText_LoadPage(pw->page));
        if (!tp) return JPDFIUM_ERR_REDACT_UNVERIFIABLE;

        // Compute aggregate bounding box covering all page objects and standard page size
        float pageMinX = 0.0f, pageMinY = 0.0f;
        float pageMaxX = static_cast<float>(FPDF_GetPageWidth(pw->page));
        float pageMaxY = static_cast<float>(FPDF_GetPageHeight(pw->page));
        if (pageMaxX <= 0.0f) pageMaxX = kR + 1000.0f;
        if (pageMaxY <= 0.0f) pageMaxY = kT + 1000.0f;

        for (int i = 0; i < fastObjCount; ++i) {
            FPDF_PAGEOBJECT obj = FPDFPage_GetObject(pw->page, i);
            if (!obj) continue;
            float ol, ob, or_, ot;
            if (FPDFPageObj_GetBounds(obj, &ol, &ob, &or_, &ot)) {
                pageMinX = std::min(pageMinX, ol);
                pageMinY = std::min(pageMinY, ob);
                pageMaxX = std::max(pageMaxX, or_);
                pageMaxY = std::max(pageMaxY, ot);
            }
        }

        // Expand bounds to enclose any outer content
        pageMinX -= 100.0f;
        pageMinY -= 100.0f;
        pageMaxX += 100.0f;
        pageMaxY += 100.0f;

        // Define the 4 outer margin bounding boxes around the keep region. They
        // partition everything outside it, so they also double as the erase
        // regions for partially visible images.
        struct MarginBox {
            float l, b, r, t;
        };
        MarginBox margins[4];
        int marginCount = 0;
        if (kL > pageMinX) margins[marginCount++] = {pageMinX, pageMinY, kL, pageMaxY};
        if (kR < pageMaxX) margins[marginCount++] = {kR, pageMinY, pageMaxX, pageMaxY};
        if (kB > pageMinY) margins[marginCount++] = {kL, pageMinY, kR, kB};
        if (kT < pageMaxY) margins[marginCount++] = {kL, kT, kR, pageMaxY};

        // Select whole words: a word that touches the keep region survives,
        // including glyphs that fall outside it. Only words wholly outside are
        // redacted. This is what keeps a half-out word (or a glyph whose origin
        // is outside but whose box reaches inside) intact.
        const int count = FPDFText_CountChars(tp.get());
        if (count < 0) return JPDFIUM_ERR_REDACT_UNVERIFIABLE;
        std::vector<char> redactChar(static_cast<size_t>(count), 0);
        TextWords textWords;
        buildTextWords(tp.get(), textWords);
        const std::vector<TextWord>& words = textWords.words;
        for (const TextWord& word : words) {
            if (fullyOutside(word.l, word.b, word.r, word.t, keepRect)) {
                for (int k = 0; k < word.charCount; ++k) {
                    const int ci = textWords.charIndices[word.firstChar + k];
                    if (ci >= 0 && ci < count) redactChar[static_cast<size_t>(ci)] = 1;
                }
            }
        }

        // EPDF removes glyphs whose boxes intersect a region. Build regions
        // from the wholly-outside word boxes and merge same-line neighbours
        // into bounded runs. Retained words split runs, so a straddling word's
        // glyphs are never covered. The plain margins would remove the outside
        // half of a word that must survive, so they remain only the
        // fission/erase regions.
        std::vector<MarginBox> redactedBoxes;
        auto subtractWordBox = [](std::vector<MarginBox>& regions, float wl, float wb, float wr,
                                  float wt) -> bool {
            std::vector<MarginBox> out;
            out.reserve(std::min<size_t>(regions.size() + 4, 36));
            for (const MarginBox& r : regions) {
                if (!rectsOverlap(r.l, r.b, r.r, r.t, wl, wb, wr, wt)) {
                    out.push_back(r);
                } else {
                    if (wl > r.l) out.push_back({r.l, r.b, std::min(r.r, wl), r.t});
                    if (wr < r.r) out.push_back({std::max(r.l, wr), r.b, r.r, r.t});
                    const float midL = std::max(r.l, wl);
                    const float midR = std::min(r.r, wr);
                    if (wt < r.t) out.push_back({midL, std::max(r.b, wt), midR, r.t});
                    if (wb > r.b) out.push_back({midL, r.b, midR, std::min(r.t, wb)});
                }
                if (out.size() > 32) return false;
            }
            regions.swap(out);
            return true;
        };
        bool unreliableBounds = false;
        bool epdfSafe = true;
        std::vector<const TextWord*> straddlingWords;
        std::vector<const TextWord*> retainedWords;
        for (const TextWord& word : words) {
            if (!word.reliable || !std::isfinite(word.l) || !std::isfinite(word.b) ||
                !std::isfinite(word.r) || !std::isfinite(word.t)) {
                unreliableBounds = true;
                continue;
            }
            if (!fullyOutside(word.l, word.b, word.r, word.t, keepRect)) {
                retainedWords.push_back(&word);
                if (!isFullyContained(word.l, word.b, word.r, word.t, kL, kB, kR, kT)) {
                    straddlingWords.push_back(&word);
                }
            }
        }
        auto sortByLeftBuildMaxR = [](std::vector<const TextWord*>& list,
                                      std::vector<float>& prefixMaxR) {
            std::sort(list.begin(), list.end(),
                      [](const TextWord* a, const TextWord* b) { return a->l < b->l; });
            prefixMaxR.resize(list.size());
            float maxR = -std::numeric_limits<float>::infinity();
            for (size_t i = 0; i < list.size(); ++i) {
                maxR = std::max(maxR, list[i]->r);
                prefixMaxR[i] = maxR;
            }
        };
        std::vector<float> straddlingMaxR;
        std::vector<float> retainedMaxR;
        if (!unreliableBounds) {
            sortByLeftBuildMaxR(straddlingWords, straddlingMaxR);
            sortByLeftBuildMaxR(retainedWords, retainedMaxR);
            constexpr size_t kMaxSubtractChecks = 65536;
            size_t subtractChecks = 0;
            for (const TextWord& word : words) {
                if (!fullyOutside(word.l, word.b, word.r, word.t, keepRect)) continue;
                std::vector<MarginBox> wordRegions{{word.l, word.b, word.r, word.t}};
                auto upper =
                    std::upper_bound(straddlingWords.begin(), straddlingWords.end(), word.r,
                                     [](float wr, const TextWord* s) { return wr < s->l; });
                for (size_t j = static_cast<size_t>(upper - straddlingWords.begin()); j > 0;) {
                    --j;
                    if (straddlingMaxR[j] < word.l) break;
                    if (++subtractChecks > kMaxSubtractChecks) {
                        epdfSafe = false;
                        break;
                    }
                    const TextWord* straddling = straddlingWords[j];
                    if (!rectsOverlap(word.l, word.b, word.r, word.t, straddling->l, straddling->b,
                                      straddling->r, straddling->t)) {
                        continue;
                    }
                    if (!subtractWordBox(wordRegions, straddling->l, straddling->b, straddling->r,
                                         straddling->t)) {
                        epdfSafe = false;
                        break;
                    }
                }
                if (!epdfSafe) break;
                for (const MarginBox& region : wordRegions) {
                    if (region.r > region.l && region.t > region.b) {
                        redactedBoxes.push_back(region);
                    }
                }
            }
        }

        std::vector<MarginBox> epdfRegions;
        if (epdfSafe && !unreliableBounds && !redactedBoxes.empty()) {
            std::sort(redactedBoxes.begin(), redactedBoxes.end(),
                      [](const MarginBox& a, const MarginBox& b) {
                          if (a.b != b.b) return a.b < b.b;
                          return a.l < b.l;
                      });
            constexpr size_t kMaxMergeChecks = 65536;
            size_t mergeChecks = 0;
            auto hitsRetained = [&](const MarginBox& box) -> bool {
                auto upper =
                    std::upper_bound(retainedWords.begin(), retainedWords.end(), box.r,
                                     [](float br, const TextWord* w) { return br < w->l; });
                for (size_t j = static_cast<size_t>(upper - retainedWords.begin()); j > 0;) {
                    --j;
                    if (retainedMaxR[j] < box.l) break;
                    if (++mergeChecks > kMaxMergeChecks) return true;  // conservative: skip merge
                    const TextWord* word = retainedWords[j];
                    if (rectsOverlap(box.l, box.b, box.r, box.t, word->l, word->b, word->r,
                                     word->t)) {
                        return true;
                    }
                }
                return false;
            };
            epdfRegions.reserve(std::min<size_t>(redactedBoxes.size(), 513));
            std::vector<size_t> active;
            constexpr float kMergeGap = 6.0f;
            for (const MarginBox& box : redactedBoxes) {
                // Drop active regions whose top is already at or below box.b;
                // because boxes arrive in non-decreasing b order, they can never
                // overlap any subsequent box vertically.
                size_t keep = 0;
                for (size_t idx : active) {
                    if (epdfRegions[idx].t > box.b) active[keep++] = idx;
                }
                active.resize(keep);

                bool merged = false;
                for (size_t idx : active) {
                    MarginBox& region = epdfRegions[idx];
                    if (std::min(region.t, box.t) - std::max(region.b, box.b) <= 0.0f) continue;
                    if (box.l > region.r + kMergeGap || box.r < region.l - kMergeGap) continue;
                    MarginBox candidate{std::min(region.l, box.l), std::min(region.b, box.b),
                                        std::max(region.r, box.r), std::max(region.t, box.t)};
                    if (hitsRetained(candidate)) continue;
                    region = candidate;
                    merged = true;
                    break;
                }
                if (!merged) {
                    if (epdfRegions.size() >= 512) {
                        epdfSafe = false;
                        break;
                    }
                    active.push_back(epdfRegions.size());
                    epdfRegions.push_back(box);
                }
            }
        }

        std::vector<TextMatch> matches;
        matches.reserve(static_cast<size_t>(marginCount) + 1);
        for (int mi = 0; mi < marginCount; mi++) {
            TextMatch m;
            m.bboxL = margins[mi].l;
            m.bboxB = margins[mi].b;
            m.bboxR = margins[mi].r;
            m.bboxT = margins[mi].t;
            matches.push_back(std::move(m));
        }
        std::vector<int> unassigned;
        for (int i = 0; i < count; ++i) {
            if (!redactChar[static_cast<size_t>(i)]) continue;
            double ox, oy;
            if (!FPDFText_GetCharOrigin(tp.get(), i, &ox, &oy)) {
                unassigned.push_back(i);
                continue;
            }
            bool assigned = false;
            for (int mi = 0; mi < marginCount; mi++) {
                const MarginBox& mb = margins[mi];
                if (ox >= mb.l && ox <= mb.r && oy >= mb.b && oy <= mb.t) {
                    matches[mi].charIndices.push_back(i);
                    assigned = true;
                    break;
                }
            }
            if (!assigned) unassigned.push_back(i);
        }
        if (!unassigned.empty()) {
            // Rotated or degenerate glyph boxes can miss the margin partitions;
            // keep a fallback box so the selected chars are still redacted.
            TextMatch m;
            m.bboxL = std::numeric_limits<float>::max();
            m.bboxB = std::numeric_limits<float>::max();
            m.bboxR = std::numeric_limits<float>::lowest();
            m.bboxT = std::numeric_limits<float>::lowest();
            for (int ci : unassigned) {
                double l, r, b, t;
                if (FPDFText_GetCharBox(tp.get(), ci, &l, &r, &b, &t)) {
                    m.bboxL = std::min(m.bboxL, static_cast<float>(l));
                    m.bboxB = std::min(m.bboxB, static_cast<float>(b));
                    m.bboxR = std::max(m.bboxR, static_cast<float>(r));
                    m.bboxT = std::max(m.bboxT, static_cast<float>(t));
                }
            }
            m.charIndices = std::move(unassigned);
            matches.push_back(std::move(m));
        }

        bool anythingToRemove = false;
        for (const auto& m : matches) {
            if (!m.charIndices.empty()) {
                anythingToRemove = true;
                break;
            }
        }
        if (!anythingToRemove) {
            const int objCount = FPDFPage_CountObjects(pw->page);
            for (int i = 0; i < objCount; ++i) {
                FPDF_PAGEOBJECT obj = FPDFPage_GetObject(pw->page, i);
                if (!obj) continue;
                if (FPDFPageObj_GetType(obj) == FPDF_PAGEOBJ_TEXT) continue;
                if (!pageContentInsideCrop(obj, kIdentityMatrix, kL, kB, kR, kT, 0)) {
                    anythingToRemove = true;
                    break;
                }
            }
        }
        if (!anythingToRemove) {
            return JPDFIUM_OK;
        }

        // Detect whether the page contains Form XObjects or straddling text /
        // images / paths. EmbedPDF's redact annotation application destroys
        // whole objects whose bounding box intersects the annotation rect.
        // Straddling words must be fissioned so their outside glyphs survive;
        // straddling images need pixel erase, paths need clipping, and forms
        // need recursive descent. For fully inside/outside text, EPDF
        // redaction provides pristine font preservation.
        bool hasForms = false;
        for (int i = 0; i < fastObjCount; ++i) {
            FPDF_PAGEOBJECT obj = FPDFPage_GetObject(pw->page, i);
            if (!obj) continue;
            int type = FPDFPageObj_GetType(obj);
            if (type == FPDF_PAGEOBJ_FORM) {
                hasForms = true;
                break;
            }
            if (type == FPDF_PAGEOBJ_IMAGE || type == FPDF_PAGEOBJ_PATH) {
                float ol, ob, or_, ot;
                if (FPDFPageObj_GetBounds(obj, &ol, &ob, &or_, &ot)) {
                    // Check if it straddles the keep region: intersects both
                    // the inside and the outside.
                    bool overlaps = rectsOverlap(ol, ob, or_, ot, kL, kB, kR, kT);
                    bool fullyInside = isFullyContained(ol, ob, or_, ot, kL, kB, kR, kT);
                    if (overlaps && !fullyInside) {
                        break;
                    }
                }
            }
        }

        // EPDF handles text removal well; forms are left to the fission path
        // because their streams need write-back. Too many split regions is
        // worse than the fallback, so keep the region set bounded.
        const bool epdfText = epdfSafe && !hasForms && !unreliableBounds && !epdfRegions.empty() &&
                              epdfRegions.size() <= 512 && pageSafeForEpdfRedact(pw->page);

        // Apply EPDF redactions in batches on the merged outside-word regions
        // so each underlying image/content stream is rewritten once per batch
        // rather than once per word box. Non-text content is then handled by
        // fission with skipTextObjects=true.
        bool epdfOk = epdfText;
        bool epdfMutated = false;
        if (epdfOk) {
            constexpr size_t kRedactApplyChunk = 16;
            std::vector<FPDF_ANNOTATION> annots;
            annots.reserve(kRedactApplyChunk);
            for (size_t chunkStart = 0; chunkStart < epdfRegions.size();
                 chunkStart += kRedactApplyChunk) {
                const size_t chunkEnd =
                    std::min(epdfRegions.size(), chunkStart + kRedactApplyChunk);
                const int before = FPDFPage_GetAnnotCount(pw->page);
                annots.clear();
                bool createOk = true;
                for (size_t ri = chunkStart; ri < chunkEnd; ++ri) {
                    const MarginBox& mb = epdfRegions[ri];
                    if (mb.r <= mb.l || mb.t <= mb.b) continue;
                    FPDF_ANNOTATION annot = FPDFPage_CreateAnnot(pw->page, FPDF_ANNOT_REDACT);
                    if (!annot) {
                        createOk = false;
                        break;
                    }
                    FS_RECTF rect;
                    rect.left = mb.l;
                    rect.bottom = mb.b;
                    rect.right = mb.r;
                    rect.top = mb.t;
                    FPDFAnnot_SetRect(annot, &rect);
                    annots.push_back(annot);
                }
                if (!createOk) {
                    for (FPDF_ANNOTATION annot : annots) FPDFPage_CloseAnnot(annot);
                    const int after = FPDFPage_GetAnnotCount(pw->page);
                    for (int idx = after - 1; idx >= before; --idx) {
                        FPDFPage_RemoveAnnot(pw->page, idx);
                    }
                    epdfOk = false;
                    break;
                }
                if (annots.empty()) continue;
                uint32_t rem = 0;
                FPDF_BOOL ok = EPDFPage_ApplyRedactions(pw->page, annots.data(),
                                                        static_cast<int>(annots.size()), &rem);
                for (FPDF_ANNOTATION annot : annots) FPDFPage_CloseAnnot(annot);
                if (!ok) {
                    const int after = FPDFPage_GetAnnotCount(pw->page);
                    if (chunkStart == 0 && after == before + static_cast<int>(annots.size())) {
                        for (int idx = after - 1; idx >= before; --idx) {
                            FPDFPage_RemoveAnnot(pw->page, idx);
                        }
                    }
                    // Treat any failed apply as potentially mutating so the fallback
                    // never reuses pre-EPDF text state.
                    epdfMutated = true;
                    epdfOk = false;
                    break;
                }
                epdfMutated = true;
            }
        }

        auto markCropIncomplete = [&]() {
            if (pw->core) {
                pw->core->contentRedacted = true;
                pw->core->strictCropMutatedFailedPages.insert(pw->pageIndex);
            }
        };

        if (!epdfOk && epdfMutated) {
            // tp and matches describe the pre-EPDF page; page may be partially mutated so never
            // reuse them and block saves via strictCropMutatedFailedPages.
            markCropIncomplete();
            return JPDFIUM_ERR_REDACT_INCOMPLETE;
        }

        if (epdfOk) {
            if (marginCount > 0 && pw->core) pw->core->contentRedacted = true;
            if (!FPDFPage_GenerateContent(pw->page)) {
                markCropIncomplete();
                return JPDFIUM_ERR_NATIVE;
            }
            // Refresh text page handle after EPDF content mutation; reset() closes the old one.
            tp.reset(FPDFText_LoadPage(pw->page));
            if (!tp) {
                markCropIncomplete();
                return JPDFIUM_ERR_REDACT_UNVERIFIABLE;
            }

            // Run fission with skipTextObjects = true to handle non-text objects
            // (pixel-erasing images outside crop, clipping path vectors)
            int32_t rc =
                objectFissionRedact(pw->doc, pw->page, tp.get(), matches, 0xFFFFFFFF, pw->core,
                                    pw->pageIndex, nullptr, &keepRect, /*skipTextObjects=*/true);
            if (rc != JPDFIUM_OK) {
                markCropIncomplete();
                return rc;
            }
        } else {
            // Fallback: full Object Fission if EPDF redactions were not available
            bool refusedUnmodified = false;
            int32_t rc = objectFissionRedact(pw->doc, pw->page, tp.get(), matches, 0xFFFFFFFF,
                                             pw->core, pw->pageIndex, nullptr, &keepRect,
                                             /*skipTextObjects=*/false, &refusedUnmodified);
            if (rc != JPDFIUM_OK) {
                if (!refusedUnmodified) markCropIncomplete();
                return rc;
            }
        }

        // Audit that nothing content-bearing remains fully outside the keep region.
        FPDF_TEXTPAGE audit = FPDFText_LoadPage(pw->page);
        if (!audit) return JPDFIUM_ERR_REDACT_UNVERIFIABLE;
        bool auditOk = auditNoContentOutsideCrop(pw->page, keepRect, audit);
        FPDFText_ClosePage(audit);
        if (!auditOk) return JPDFIUM_ERR_REDACT_INCOMPLETE;
        return JPDFIUM_OK;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int32_t jpdfium_crop_remove_content(int64_t page, float x, float y, float w, float h) noexcept {
    return jpdfium_crop_remove_content_ex(page, x, y, w, h, 0.0f);
}
