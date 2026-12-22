// jpdfium_sanitize.cpp - Post-redaction document sanitization.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "jpdfium_internal.h"

#ifdef JPDFIUM_HAS_QPDF

#include <qpdf/Buffer.hh>
#include <qpdf/BufferInputSource.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFExc.hh>
#include <qpdf/QPDFNumberTreeObjectHelper.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFTokenizer.hh>
#include <qpdf/QPDFWriter.hh>

#include "jpdfium_qpdf_writer_lock.h"

#ifdef JPDFIUM_HAS_PUGIXML
#include <pugixml.hpp>
#endif

namespace {

struct SanitizeStats {
    int fontsSubset = 0;
    int fontsSubsetSkipped = 0;  // e.g. Type1 programs hb-subset cannot process
    int tounicodeFiltered = 0;
    int tounicodeSkipped = 0;  // unparseable CMaps (reported, not silent)
    int annotsRemoved = 0;
    int outlinesBlanked = 0;
    int fieldsBlanked = 0;
    bool xmpScrubbed = false;
    bool infoRemoved = false;
    bool structTreeRemoved = false;
};

std::string statsToJson(const SanitizeStats& st) {
    std::ostringstream os;
    os << "{\"fonts_subset\":" << st.fontsSubset
       << ",\"fonts_subset_skipped\":" << st.fontsSubsetSkipped
       << ",\"tounicode_filtered\":" << st.tounicodeFiltered
       << ",\"tounicode_skipped\":" << st.tounicodeSkipped
       << ",\"annots_removed\":" << st.annotsRemoved
       << ",\"outlines_blanked\":" << st.outlinesBlanked
       << ",\"fields_blanked\":" << st.fieldsBlanked
       << ",\"xmp_scrubbed\":" << (st.xmpScrubbed ? "true" : "false")
       << ",\"info_removed\":" << (st.infoRemoved ? "true" : "false")
       << ",\"struct_tree_removed\":" << (st.structTreeRemoved ? "true" : "false") << '}';
    return os.str();
}

// Case-insensitive ASCII substring search (metadata/annot text matching).
inline char foldAscii(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}
std::string asciiLower(const std::string& in) {
    std::string out = in;
    for (char& c : out) c = foldAscii(c);
    return out;
}
bool containsAsciiIgnoreCase(const std::string& hay, const std::string& needle) {
    if (needle.empty() || needle.size() > hay.size()) return false;
    // Small literals avoid heap allocation; larger needles reuse std::string::find's
    // optimized substring search so repeated prefixes cannot go quadratic.
    if (needle.size() <= 32 && hay.size() <= 1024) {
        auto it = std::search(hay.begin(), hay.end(), needle.begin(), needle.end(),
                              [](char a, char b) { return foldAscii(a) == foldAscii(b); });
        return it != hay.end();
    }
    return asciiLower(hay).find(asciiLower(needle)) != std::string::npos;
}
bool containsAnyLiteral(const std::string& hay, const std::vector<std::string>& lits) {
    if (hay.empty() || lits.empty()) return false;
    if (lits.size() > 1 && hay.size() > 128) {
        const std::string loweredHay = asciiLower(hay);
        for (const auto& l : lits) {
            if (!l.empty() && l.size() <= loweredHay.size() &&
                loweredHay.find(asciiLower(l)) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
    for (const auto& l : lits)
        if (containsAsciiIgnoreCase(hay, l)) return true;
    return false;
}

// ---- content stream tokenizer: collect (font, charcodes) used ----

struct ContentScan {
    // resource name -> raw byte strings shown with that font. Code WIDTH is
    // decided later per font (from its ToUnicode CMap, or /Subtype /Type0):
    // strings are consumed as 1-byte codes or 2-byte big-endian pairs.
    std::map<std::string, std::vector<std::string>> fontStrings;
    // Form XObject resource names invoked via Do in any scanned content
    // stream (union across scopes, widening only). Used to refuse saves
    // only for undecodable forms that are actually reached.
    std::set<std::string> invokedForms;
    // Undecodable form XObjects by object id -> every resource alias seen
    // for it. Refusal is deferred until all scans of the page complete so
    // nested invocations and later aliases are accounted for.
    std::map<std::string, std::set<std::string>> undecodableForms;
};

// Used codes for one font: 1-byte codes, or aligned big-endian 2-byte pairs
// for CID fonts (codeBytes == 2).
std::set<int> usedCodesFor(const std::vector<std::string>& strs, int codeBytes) {
    std::set<int> codes;
    for (const auto& s : strs) {
        if (codeBytes == 2) {
            for (size_t i = 0; i + 1 < s.size(); i += 2) {
                codes.insert((static_cast<unsigned char>(s[i]) << 8) |
                             static_cast<unsigned char>(s[i + 1]));
            }
        } else {
            for (size_t i = 0; i < s.size(); i++) {
                codes.insert(static_cast<unsigned char>(s[i]));
            }
        }
    }
    return codes;
}

void scanContentStream(const std::string& data, ContentScan& out) {
    QPDFTokenizer tok;
    // Borrow |data| instead of copying it into the input source.
    Buffer borrowed(reinterpret_cast<unsigned char*>(const_cast<char*>(data.data())), data.size());
    auto is = std::make_shared<BufferInputSource>("content", &borrowed, false);
    // Last non-number token: the font resource name for Tf. qpdf's tokenizer
    // reports NAMES (tt_name, e.g. "/FXF1") separately from tt_word, and the
    // font SIZE is a number - so the name immediately preceding "Tf" is the
    // last name/word token seen.
    std::string curFont;
    std::string lastNonNumber;

    while (true) {
        QPDFTokenizer::Token t = tok.readToken(is, "content", true);
        QPDFTokenizer::token_type_e tt = t.getType();
        if (tt == QPDFTokenizer::tt_eof || tt == QPDFTokenizer::tt_bad) break;
        if (tt == QPDFTokenizer::tt_space || tt == QPDFTokenizer::tt_comment) continue;

        if (tt == QPDFTokenizer::tt_word) {
            const std::string& w = t.getValue();
            if (w == "Tf") {
                // PDF syntax: <fontname> <size> Tf.
                curFont = lastNonNumber;
            } else if (w == "Do") {
                // PDF syntax: <formname> Do.
                out.invokedForms.insert(lastNonNumber);
            }
            lastNonNumber = w;
        } else if (tt == QPDFTokenizer::tt_name) {
            // Resource dict keys are stored without the leading slash; the
            // tokenizer includes it.
            const std::string& nm = t.getValue();
            lastNonNumber = (!nm.empty() && nm[0] == '/') ? nm.substr(1) : nm;
        } else if (tt == QPDFTokenizer::tt_string) {
            // PDF places the STRING BEFORE its show operator (Tj/'/"),
            // and TJ arrays interleave strings and numbers. Attributing every
            // string token to the current font (when one is set) is a
            // deliberate superset: strings outside show operators only widen
            // the used set, and keeping an entry that is still used costs
            // nothing while dropping a live mapping breaks extraction.
            const std::string& s = t.getValue();
            if (!curFont.empty()) {
                out.fontStrings[curFont].push_back(s);
            }
        }
    }
}

std::shared_ptr<Buffer> streamData(QPDFObjectHandle obj) {
    if (!obj.isStream()) return nullptr;
    try {
        return obj.getStreamData(qpdf_dl_generalized);
    } catch (const std::exception&) {
        // qpdf throws std::runtime_error from stream decoding too. Treat
        // every decode failure alike. Callers already null-check.
        return nullptr;
    }
}

// Strict variant for callers where a skipped stream would silently
// produce wrong results (content scans feeding the ToUnicode filter,
// annotation-contents literal checks, metadata scrubbing): a present
// stream that cannot be decoded refuses the save instead of being
// treated as empty. Non-streams keep the lenient nullptr contract.
std::shared_ptr<Buffer> streamDataRequired(QPDFObjectHandle obj, const char* what) {
    auto buf = streamData(obj);
    if (!buf && obj.isStream()) {
        throw std::runtime_error(std::string("undecodable ") + what);
    }
    return buf;
}

// ---- ToUnicode CMap parsing (bfchar / bfrange) ----

struct CmapEntry {
    int code = -1;  // source charcode
    int codeBytes = 1;
    std::string utf16be;  // destination UTF-16BE bytes
};

enum class CmapParseStatus : std::uint8_t { Parsed, Unsupported, BudgetExceeded };

// NOTE: qpdf's tokenizer returns the DECODED BYTES of hex strings in
// getValue(), so CMap operands arrive as raw byte strings and are consumed
// as such (no hex re-parse). bfchar/bfrange operands are required to be hex
// strings by the PDF spec, which makes this exact.
CmapParseStatus parseToUnicode(const std::shared_ptr<Buffer>& buf, std::vector<CmapEntry>& out) {
    if (!buf) return CmapParseStatus::Unsupported;
    const unsigned char* data = buf->getBuffer();
    const size_t dataSize = buf->getSize();
    QPDFTokenizer tok;
    // Reuse the already-decoded stream buffer rather than copying it.
    auto is = std::make_shared<BufferInputSource>("tounicode", buf.get(), false);

    // Line-number index: bfchar/bfrange entries are one per LINE, so an entry
    // is flushed when the token stream crosses a newline.
    std::vector<size_t> lineStarts;
    if (lineStarts.empty()) lineStarts.push_back(0);
    for (size_t i = 0; i < dataSize; i++)
        if (data[i] == '\n') lineStarts.push_back(i + 1);
    auto lineOf = [&](qpdf_offset_t pos) -> size_t {
        if (pos <= 0) return 0;
        auto it = std::upper_bound(lineStarts.begin(), lineStarts.end(), static_cast<size_t>(pos));
        return static_cast<size_t>(it - lineStarts.begin()) - 1;
    };

    constexpr size_t kMaxToUnicodeEntries = 1u << 20;
    constexpr size_t kMaxToUnicodeDestBytes = size_t{4} * size_t{1024} * size_t{1024};
    enum class CmapSection : std::uint8_t { None, BfChar, BfRange };
    CmapSection section = CmapSection::None;
    std::vector<std::string> pendingHex;
    size_t pendingLine = 0;
    size_t totalDestBytes = 0;
    bool havePending = false;
    bool overflow = false;

    auto flushBfChar = [&]() {
        if (pendingHex.size() >= 2) {
            const std::string& codeBytes = pendingHex[0];
            const std::string& uniBytes = pendingHex[1];
            if (!codeBytes.empty() && codeBytes.size() <= 2) {
                if (out.size() >= kMaxToUnicodeEntries ||
                    uniBytes.size() > kMaxToUnicodeDestBytes - totalDestBytes) {
                    overflow = true;
                } else {
                    uint32_t code = 0;
                    for (unsigned char c : codeBytes) code = (code << 8) | c;
                    totalDestBytes += uniBytes.size();
                    out.push_back(CmapEntry{static_cast<int>(code),
                                            static_cast<int>(codeBytes.size()), uniBytes});
                }
            }
        }
        pendingHex.clear();
        havePending = false;
    };
    auto flushBfRange = [&]() {
        if (pendingHex.size() >= 3) {
            const std::string& loBytes = pendingHex[0];
            const std::string& hiBytes = pendingHex[1];
            const std::string& uniBytes = pendingHex[2];
            if (!loBytes.empty() && loBytes.size() <= 2 && loBytes.size() == hiBytes.size() &&
                !uniBytes.empty()) {
                uint32_t lo = 0, hi = 0;
                for (unsigned char c : loBytes) lo = (lo << 8) | c;
                for (unsigned char c : hiBytes) hi = (hi << 8) | c;
                if (lo <= hi && hi <= 0xFFFFu) {
                    const uint32_t span = hi - lo + 1u;
                    if (out.size() + span > kMaxToUnicodeEntries) {
                        overflow = true;
                    } else if (pendingHex.size() == 3) {
                        // consecutive form: lo..hi -> u..u+n (increment trailing UTF-16BE unit,
                        // keeping any prefix bytes for surrogate pairs or ligatures).
                        if (uniBytes.size() == 1 || (uniBytes.size() % 2) == 0) {
                            std::string baseUb =
                                (uniBytes.size() == 1) ? std::string{'\0', uniBytes[0]} : uniBytes;
                            const size_t n = baseUb.size();
                            const uint32_t lastUnit =
                                (static_cast<uint32_t>(static_cast<unsigned char>(baseUb[n - 2]))
                                 << 8) |
                                static_cast<uint32_t>(static_cast<unsigned char>(baseUb[n - 1]));
                            if (lastUnit <= 0xFFFFu - (span - 1u)) {
                                if (n > (kMaxToUnicodeDestBytes - totalDestBytes) / span) {
                                    overflow = true;
                                } else {
                                    for (uint32_t off = 0; off < span; ++off) {
                                        const uint32_t u = lastUnit + off;
                                        std::string ub = baseUb;
                                        ub[n - 2] = static_cast<char>((u >> 8) & 0xFFu);
                                        ub[n - 1] = static_cast<char>(u & 0xFFu);
                                        totalDestBytes += n;
                                        out.push_back(CmapEntry{static_cast<int>(lo + off),
                                                                static_cast<int>(loBytes.size()),
                                                                std::move(ub)});
                                    }
                                }
                            }
                        }
                    } else {
                        // list form: pendingHex[2..] are the unicodes
                        for (uint32_t off = 0, k = 2;
                             off < span && k < static_cast<uint32_t>(pendingHex.size());
                             ++off, ++k) {
                            if (pendingHex[k].size() > kMaxToUnicodeDestBytes - totalDestBytes) {
                                overflow = true;
                                break;
                            }
                            totalDestBytes += pendingHex[k].size();
                            out.push_back(CmapEntry{static_cast<int>(lo + off),
                                                    static_cast<int>(loBytes.size()),
                                                    pendingHex[k]});
                        }
                    }
                }
            }
        }
        pendingHex.clear();
        havePending = false;
    };

    while (true) {
        QPDFTokenizer::Token t = tok.readToken(is, "tounicode", true);
        QPDFTokenizer::token_type_e tt = t.getType();
        if (tt == QPDFTokenizer::tt_eof || tt == QPDFTokenizer::tt_bad) break;
        if (tt == QPDFTokenizer::tt_space || tt == QPDFTokenizer::tt_comment) continue;
        // InputSource::getLastOffset() points at the beginning of the last
        // token read (QPDFTokenizer::readToken contract).
        size_t line = lineOf(is->getLastOffset());
        // A newline inside an entry group terminates the current entry.
        if (havePending && line != pendingLine) {
            if (section == CmapSection::BfChar)
                flushBfChar();
            else if (section == CmapSection::BfRange)
                flushBfRange();
        }
        if (tt == QPDFTokenizer::tt_word) {
            const std::string& w = t.getValue();
            if (w == "beginbfchar") {
                flushBfRange();
                section = CmapSection::BfChar;
            } else if (w == "beginbfrange") {
                flushBfChar();
                section = CmapSection::BfRange;
            } else if (w == "endbfchar") {
                flushBfChar();
                section = CmapSection::None;
            } else if (w == "endbfrange") {
                flushBfRange();
                section = CmapSection::None;
            } else if (w.starts_with("begin")) {
                // unrelated section: flush pending entries and ignore it
                flushBfChar();
                flushBfRange();
                section = CmapSection::None;
            }
        } else if (tt == QPDFTokenizer::tt_string) {
            if (section != CmapSection::None) {
                pendingHex.push_back(t.getValue());
                pendingLine = line;
                havePending = true;
            }
        }
    }
    if (section == CmapSection::BfChar)
        flushBfChar();
    else if (section == CmapSection::BfRange)
        flushBfRange();
    if (overflow) return CmapParseStatus::BudgetExceeded;
    return out.empty() ? CmapParseStatus::Unsupported : CmapParseStatus::Parsed;
}

// Rebuild a ToUnicode CMap keeping only entries whose charcode is in |used|.
std::string rebuildCmap(const std::vector<CmapEntry>& entries, const std::set<int>& used) {
    std::vector<const CmapEntry*> kept;
    for (const auto& e : entries)
        if (used.count(e.code)) kept.push_back(&e);
    // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order)
    std::sort(kept.begin(), kept.end(), [](const CmapEntry* a, const CmapEntry* b) {
        if (a->codeBytes != b->codeBytes) return a->codeBytes < b->codeBytes;
        if (a->code != b->code) return a->code < b->code;
        return a->utf16be < b->utf16be;
    });
    std::ostringstream os;
    os << "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
          "/CIDSystemInfo << /Registry (JPDFium) /Ordering (Redact) /Supplement 0 >> def\n"
          "/CMapName /JPDFium-Redact def\n/CMapType 2 def\n";
    static const char* hexd = "0123456789ABCDEF";
    os << kept.size() << " beginbfchar\n";
    for (const auto* e : kept) {
        os << '<';
        if (e->codeBytes == 1) {
            os << hexd[(e->code >> 4) & 0xF] << hexd[e->code & 0xF];
        } else {
            os << hexd[(e->code >> 12) & 0xF] << hexd[(e->code >> 8) & 0xF]
               << hexd[(e->code >> 4) & 0xF] << hexd[e->code & 0xF];
        }
        os << "> <";
        for (unsigned char c : e->utf16be) os << hexd[(c >> 4) & 0xF] << hexd[c & 0xF];
        os << ">\n";
    }
    os << "endbfchar\nendcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";
    return os.str();
}

void blankStringValue(QPDFObjectHandle obj, const std::string& key,
                      const std::vector<std::string>& lits, int& counter) {
    if (!obj.hasKey(key)) return;
    QPDFObjectHandle v = obj.getKey(key);
    std::string s = v.isString() ? v.getUTF8Value() : std::string();
    if (!s.empty() && containsAnyLiteral(s, lits)) {
        obj.replaceKey(key, QPDFObjectHandle::newString(""));
        counter++;
    }
}

void removeActionKeys(QPDFObjectHandle obj) {
    if (obj.isDictionary()) {
        obj.removeKey("/AA");
        obj.removeKey("/OpenAction");
    }
}

// Iterative walkers with cycle protection. Only indirect objects enter
// the visited set (their objgen is a stable identity); direct objects
// share objgen 0 0 and form an acyclic tree, so they are always walked.
// No depth cap: the worklist lives on the heap, and the visited set
// bounds total work by the indirect-object count, so deep acyclic trees
// are fully sanitized instead of silently skipped.
void walkOutlines(const QPDFObjectHandle& outline, const std::vector<std::string>& lits,
                  SanitizeStats& st) {
    std::set<std::string> visited;
    std::vector<QPDFObjectHandle> worklist;
    if (outline.isDictionary()) worklist.push_back(outline.getKey("/First"));
    while (!worklist.empty()) {
        QPDFObjectHandle item = worklist.back();
        worklist.pop_back();
        if (!item.isDictionary()) continue;
        if (item.isIndirect() && !visited.insert(item.getObjGen().unparse()).second) continue;
        blankStringValue(item, "/Title", lits, st.outlinesBlanked);
        worklist.push_back(item.getKey("/Next"));
        worklist.push_back(item.getKey("/First"));
    }
}

void walkFormFields(const QPDFObjectHandle& field, const std::vector<std::string>& lits,
                    SanitizeStats& st) {
    std::set<std::string> visited;
    std::vector<QPDFObjectHandle> worklist{field};
    while (!worklist.empty()) {
        QPDFObjectHandle cur = worklist.back();
        worklist.pop_back();
        if (!cur.isDictionary()) continue;
        if (cur.isIndirect() && !visited.insert(cur.getObjGen().unparse()).second) continue;
        blankStringValue(cur, "/V", lits, st.fieldsBlanked);
        blankStringValue(cur, "/RV", lits, st.fieldsBlanked);
        QPDFObjectHandle kids = cur.getKey("/Kids");
        if (kids.isArray()) {
            for (int i = 0; i < kids.getArrayNItems(); i++)
                worklist.push_back(kids.getArrayItem(i));
        }
    }
}

#ifdef JPDFIUM_HAS_PUGIXML
// Blank every XML text node and attribute whose value contains a redacted
// literal (surgical XMP surgery); always replace the Producer claim
// (carrying the source Producer into a redacted file is a forensic lie).
void scrubXmpXml(std::string& xml, const std::vector<std::string>& lits) {
    pugi::xml_document doc;
    if (!doc.load_buffer(xml.data(), xml.size(), pugi::parse_default)) return;
    bool changed = false;
    for (pugi::xpath_node xn : doc.select_nodes("//node()")) {
        pugi::xml_node node = xn.node();
        for (pugi::xml_attribute attr : node.attributes()) {
            std::string v = attr.value();
            if (containsAnyLiteral(v, lits)) {
                attr.set_value("");
                changed = true;
            }
        }
        // Elements whose direct text (PCDATA) echoes a redacted literal.
        if (node.type() == pugi::node_element && node.first_child() &&
            node.first_child().type() == pugi::node_pcdata) {
            std::string v = node.first_child().value();
            if (containsAnyLiteral(v, lits)) {
                node.first_child().set_value("");
                changed = true;
            }
        }
    }
    for (pugi::xpath_node xn : doc.select_nodes("//*[local-name()='Producer']")) {
        pugi::xml_node node = xn.node();
        std::string v = node.text().get();
        if (v != "JPDFium redaction engine") {
            node.text().set("JPDFium redaction engine");
            changed = true;
        }
    }
    if (changed) {
        std::ostringstream os;
        doc.save(os);
        xml = os.str();
    }
}
#endif

// Recursively scan a resource scope: the scope's own content plus every
// reachable Form XObject. Codes accumulate in ONE global name->codes union
// because a font may be referenced under different resource names in
// different scopes (page vs. nested forms), and a name collision only
// widens the used set - the safe direction (keeping a mapping that is
// still used costs nothing; dropping one that survives breaks extraction).
void scanResourceScope(const QPDFObjectHandle& res, ContentScan& globalScan,
                       std::set<std::string>& visitedObjs, int depth) {
    if (depth > 12 || !res.isDictionary()) return;
    // Form XObjects in this scope.
    if (res.hasKey("/XObject") && res.getKey("/XObject").isDictionary()) {
        QPDFObjectHandle xos = res.getKey("/XObject");
        for (const auto& [name, xo] : xos.ditems()) {
            if (!xo.isStream()) continue;
            std::string id = xo.getObjGen().unparse();
            const std::string key = (!name.empty() && name[0] == '/') ? name.substr(1) : name;
            if (visitedObjs.count(id)) {
                // Alias of an already-scanned form: if it was undecodable,
                // this name may be the invoked one - record it for the
                // deferred refusal check.
                auto recorded = globalScan.undecodableForms.find(id);
                if (recorded != globalScan.undecodableForms.end()) recorded->second.insert(key);
                continue;
            }
            visitedObjs.insert(id);
            QPDFObjectHandle xoDict = xo.isStream() ? xo.getDict() : xo;
            // Image XObjects carry no content stream to scan, and strict
            // decoding rejects valid DCTDecode data; skip before decoding.
            const bool isImage = xoDict.hasKey("/Subtype") && xoDict.getKey("/Subtype").isName() &&
                                 xoDict.getKey("/Subtype").getName() == "/Image";
            if (isImage) continue;
            auto buf = streamData(xo);
            if (!buf) {
                // Undecodable stream: record it (with this alias) and
                // defer the refusal decision until every invocation in
                // the page has been scanned; an unreferenced corrupt
                // form must not block the save.
                globalScan.undecodableForms[id].insert(key);
                continue;
            }
            {
                // Form content resolves font names through the FORM's own
                // resources when present, else the enclosing scope's.
                QPDFObjectHandle formRes =
                    xoDict.hasKey("/Resources") ? xoDict.getKey("/Resources") : res;
                auto scanBuf = [&](const QPDFObjectHandle& s) {
                    auto b = streamDataRequired(s, "form content stream");
                    if (b)
                        scanContentStream(std::string(reinterpret_cast<const char*>(b->getBuffer()),
                                                      b->getSize()),
                                          globalScan);
                };
                if (xoDict.hasKey("/Contents")) {
                    QPDFObjectHandle fc = xoDict.getKey("/Contents");
                    if (fc.isArray()) {
                        for (int i = 0; i < fc.getArrayNItems(); i++) scanBuf(fc.getArrayItem(i));
                    } else if (fc.isStream()) {
                        scanBuf(fc);
                    }
                } else {
                    // Form XObjects may omit /Subtype entirely (writers rely
                    // on the resource being invoked via Do); images were
                    // already excluded above.
                    scanBuf(xo);
                }
                scanResourceScope(formRes, globalScan, visitedObjs, depth + 1);
            }
        }
    }
}

// Form child text objects promoted/fissioned to page level reference fonts
// that were originally in the Form XObject's private /Resources. Ensure the
// page-level /Resources /Font dictionary contains all reachable form fonts.
void propagateFormFontsToPage(QPDFObjectHandle pageRes, const QPDFObjectHandle& scopeRes,
                              std::set<std::string>& visited, int depth) {
    if (depth > 12 || !scopeRes.isDictionary()) return;
    if (scopeRes.hasKey("/XObject") && scopeRes.getKey("/XObject").isDictionary()) {
        QPDFObjectHandle xos = scopeRes.getKey("/XObject");
        for (const auto& [name, xo] : xos.ditems()) {
            if (!xo.isStream()) continue;
            std::string id = xo.getObjGen().unparse();
            if (visited.count(id)) continue;
            visited.insert(id);
            QPDFObjectHandle xoDict = xo.isStream() ? xo.getDict() : xo;
            if (xoDict.hasKey("/Resources") && xoDict.getKey("/Resources").isDictionary()) {
                QPDFObjectHandle formRes = xoDict.getKey("/Resources");
                if (formRes.hasKey("/Font") && formRes.getKey("/Font").isDictionary()) {
                    if (!pageRes.hasKey("/Font")) {
                        pageRes.replaceKey("/Font", QPDFObjectHandle::newDictionary());
                    }
                    QPDFObjectHandle pageFonts = pageRes.getKey("/Font");
                    if (pageFonts.isDictionary()) {
                        for (const auto& [fontName, fontDict] : formRes.getKey("/Font").ditems()) {
                            if (!pageFonts.hasKey(fontName)) {
                                pageFonts.replaceKey(fontName, fontDict);
                            }
                        }
                    }
                }
                propagateFormFontsToPage(pageRes, formRes, visited, depth + 1);
            }
        }
    }
}

}  // namespace

int sanitizeRedactedPdf(const uint8_t* input, size_t inputLen, const DocCore& core,
                        std::vector<uint8_t>& out, std::string& reportJson) {
    SanitizeStats st;
    try {
        QPDF q;
        q.setSuppressWarnings(true);
        q.processMemoryFile("redacted.pdf", reinterpret_cast<const char*>(input), inputLen);

        const std::vector<std::string>& lits = core.redactedLiterals;
        const std::vector<RedactZone>& zones = core.redactZones;

        QPDFObjectHandle trailer = q.getTrailer();
        QPDFObjectHandle root = (trailer.hasKey("/Root") && trailer.getKey("/Root").isDictionary())
                                    ? trailer.getKey("/Root")
                                    : QPDFObjectHandle();

        // 2. /Info scrub.
        if (trailer.hasKey("/Info")) {
            trailer.removeKey("/Info");
            st.infoRemoved = true;
        }

        // 7. Structure tree strip (ActualText is a verbatim text copy).
        // Per ISO 32000-1 Table 28 these sit on the Catalog (/Root); also
        // strip any non-standard duplicate on the trailer.
        if (root.isDictionary() && root.hasKey("/StructTreeRoot")) {
            root.removeKey("/StructTreeRoot");
            st.structTreeRemoved = true;
        }
        if (trailer.hasKey("/StructTreeRoot")) {
            trailer.removeKey("/StructTreeRoot");
            st.structTreeRemoved = true;
        }
        if (root.isDictionary() && root.hasKey("/MarkInfo")) root.removeKey("/MarkInfo");
        if (trailer.hasKey("/MarkInfo")) trailer.removeKey("/MarkInfo");

        // XMP surgery via pugixml; wholesale removal when unavailable.
        // Scrub both Catalog (/Root) and non-standard trailer /Metadata,
        // deduplicating if both point to the same indirect stream.
#ifdef JPDFIUM_HAS_PUGIXML
        std::set<QPDFObjGen> scrubbedMeta;
        auto scrubMetaOwner = [&](QPDFObjectHandle owner) {
            if (!owner.isDictionary() || !owner.hasKey("/Metadata")) return;
            QPDFObjectHandle meta = owner.getKey("/Metadata");
            if (meta.isIndirect() && !scrubbedMeta.insert(meta.getObjGen()).second) return;
            auto buf = streamDataRequired(meta, "/Metadata stream");
            if (buf) {
                std::string xml(reinterpret_cast<const char*>(buf->getBuffer()), buf->getSize());
                scrubXmpXml(xml, lits);
                auto newBuf = std::make_shared<Buffer>(xml.size());
                if (!xml.empty()) memcpy(newBuf->getBuffer(), xml.data(), xml.size());
                meta.replaceStreamData(newBuf, QPDFObjectHandle::newNull(),
                                       QPDFObjectHandle::newNull());
                st.xmpScrubbed = true;
            }
        };
        scrubMetaOwner(root);
        scrubMetaOwner(trailer);
#else
        if (root.isDictionary() && root.hasKey("/Metadata")) {
            root.removeKey("/Metadata");
            st.xmpScrubbed = true;  // wholesale
        }
        if (trailer.hasKey("/Metadata")) {
            trailer.removeKey("/Metadata");
            st.xmpScrubbed = true;  // wholesale
        }
#endif

        // Catalog-level actions and dictionaries.
        if (root.isDictionary()) {
            removeActionKeys(root);
            if (root.hasKey("/Names") && root.getKey("/Names").isDictionary()) {
                QPDFObjectHandle names = root.getKey("/Names");
                if (names.hasKey("/EmbeddedFiles")) names.removeKey("/EmbeddedFiles");
                if (names.hasKey("/JavaScript")) names.removeKey("/JavaScript");
            }
            if (root.hasKey("/AcroForm") && root.getKey("/AcroForm").isDictionary()) {
                QPDFObjectHandle acro = root.getKey("/AcroForm");
                if (acro.hasKey("/XFA")) acro.removeKey("/XFA");
                removeActionKeys(acro);
                if (acro.hasKey("/Fields") && acro.getKey("/Fields").isArray()) {
                    QPDFObjectHandle fields = acro.getKey("/Fields");
                    for (int i = 0; i < fields.getArrayNItems(); i++)
                        walkFormFields(fields.getArrayItem(i), lits, st);
                }
            }
            if (root.hasKey("/Outlines")) {
                walkOutlines(root.getKey("/Outlines"), lits, st);
            }
        }

        // Pages: actions, PieceInfo, Thumbs, annotations, content scans.
        std::vector<QPDFObjectHandle> pages = q.getAllPages();
        std::vector<ContentScan> pageScans(pages.size());

        for (size_t pi = 0; pi < pages.size(); pi++) {
            // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
            QPDFObjectHandle page = pages[pi];
            removeActionKeys(page);
            if (page.hasKey("/PieceInfo")) page.removeKey("/PieceInfo");
            if (page.hasKey("/Thumb")) page.removeKey("/Thumb");

            // Annotations.
            if (page.hasKey("/Annots") && page.getKey("/Annots").isArray()) {
                QPDFObjectHandle annots = page.getKey("/Annots");
                std::vector<int> remove;
                for (int ai = 0; ai < annots.getArrayNItems(); ai++) {
                    QPDFObjectHandle a = annots.getArrayItem(ai);
                    if (!a.isDictionary()) continue;
                    bool drop = false;
                    if (a.hasKey("/Rect") && a.getKey("/Rect").isArray() &&
                        a.getKey("/Rect").getArrayNItems() == 4) {
                        double llx = a.getKey("/Rect").getArrayItem(0).getNumericValue();
                        double lly = a.getKey("/Rect").getArrayItem(1).getNumericValue();
                        double urx = a.getKey("/Rect").getArrayItem(2).getNumericValue();
                        double ury = a.getKey("/Rect").getArrayItem(3).getNumericValue();
                        for (const auto& z : zones) {
                            if (z.pageIndex != static_cast<int32_t>(pi)) continue;
                            if (llx <= z.right && urx >= z.left && lly <= z.top &&
                                ury >= z.bottom) {
                                drop = true;
                                break;
                            }
                        }
                    }
                    if (!drop && !lits.empty()) {
                        std::string text;
                        for (const char* key : {"/T", "/Subj"}) {
                            if (a.hasKey(key) && a.getKey(key).isString())
                                text += a.getKey(key).getUTF8Value();
                        }
                        if (a.hasKey("/Contents")) {
                            QPDFObjectHandle v = a.getKey("/Contents");
                            if (v.isString()) text += v.getUTF8Value();
                            auto buf = streamDataRequired(v, "annotation contents stream");
                            if (buf)
                                text.append(reinterpret_cast<const char*>(buf->getBuffer()),
                                            buf->getSize());
                        }
                        if (containsAnyLiteral(text, lits)) drop = true;
                    }
                    if (drop) remove.push_back(ai);
                }
                for (auto it = remove.rbegin(); it != remove.rend(); ++it) {
                    annots.eraseItem(*it);
                    st.annotsRemoved++;
                }
            }

            // Content scan: page streams + form XObject streams.
            if (page.hasKey("/Contents")) {
                QPDFObjectHandle contents = page.getKey("/Contents");
                auto scanOne = [&](const QPDFObjectHandle& s) {
                    auto buf = streamDataRequired(s, "content stream");
                    if (buf)
                        scanContentStream(
                            std::string(reinterpret_cast<const char*>(buf->getBuffer()),
                                        buf->getSize()),
                            pageScans[pi]);
                };
                if (contents.isArray()) {
                    for (int ci = 0; ci < contents.getArrayNItems(); ci++)
                        scanOne(contents.getArrayItem(ci));
                } else {
                    scanOne(contents);
                }
            }
            if (page.hasKey("/Resources")) {
                std::set<std::string> visited;
                scanResourceScope(page.getKey("/Resources"), pageScans[pi], visited, 0);
                // Deferred refusal: an undecodable form that any scanned
                // content (including nested form content) invokes refuses
                // the save; unreferenced corrupt forms are skipped.
                for (const auto& entry : pageScans[pi].undecodableForms) {
                    for (const std::string& alias : entry.second) {
                        if (pageScans[pi].invokedForms.count(alias) > 0) {
                            throw std::runtime_error("undecodable invoked form XObject stream");
                        }
                    }
                }
                std::set<std::string> fontVisited;
                propagateFormFontsToPage(page.getKey("/Resources"), page.getKey("/Resources"),
                                         fontVisited, 0);
            }
        }

        // Fonts: aggregate used codes per unique font dict, then apply
        // ToUnicode filtering and hb-subset erasure ONCE per dict.
        std::map<std::string, QPDFObjectHandle> fontDicts;                  // objgen -> font
        std::map<std::string, std::vector<std::string>> fontStringsByDict;  // objgen -> strings
        for (size_t pi = 0; pi < pages.size(); pi++) {
            // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
            QPDFObjectHandle page = pages[pi];
            if (!page.hasKey("/Resources")) continue;
            QPDFObjectHandle res = page.getKey("/Resources");
            if (!res.isDictionary() || !res.hasKey("/Font")) continue;
            QPDFObjectHandle fonts = res.getKey("/Font");
            if (!fonts.isDictionary()) continue;
            ContentScan& scan = pageScans[pi];
            for (auto [name, font] : fonts.ditems()) {
                if (!font.isDictionary()) continue;
                std::string id = font.getObjGen().unparse();
                // qpdf dict keys carry the leading slash; the content scan
                // strips it (tokenizer names include it).
                std::string resName = (!name.empty() && name[0] == '/') ? name.substr(1) : name;
                fontDicts[id] = font;
                auto it = scan.fontStrings.find(resName);
                if (it != scan.fontStrings.end()) {
                    for (const auto& str : it->second) fontStringsByDict[id].push_back(str);
                }
            }
        }

        for (auto& [id, font] : fontDicts) {
            std::string baseFont =
                font.hasKey("/BaseFont") ? font.getKey("/BaseFont").getName() : std::string();
            // Code width: from the ToUnicode CMap when parseable; otherwise
            // /Subtype /Type0 fonts are 2-byte, everything else 1-byte.
            int codeBytes = 1;
            std::vector<CmapEntry> cmapEntries;
            bool haveMapping = false;
            if (font.hasKey("/ToUnicode")) {
                auto cmapBuf = streamData(font.getKey("/ToUnicode"));
                CmapParseStatus parseStatus = CmapParseStatus::Unsupported;
                if (cmapBuf) {
                    parseStatus = parseToUnicode(cmapBuf, cmapEntries);
                }
                if (parseStatus == CmapParseStatus::BudgetExceeded) {
                    reportJson = "{\"error\":\"tounicode entry limit exceeded\"}";
                    return -1;
                }
                if (parseStatus == CmapParseStatus::Parsed) {
                    haveMapping = true;
                    int c1 = 0, c2 = 0;
                    for (const auto& e : cmapEntries) (e.codeBytes == 2 ? c2 : c1)++;
                    codeBytes = c2 >= c1 ? 2 : 1;
                } else if (font.hasKey("/Subtype") && font.getKey("/Subtype").isName() &&
                           font.getKey("/Subtype").getName() == "/Type0") {
                    codeBytes = 2;
                }
            } else if (font.hasKey("/Subtype") && font.getKey("/Subtype").isName() &&
                       font.getKey("/Subtype").getName() == "/Type0") {
                codeBytes = 2;
            }
            const bool debugSanitize = getenv("JPDFIUM_SANITIZE_DEBUG") != nullptr;
            std::set<int> usedCodes;
            if (font.hasKey("/ToUnicode") || debugSanitize) {
                usedCodes = usedCodesFor(fontStringsByDict[id], codeBytes);
            }
            if (debugSanitize) {
                fprintf(stderr,
                        "[sanitize] font id=%s base=%s strings=%zu used=%zu cb=%d hasTU=%d\n",
                        id.c_str(), baseFont.c_str(), fontStringsByDict[id].size(),
                        usedCodes.size(), codeBytes, font.hasKey("/ToUnicode") ? 1 : 0);
                for (int c : usedCodes)
                    fprintf(stderr, "[sanitize]   code %04X (%c)\n", c,
                            (c >= 32 && c <= 126) ? (char)c : '?');
            }

            // ToUnicode filtering: only with positive evidence of
            // usage (an empty used set cannot prove the font is unused).
            if (font.hasKey("/ToUnicode") && !usedCodes.empty()) {
                if (haveMapping) {
                    QPDFObjectHandle tu = font.getKey("/ToUnicode");
                    std::string rebuilt = rebuildCmap(cmapEntries, usedCodes);
                    auto newBuf = std::make_shared<Buffer>(rebuilt.size());
                    memcpy(newBuf->getBuffer(), rebuilt.data(), rebuilt.size());
                    tu.replaceStreamData(newBuf, QPDFObjectHandle::newNull(),
                                         QPDFObjectHandle::newNull());
                    st.tounicodeFiltered++;
                } else {
                    st.tounicodeSkipped++;
                }
            }

            // Font program erasure: In-place TrueType/CIDFont stream rewriting
            // via hb-subset is unsafe on arbitrary embedded PDF fonts because PDF
            // text operators address glyphs via CIDs / character codes that do not
            // match TrueType Unicode cmaps and can span across multiple page trees.
            // Redacted text content is already removed from the content streams.
            st.fontsSubsetSkipped++;
        }

        // 1. Dead-object purge + full rewrite.
        QPDFWriter w(q);
        w.setOutputMemory();
        jpdfium_qpdf_internal::WriterLock lock{-1};
        w.write();
        std::shared_ptr<Buffer> buf = w.getBufferSharedPointer();
        out.assign(buf->getBuffer(), buf->getBuffer() + buf->getSize());
        reportJson = statsToJson(st);
        return 0;
    } catch (const std::exception& e) {
        reportJson = std::string("{\"error\":\"") + e.what() + "\"}";
        return -1;
    } catch (...) {
        reportJson = std::string("{\"error\":\"unknown exception\"}");
        return -1;
    }
}

namespace {

void dropReplacementTextFromBranch(QPDFObjectHandle element, std::set<QPDFObjGen>& visited) {
    for (int depth = 0; depth < 512 && element.isDictionary(); ++depth) {
        if (element.isIndirect() && !visited.insert(element.getObjGen()).second) return;
        if (!element.hasKey("/S")) return;
        for (const char* key : {"/ActualText", "/Alt", "/E"}) element.removeKey(key);
        element = element.getKey("/P");
    }
}

bool refersToMcid(const QPDFObjectHandle& kid, int mcid) {
    if (kid.isInteger()) return kid.getIntValue() == mcid;
    return kid.isDictionary() && kid.getKey("/MCID").isInteger() &&
           kid.getKey("/MCID").getIntValue() == mcid && !kid.hasKey("/Stm");
}

// False when a cover MCID cannot get its own ParentTree slot. The content
// stream already carries that MCID, so the caller must refuse the save.
bool addCoverFigures(QPDF& q, const QPDFObjectHandle& page, QPDFObjectHandle owners,
                     std::vector<RedactionCoverTag> tags) {
    std::stable_sort(
        tags.begin(), tags.end(),
        [](const RedactionCoverTag& a, const RedactionCoverTag& b) { return a.top > b.top; });
    std::vector<std::pair<size_t, RedactionCoverTag>> rows;
    rows.reserve(tags.size());
    for (size_t i = 0; i < tags.size(); ++i) {
        const bool newRow = i > 0 && tags[i - 1].top - tags[i].top > 2.0f;
        rows.emplace_back(i == 0 ? 0 : rows.back().first + (newRow ? 1 : 0), tags[i]);
    }
    std::stable_sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first < b.first;
        return a.second.left < b.second.left;
    });
    for (size_t i = 0; i < rows.size(); ++i) tags[i] = rows[i].second;
    std::map<int, int> insertedAfter;
    for (const RedactionCoverTag& tag : tags) {
        if (tag.mcid < 0 || tag.mcid > kMaxRedactionCoverMcid) return false;
        if (tag.mcid < owners.getArrayNItems() && !owners.getArrayItem(tag.mcid).isNull())
            return false;
        if (tag.anchorMcid >= owners.getArrayNItems()) continue;
        QPDFObjectHandle owner = owners.getArrayItem(tag.anchorMcid);
        if (!owner.isDictionary() || !owner.hasKey("/S")) continue;

        QPDFObjectHandle kids = owner.getKey("/K");
        if (!kids.isArray()) {
            QPDFObjectHandle wrapped = QPDFObjectHandle::newArray();
            if (!kids.isNull()) wrapped.appendItem(kids);
            owner.replaceKey("/K", wrapped);
            kids = wrapped;
        }
        int at = kids.getArrayNItems();
        for (int i = 0; i < kids.getArrayNItems(); ++i) {
            if (refersToMcid(kids.getArrayItem(i), tag.anchorMcid)) {
                at = i + 1;
                break;
            }
        }
        at += insertedAfter[tag.anchorMcid]++;
        at = std::min(at, kids.getArrayNItems());

        QPDFObjectHandle figure = q.makeIndirectObject(QPDFObjectHandle::newDictionary());
        figure.replaceKey("/Type", QPDFObjectHandle::newName("/StructElem"));
        figure.replaceKey("/S", QPDFObjectHandle::newName("/Figure"));
        figure.replaceKey("/P", owner);
        figure.replaceKey("/Pg", page);
        figure.replaceKey("/K", QPDFObjectHandle::newInteger(tag.mcid));
        figure.replaceKey("/Alt", QPDFObjectHandle::newUnicodeString("Redacted"));
        kids.insertItem(at, figure);

        while (owners.getArrayNItems() <= tag.mcid) owners.appendItem(QPDFObjectHandle::newNull());
        owners.setArrayItem(tag.mcid, figure);
    }
    return true;
}

void markReachable(QPDFObjectHandle root, std::set<QPDFObjGen>& reached) {
    std::vector<QPDFObjectHandle> pending{std::move(root)};
    while (!pending.empty()) {
        QPDFObjectHandle obj = std::move(pending.back());
        pending.pop_back();
        if (obj.isIndirect() && !reached.insert(obj.getObjGen()).second) continue;
        if (obj.isArray()) {
            for (const QPDFObjectHandle& item : obj.getArrayAsVector()) pending.push_back(item);
            continue;
        }
        QPDFObjectHandle dict = obj.isStream() ? obj.getDict() : obj;
        if (!dict.isDictionary()) continue;
        for (const std::string& key : dict.getKeys()) pending.push_back(dict.getKey(key));
    }
}

bool kidHoldsUnusedForm(const QPDFObjectHandle& kid, const std::set<QPDFObjGen>& used) {
    if (!kid.isDictionary() || kid.hasKey("/S")) return false;
    for (const char* key : {"/Stm", "/Obj"}) {
        QPDFObjectHandle target = kid.getKey(key);
        if (target.isStream() && target.isIndirect() &&
            target.getDict().getKey("/Subtype").isNameAndEquals("/Form") &&
            !used.count(target.getObjGen())) {
            return true;
        }
    }
    return false;
}

bool dropUnusedFormKids(QPDFObjectHandle treeRoot, const std::set<QPDFObjGen>& used) {
    bool changed = false;
    std::set<QPDFObjGen> seen;
    std::vector<QPDFObjectHandle> pending{std::move(treeRoot)};
    while (!pending.empty()) {
        QPDFObjectHandle node = std::move(pending.back());
        pending.pop_back();
        if (!node.isDictionary()) continue;
        if (node.isIndirect() && !seen.insert(node.getObjGen()).second) continue;
        QPDFObjectHandle kids = node.getKey("/K");
        if (kids.isArray()) {
            for (int i = kids.getArrayNItems() - 1; i >= 0; --i) {
                QPDFObjectHandle kid = kids.getArrayItem(i);
                if (kidHoldsUnusedForm(kid, used)) {
                    kids.eraseItem(i);
                    changed = true;
                } else if (kid.isDictionary() && kid.hasKey("/S")) {
                    pending.push_back(kid);
                }
            }
        } else if (kidHoldsUnusedForm(kids, used)) {
            node.removeKey("/K");
            changed = true;
        } else if (kids.isDictionary()) {
            pending.push_back(kids);
        }
    }
    return changed;
}

// Marks the tree root and its elements so outside links into the tree (an
// outline /SE, say) stop there instead of making every /Stm look used.
void markStructureNodes(QPDFObjectHandle treeRoot, std::set<QPDFObjGen>& reached) {
    std::vector<QPDFObjectHandle> pending{std::move(treeRoot)};
    while (!pending.empty()) {
        QPDFObjectHandle node = std::move(pending.back());
        pending.pop_back();
        if (!node.isDictionary()) continue;
        if (node.isIndirect() && !reached.insert(node.getObjGen()).second) continue;
        QPDFObjectHandle kids = node.getKey("/K");
        std::vector<QPDFObjectHandle> items =
            kids.isArray() ? kids.getArrayAsVector() : std::vector<QPDFObjectHandle>{kids};
        for (const QPDFObjectHandle& kid : items) {
            if (kid.isDictionary() && kid.hasKey("/S")) pending.push_back(kid);
        }
    }
}

bool dropUnusedStructureForms(QPDF& q) {
    QPDFObjectHandle root = q.getRoot();
    QPDFObjectHandle treeRoot = root.getKey("/StructTreeRoot");
    if (!treeRoot.isDictionary()) return false;
    std::set<QPDFObjGen> used;
    used.insert(root.getObjGen());
    markStructureNodes(treeRoot, used);
    for (const std::string& key : root.getKeys()) {
        if (key != "/StructTreeRoot") markReachable(root.getKey(key), used);
    }
    QPDFObjectHandle trailer = q.getTrailer();
    for (const std::string& key : trailer.getKeys()) {
        if (key != "/Root") markReachable(trailer.getKey(key), used);
    }
    return dropUnusedFormKids(treeRoot, used);
}

}  // namespace

bool rewriteRedactedStructure(const DocCore& core, std::vector<uint8_t>& bytes) {
    if (core.redactedMcids.empty() && core.coverTags.empty() && !core.formContentRedacted)
        return true;
    try {
        QPDF q;
        q.processMemoryFile("redacted-structure.pdf", reinterpret_cast<const char*>(bytes.data()),
                            bytes.size());
        // Corrupt content streams can survive qpdf's reader and then make PDFium
        // dereference a malformed object on reopen. This stage rewrites a
        // security-sensitive structure tree, so fail closed instead of writing
        // bytes that the next parser cannot safely consume.
        if (q.anyWarnings()) return false;
        bool changed = false;
        QPDFObjectHandle treeRoot = q.getRoot().getKey("/StructTreeRoot");
        if ((!core.redactedMcids.empty() || !core.coverTags.empty()) && treeRoot.isDictionary() &&
            treeRoot.getKey("/ParentTree").isDictionary()) {
            changed = true;
            QPDFNumberTreeObjectHelper parentTree(treeRoot.getKey("/ParentTree"), q);
            std::set<QPDFObjGen> visited;
            for (const QPDFObjectHandle& page : q.getAllPages()) {
                const unsigned int pageObjNum = static_cast<unsigned int>(page.getObjectID());
                auto stripped = core.redactedMcids.find(pageObjNum);
                auto covers = core.coverTags.find(pageObjNum);
                if (stripped == core.redactedMcids.end() && covers == core.coverTags.end())
                    continue;
                QPDFObjectHandle key = page.getKey("/StructParents");
                if (!key.isInteger()) continue;
                QPDFObjectHandle owners;
                if (!parentTree.findObject(key.getIntValue(), owners) || !owners.isArray())
                    continue;
                if (stripped != core.redactedMcids.end()) {
                    for (int mcid : stripped->second) {
                        if (mcid < owners.getArrayNItems())
                            dropReplacementTextFromBranch(owners.getArrayItem(mcid), visited);
                    }
                }
                if (covers != core.coverTags.end() &&
                    !addCoverFigures(q, page, owners, covers->second)) {
                    return false;
                }
            }
        }
        if (core.formContentRedacted && dropUnusedStructureForms(q)) changed = true;
        if (!changed) return true;  // nothing to rewrite; keep PDFium's bytes
        QPDFWriter writer(q);
        writer.setOutputMemory();
        {
            jpdfium_qpdf_internal::WriterLock lock{-1};
            writer.write();
        }
        // Warnings can be raised while serializing, after the input check.
        // Never publish a rewritten tree that qpdf itself flagged.
        if (q.anyWarnings()) return false;
        std::shared_ptr<Buffer> out = writer.getBufferSharedPointer();
        if (!out || out->getSize() == 0) return false;
        bytes.assign(out->getBuffer(), out->getBuffer() + out->getSize());
        return true;
    } catch (...) {
        return false;
    }
}

StructurePrune dropUnusedStructureFormsFile(const char* inputPath, std::FILE* output) {
    if (!inputPath || !*inputPath || !output) return StructurePrune::Failed;
    try {
        // processFile keeps stream data file-backed; no document-sized buffer.
        QPDF q;
        q.processFile(inputPath);
        if (!dropUnusedStructureForms(q)) return StructurePrune::Unchanged;
        QPDFWriter writer(q);
        writer.setOutputFile("redacted-structure-out", output, false);
        jpdfium_qpdf_internal::WriterLock lock{-1};
        writer.write();
        return StructurePrune::Rewritten;
    } catch (...) {
        return StructurePrune::Failed;
    }
}

#else  // !JPDFIUM_HAS_QPDF

bool rewriteRedactedStructure(const DocCore& core, std::vector<uint8_t>&) {
    return core.redactedMcids.empty() && core.coverTags.empty() && !core.formContentRedacted;
}

int sanitizeRedactedPdf(const uint8_t*, size_t, const DocCore&, std::vector<uint8_t>&,
                        std::string& reportJson) {
    // Without qpdf the sanitize stage cannot run: loud failure, never a
    // silent skip of a mandated security stage.
    reportJson = "{\"error\":\"sanitize stage unavailable (qpdf not linked)\"}";
    return -1;
}

StructurePrune dropUnusedStructureFormsFile(const char*, std::FILE*) {
    return StructurePrune::Failed;
}

#endif  // JPDFIUM_HAS_QPDF
