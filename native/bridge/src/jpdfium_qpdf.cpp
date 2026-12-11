// jpdfium_qpdf.cpp - In-process qpdf structural optimization (FFM, no CLI).
//
// jpdfium_qpdf_optimize drives the bundled qpdf library entirely in memory via
// its QPDF/QPDFWriter C++ API.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <shared_mutex>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

#include "gb1_cmap.inc"
#include "japan1_cmap.inc"
#include "jpdfium.h"
#include "jpdfium_font_encoding.h"
#include "korea1_cmap.inc"

using namespace jpdfium_font_encoding;

#ifdef JPDFIUM_HAS_QPDF

#include <ft2build.h>
#include <qpdf/Constants.h>
#include <qpdf/DLL.h>

#include <qpdf/Buffer.hh>
#include <qpdf/Pl_Buffer.hh>
#include <qpdf/Pl_Count.hh>
#include <qpdf/Pl_DCT.hh>
#include <qpdf/Pl_Discard.hh>
#include <qpdf/Pl_Flate.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFAcroFormDocumentHelper.hh>
#include <qpdf/QPDFEmbeddedFileDocumentHelper.hh>
#include <qpdf/QPDFExc.hh>
#include <qpdf/QPDFFormFieldObjectHelper.hh>
#include <qpdf/QPDFLogger.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFOutlineDocumentHelper.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageLabelDocumentHelper.hh>
#include <qpdf/QPDFPageObjectHelper.hh>
#include <qpdf/QPDFWriter.hh>
#include <qpdf/QUtil.hh>

#include "jpdfium_qpdf_writer_lock.h"
#include "jpdfium_rust.h"
#include FT_FREETYPE_H
#include FT_CID_H
#include FT_ADVANCES_H
#include FT_FONT_FORMATS_H
#include FT_TRUETYPE_TABLES_H
#ifndef JPDFIUM_HAS_RUST_HARFBUZZ
#include <hb-subset.h>
#include <hb.h>
#endif

namespace {

// Create the output with owner-only permissions on POSIX (CodeQL
// cpp/world-writable-file-creation); Windows has no mode argument here.
//
// Callers pass Java-created staging files, so O_TRUNC (overwrite) is correct
// - but O_NOFOLLOW still refuses a symlink swapped in for the staging file
// after Java created it.
static FILE* createOutputFile(const char* path) {
#ifdef _WIN32
    const auto* utf8 = reinterpret_cast<const char8_t*>(path);
    std::filesystem::path p{std::u8string(utf8)};
    return ::_wfopen(p.c_str(), L"wb");
#else
    int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0) return nullptr;
    FILE* file = ::fdopen(fd, "wb");
    if (!file) ::close(fd);
    return file;
#endif
}

struct QpdfResult {
    std::shared_ptr<Buffer> buffer;
    std::string error;
    bool ok() const {
        return buffer != nullptr;
    }
};

struct OptimizeOptions {
    int32_t flags = 0;
    int32_t compressionLevel = -1;
    int32_t objectStreamMode = -1;
    int32_t streamDataMode = -1;
    int32_t decodeLevel = -1;
    int32_t jpegQuality = -1;
};

using jpdfium_qpdf_internal::WriterLock;

// qpdf's --optimize-images pipeline: converts 8-bit RGB/Gray/CMYK images to
// DCT and recompresses existing DCT data when a quality is supplied.
class ImageOptimizer final : public QPDFObjectHandle::StreamDataProvider {
   public:
    ImageOptimizer(QPDFObjectHandle image, int32_t jpegQuality)
        : image_(std::move(image)),
          decodeLevel_(jpegQuality >= 0 ? qpdf_dl_all : qpdf_dl_specialized) {
        if (jpegQuality >= 0) {
            config_ = Pl_DCT::make_compress_config([jpegQuality](jpeg_compress_struct* cinfo) {
                jpeg_set_quality(cinfo, jpegQuality, FALSE);
            });
        }
    }

    bool evaluate() {
        // Check dictionary metadata before paying for a decode probe.
        ImageInfo info;
        if (!getImageInfo(info)) return false;
        // Null pipeline: tests decodability without producing output.
        if (!image_.pipeStreamData(nullptr, 0, decodeLevel_, true)) return false;
        Pl_Discard discard;
        Pl_Count counter("image-count", &discard);
        auto pipeline = makePipeline(&counter);
        if (!pipeline) return false;
        if (!image_.pipeStreamData(pipeline.get(), 0, decodeLevel_)) return false;
        long long original = image_.getDict().getKey("/Length").getIntValue();
        return counter.getCount() < original;
    }

    void provideStreamData(QPDFObjGen const&, Pipeline* pipeline) override {
        auto p = makePipeline(pipeline);
        if (!p) {
            pipeline->finish();
            return;
        }
        image_.pipeStreamData(p.get(), 0, decodeLevel_, false, false);
    }

   private:
    struct ImageInfo {
        JDIMENSION width = 0;
        JDIMENSION height = 0;
        int components = 0;
        J_COLOR_SPACE colorSpace = JCS_UNKNOWN;
    };

    bool getImageInfo(ImageInfo& info) const {
        QPDFObjectHandle dict = image_.getDict();
        QPDFObjectHandle widthObj = dict.getKey("/Width");
        QPDFObjectHandle heightObj = dict.getKey("/Height");
        if (!(widthObj.isNumber() && heightObj.isNumber())) return false;

        QPDFObjectHandle bits = dict.getKey("/BitsPerComponent");
        if (!(bits.isInteger() && bits.getIntValue() == 8)) return false;

        info.width = widthObj.isInteger() ? widthObj.getUIntValueAsUInt()
                                          : static_cast<JDIMENSION>(widthObj.getNumericValue());
        info.height = heightObj.isInteger() ? heightObj.getUIntValueAsUInt()
                                            : static_cast<JDIMENSION>(heightObj.getNumericValue());

        QPDFObjectHandle colorspaceObj = dict.getKey("/ColorSpace");
        std::string colorspace = colorspaceObj.isName() ? colorspaceObj.getName() : std::string();
        if (colorspace == "/DeviceRGB") {
            info.components = 3;
            info.colorSpace = JCS_RGB;
        } else if (colorspace == "/DeviceGray") {
            info.components = 1;
            info.colorSpace = JCS_GRAYSCALE;
        } else if (colorspace == "/DeviceCMYK") {
            info.components = 4;
            info.colorSpace = JCS_CMYK;
        } else {
            return false;
        }
        return true;
    }

    std::unique_ptr<Pipeline> makePipeline(Pipeline* next) {
        ImageInfo info;
        if (!getImageInfo(info)) return {};
        return std::make_unique<Pl_DCT>("jpg", next, info.width, info.height, info.components,
                                        info.colorSpace, config_.get());
    }

    QPDFObjectHandle image_;
    qpdf_stream_decode_level_e decodeLevel_;
    std::unique_ptr<Pl_DCT::CompressConfig> config_;
};

void optimizeImages(QPDF& pdf, int32_t jpegQuality) {
    QPDFPageDocumentHelper helper{pdf};
    for (auto& page : helper.getAllPages()) {
        page.externalizeInlineImages(0);
        page.forEachImage(
            true, [&pdf, jpegQuality](QPDFObjectHandle& image, QPDFObjectHandle& resources,
                                      std::string const& key) {
                auto optimizer = std::make_shared<ImageOptimizer>(image, jpegQuality);
                if (!optimizer->evaluate()) return;
                QPDFObjectHandle replacement = pdf.newStream();
                replacement.replaceDict(image.getDict().shallowCopy());
                replacement.replaceStreamData(optimizer, QPDFObjectHandle::newName("/DCTDecode"),
                                              QPDFObjectHandle::newNull());
                resources.replaceKey(key, replacement);
            });
    }
}

// Hash a stream's dictionary and raw bytes so only bit-identical image
// XObjects are candidates for deduplication. The dictionary check catches
// images with identical pixels but different color spaces or decode arrays.
size_t imageFingerprint(QPDFObjectHandle& image, std::string& dict) {
    dict = image.getDict().unparse();
    size_t hash = std::hash<std::string>{}(dict);
    auto data = image.getRawStreamData();
    if (data && data->getSize() > 0) {
        const auto* bytes = data->getBuffer();
        uint64_t fnv = 1469598103934665603ULL;
        for (size_t i = 0; i < data->getSize(); ++i) {
            fnv ^= bytes[i];
            fnv *= 1099511628211ULL;
        }
        hash ^= std::hash<uint64_t>{}(fnv) + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
    }
    return hash;
}

bool sameImage(QPDFObjectHandle& left, QPDFObjectHandle& right, std::string const& dict) {
    if (right.getDict().unparse() != dict) return false;
    auto a = left.getRawStreamData();
    auto b = right.getRawStreamData();
    if (!a || !b || a->getSize() != b->getSize()) return false;
    return std::memcmp(a->getBuffer(), b->getBuffer(), a->getSize()) == 0;
}

constexpr int64_t kBilevelMaxPixels = 64LL * 1024 * 1024;
constexpr int64_t kDedupeMaxStreamBytes = 32LL * 1024 * 1024;

bool hasFilter(QPDFObjectHandle& dict, std::string const& filter) {
    if (!dict.hasKey("/Filter")) return false;
    auto value = dict.getKey("/Filter");
    if (value.isName()) return value.getName() == filter;
    if (!value.isArray()) return false;
    for (int i = 0; i < value.getArrayNItems(); ++i) {
        auto item = value.getArrayItem(i);
        if (item.isName() && item.getName() == filter) return true;
    }
    return false;
}

// qpdf recompresses an unreferenced Flate stream on write, so a bilevel
// re-encode must beat the smaller of the current stream and a fresh Flate
// encode of the same decoded pixels.
size_t recompressedFlateSize(Buffer const* decoded) {
    if (decoded == nullptr || decoded->getSize() == 0) return 0;
    Pl_Buffer buffer("bilevel-flate");
    Pl_Flate flate("bilevel-flate", &buffer, Pl_Flate::a_deflate);
    flate.write(decoded->getBuffer(), decoded->getSize());
    flate.finish();
    std::unique_ptr<Buffer> compressed(buffer.getBuffer());
    return compressed ? compressed->getSize() : 0;
}

bool bilevelSmallEnough(int64_t encoded, size_t raw) {
    // Leave a 5% margin: qpdf may recompress an existing Flate stream below
    // the same size, so a codec that barely wins would not justify replacing it.
    return raw > 0 && encoded > 0 && encoded * 100 < static_cast<int64_t>(raw) * 95;
}

// Point every duplicate image resource at the first identical stream. The
// writer then drops the now-unreferenced copies. Duplicate images are common
// in generated documents that repeat a cover, logo, or page background.
void deduplicateImages(QPDF& pdf) {
    QPDFPageDocumentHelper helper{pdf};
    std::unordered_map<size_t, std::vector<QPDFObjectHandle>> seen;
    // A page can reference one indirect image many times. Hashing the same
    // 32 MiB stream for every reference is quadratic work; remember the
    // canonical replacement for each indirect image object instead.
    std::map<QPDFObjGen, QPDFObjectHandle> canonical;
    for (auto& page : helper.getAllPages()) {
        page.forEachImage(true,
                          [&seen, &canonical](QPDFObjectHandle& image, QPDFObjectHandle& xobjDict,
                                              std::string const& key) {
                              QPDFObjGen identity = image.getObjGen();
                              if (identity.isIndirect()) {
                                  auto known = canonical.find(identity);
                                  if (known != canonical.end()) {
                                      if (!image.isSameObjectAs(known->second)) {
                                          xobjDict.replaceKey(key, known->second);
                                      }
                                      return;
                                  }
                              }
                              if (!image.getDict().hasKey("/Length")) return;
                              auto declaredLength = image.getDict().getKey("/Length");
                              if (!declaredLength.isInteger() ||
                                  declaredLength.getIntValue() > kDedupeMaxStreamBytes) {
                                  return;
                              }
                              std::string dict;
                              size_t fingerprint = imageFingerprint(image, dict);
                              auto& bucket = seen[fingerprint];
                              QPDFObjectHandle replacement = image;
                              for (auto& candidate : bucket) {
                                  if (!sameImage(image, candidate, dict)) continue;
                                  replacement = candidate;
                                  break;
                              }
                              if (replacement.isSameObjectAs(image)) {
                                  bucket.push_back(image);
                              } else {
                                  xobjDict.replaceKey(key, replacement);
                              }
                              if (identity.isIndirect()) canonical.emplace(identity, replacement);
                          });
    }
}

extern "C" int32_t jpdfium_rust_encode_ccitt_g4(const uint8_t*, int64_t, int32_t, int32_t, int32_t,
                                                uint8_t**, int64_t*);
extern "C" void jpdfium_rust_free(uint8_t*);

struct RustBuffer {
    uint8_t* ptr = nullptr;
    ~RustBuffer() {
        if (ptr) jpdfium_rust_free(ptr);
    }
    RustBuffer() = default;
    RustBuffer(RustBuffer const&) = delete;
    RustBuffer& operator=(RustBuffer const&) = delete;
};

// Shared eligibility check for the bilevel re-encoders. Both the CCITT and
// JBIG2 passes accept exactly the same images: 1-bit DeviceGray, no mask or
// soft mask, default decode array, no existing DCT/JPX/JBIG2 filter, and a
// pixel count the encoders can handle. Keeping this in one place stops the two
// passes from drifting apart.
struct BilevelImage {
    QPDFObjectHandle dict;
    int width = 0;
    int height = 0;
    std::shared_ptr<Buffer> decoded;
};

bool readBilevelImage(QPDFObjectHandle& image, BilevelImage& out) {
    auto dict = image.getDict();
    if (hasFilter(dict, "/JBIG2Decode") || hasFilter(dict, "/DCTDecode") ||
        hasFilter(dict, "/JPXDecode")) {
        return false;
    }
    if (!dict.hasKey("/Width") || !dict.hasKey("/Height") || !dict.hasKey("/BitsPerComponent")) {
        return false;
    }
    if (dict.getKey("/BitsPerComponent").getIntValue() != 1) return false;
    if (dict.hasKey("/ImageMask") || dict.hasKey("/Mask") || dict.hasKey("/SMask")) {
        return false;
    }
    if (!dict.hasKey("/ColorSpace") || !dict.getKey("/ColorSpace").isName() ||
        dict.getKey("/ColorSpace").getName() != "/DeviceGray") {
        return false;
    }
    if (dict.hasKey("/Decode")) {
        auto decode = dict.getKey("/Decode");
        if (!decode.isArray() || decode.getArrayNItems() != 2 ||
            !decode.getArrayItem(0).isNumber() || !decode.getArrayItem(1).isNumber() ||
            decode.getArrayItem(0).getNumericValue() != 0 ||
            decode.getArrayItem(1).getNumericValue() != 1) {
            return false;
        }
    }
    int64_t widthValue = dict.getKey("/Width").getIntValue();
    int64_t heightValue = dict.getKey("/Height").getIntValue();
    if (widthValue <= 0 || heightValue <= 0 || widthValue > 32768 || heightValue > 32768 ||
        widthValue * heightValue > kBilevelMaxPixels) {
        return false;
    }
    auto decoded = image.getStreamData(qpdf_dl_all);
    if (!decoded) return false;
    size_t rowBytes = (static_cast<size_t>(widthValue) + 7) / 8;
    if (decoded->getSize() < rowBytes * static_cast<size_t>(heightValue)) return false;
    out.dict = std::move(dict);
    out.width = static_cast<int>(widthValue);
    out.height = static_cast<int>(heightValue);
    out.decoded = std::move(decoded);
    return true;
}

// Walks every image on every page once, applying the shared eligibility and
// decode logic and asking `encode` for a replacement. `encode` receives the
// decoded samples and the smallest current encoded size it must beat; returning
// a null handle leaves the image untouched. Repeated indirect images are
// encoded once and the cached replacement is reused for every placement.
template <typename Encode>
int32_t forEachBilevelImage(QPDF& pdf, Encode encode) {
    QPDFPageDocumentHelper helper{pdf};
    std::map<std::string, QPDFObjectHandle> replacements;
    std::set<std::string> attempted;
    int32_t replaced = 0;
    for (auto& page : helper.getAllPages()) {
        page.forEachImage(true, [&](QPDFObjectHandle& image, QPDFObjectHandle& resources,
                                    std::string const& key) {
            try {
                BilevelImage candidate;
                if (!readBilevelImage(image, candidate)) return;
                std::string objectKey =
                    image.isIndirect() ? image.getObjGen().unparse() : std::string();
                if (!objectKey.empty()) {
                    auto cached = replacements.find(objectKey);
                    if (cached != replacements.end()) {
                        resources.replaceKey(key, cached->second);
                        return;
                    }
                    if (!attempted.insert(objectKey).second) return;
                }
                auto raw = image.getRawStreamData();
                if (!raw) return;
                size_t baseline = raw->getSize();
                size_t flateSize = recompressedFlateSize(candidate.decoded.get());
                if (flateSize > 0 && flateSize < baseline) baseline = flateSize;
                QPDFObjectHandle replacement = encode(pdf, candidate, baseline);
                if (replacement.isNull()) return;
                if (!objectKey.empty()) replacements[objectKey] = replacement;
                resources.replaceKey(key, replacement);
                ++replaced;
            } catch (...) {
                // A malformed image must not abort the structural pass.
                return;
            }
        });
    }
    return replaced;
}

// Re-encode 1-bit DeviceGray images as JBIG2 when the page and globals streams
// together are smaller. Returns the number of streams actually replaced.
int32_t encodeBilevelJbig2(QPDF& pdf) {
    return forEachBilevelImage(
        pdf, [](QPDF& pdf, BilevelImage const& image, size_t baseline) -> QPDFObjectHandle {
            RustBuffer pageData;
            RustBuffer globalsData;
            int64_t pageLen = 0;
            int64_t globalsLen = 0;
            if (jpdfium_rust_encode_jbig2(image.decoded->getBuffer(),
                                          static_cast<int64_t>(image.decoded->getSize()),
                                          image.width, image.height, 0, &pageData.ptr, &pageLen,
                                          &globalsData.ptr, &globalsLen) != 0 ||
                pageData.ptr == nullptr || pageLen <= 0) {
                return QPDFObjectHandle::newNull();
            }
            if (!bilevelSmallEnough(pageLen + globalsLen, baseline)) {
                return QPDFObjectHandle::newNull();
            }

            auto replacement = pdf.newStream();
            QPDFObjectHandle dictCopy = image.dict;
            auto replacementDict = dictCopy.shallowCopy();
            replacementDict.removeKey("/Filter");
            replacementDict.removeKey("/DecodeParms");
            replacement.replaceDict(replacementDict);
            QPDFObjectHandle parms = QPDFObjectHandle::newNull();
            if (globalsLen > 0) {
                auto globalsStream = pdf.newStream();
                globalsStream.replaceStreamData(
                    std::string(reinterpret_cast<const char*>(globalsData.ptr),
                                static_cast<size_t>(globalsLen)),
                    QPDFObjectHandle::newNull(), QPDFObjectHandle::newNull());
                auto globalsRef = pdf.makeIndirectObject(globalsStream);
                parms = QPDFObjectHandle::newDictionary();
                parms.replaceKey("/JBIG2Globals", globalsRef);
            }
            replacement.replaceStreamData(std::string(reinterpret_cast<const char*>(pageData.ptr),
                                                      static_cast<size_t>(pageLen)),
                                          QPDFObjectHandle::newName("/JBIG2Decode"), parms);
            return replacement;
        });
}

// Re-encode 1-bit DeviceGray images as CCITT G4 when the encoded stream is
// smaller. Returns the number of streams actually replaced.
int32_t encodeBilevelImages(QPDF& pdf) {
    return forEachBilevelImage(
        pdf, [](QPDF& pdf, BilevelImage const& image, size_t baseline) -> QPDFObjectHandle {
            RustBuffer out;
            int64_t outLen = 0;
            if (jpdfium_rust_encode_ccitt_g4(
                    image.decoded->getBuffer(), static_cast<int64_t>(image.decoded->getSize()),
                    image.width, image.height, 0, &out.ptr, &outLen) != 0 ||
                out.ptr == nullptr || outLen <= 0) {
                return QPDFObjectHandle::newNull();
            }
            if (!bilevelSmallEnough(outLen, baseline)) return QPDFObjectHandle::newNull();

            auto replacement = pdf.newStream();
            QPDFObjectHandle dictCopy = image.dict;
            auto replacementDict = dictCopy.shallowCopy();
            replacementDict.removeKey("/Filter");
            replacementDict.removeKey("/DecodeParms");
            auto parms = QPDFObjectHandle::newDictionary();
            parms.replaceKey("/K", QPDFObjectHandle::newInteger(-1));
            parms.replaceKey("/Columns", QPDFObjectHandle::newInteger(image.width));
            parms.replaceKey("/Rows", QPDFObjectHandle::newInteger(image.height));
            parms.replaceKey("/BlackIs1", QPDFObjectHandle::newBool(false));
            replacement.replaceDict(replacementDict);
            replacement.replaceStreamData(
                std::string(reinterpret_cast<const char*>(out.ptr), static_cast<size_t>(outLen)),
                QPDFObjectHandle::newName("/CCITTFaxDecode"), parms);
            return replacement;
        });
}

// Chromium 445740322: a non-finite or unbounded tiling-pattern step overflows
// the renderer's tile raster dimensions. Clamp the step magnitude to what PDF
// rasterisers accept.
void clampTilingPatternStep(QPDFObjectHandle pattern) {
    // Tiling patterns are streams; isDictionary() is false for them.
    QPDFObjectHandle dict = pattern.isStream() ? pattern.getDict() : pattern;
    if (!dict.isDictionary()) return;
    QPDFObjectHandle type = dict.getKey("/PatternType");
    if (!type.isInteger() || type.getIntValueAsInt() != 1) return;
    for (char const* key : {"/XStep", "/YStep"}) {
        QPDFObjectHandle value = dict.getKey(key);
        bool replace = !value.isNumber();
        double step = value.isNumber() ? value.getNumericValue() : 1.0;
        if (!std::isfinite(step)) {
            step = 1.0;
            replace = true;
        } else if (std::fabs(step) < std::numeric_limits<double>::min()) {
            step = 1.0;
            replace = true;
        } else if (std::fabs(step) > 32767.0) {
            step = std::copysign(32767.0, step);
            replace = true;
        }
        if (replace) dict.replaceKey(key, QPDFObjectHandle::newReal(step, 4));
    }
}

void clampPatternsInResources(QPDFObjectHandle const& resources, std::set<QPDFObjGen>& seen,
                              int depth) {
    if (!resources.isDictionary() || depth > 32) return;
    if (resources.isIndirect() && !seen.insert(resources.getObjGen()).second) return;
    try {
        QPDFObjectHandle patterns = resources.getKey("/Pattern");
        if (patterns.isDictionary()) {
            for (auto const& entry : patterns.getDictAsMap()) {
                QPDFObjectHandle pattern = entry.second;
                if (pattern.isIndirect() && !seen.insert(pattern.getObjGen()).second) continue;
                clampTilingPatternStep(pattern);
                if (pattern.isStream())
                    clampPatternsInResources(pattern.getDict().getKey("/Resources"), seen,
                                             depth + 1);
            }
        }
        QPDFObjectHandle xobjects = resources.getKey("/XObject");
        if (xobjects.isDictionary()) {
            for (auto const& entry : xobjects.getDictAsMap()) {
                QPDFObjectHandle xobject = entry.second;
                if (!xobject.isStream()) continue;
                if (xobject.isIndirect() && !seen.insert(xobject.getObjGen()).second) continue;
                clampPatternsInResources(xobject.getDict().getKey("/Resources"), seen, depth + 1);
            }
        }
        QPDFObjectHandle fonts = resources.getKey("/Font");
        if (fonts.isDictionary()) {
            for (auto const& entry : fonts.getDictAsMap()) {
                QPDFObjectHandle font = entry.second;
                if (!font.isDictionary() || !font.getKey("/Subtype").isNameAndEquals("/Type3"))
                    continue;
                if (font.isIndirect() && !seen.insert(font.getObjGen()).second) continue;
                clampPatternsInResources(font.getKey("/Resources"), seen, depth + 1);
            }
        }
    } catch (...) {
        // A malformed resource tree must not abort optimization.
    }
}

void clampPatternSteps(QPDF& pdf) {
    std::set<QPDFObjGen> seen;
    try {
        QPDFPageDocumentHelper helper{pdf};
        for (auto& page : helper.getAllPages()) {
            clampPatternsInResources(page.getAttribute("/Resources", false), seen, 0);
            QPDFObjectHandle annots = page.getObjectHandle().getKey("/Annots");
            if (!annots.isArray()) continue;
            for (auto& annot : annots.getArrayAsVector()) {
                if (!annot.isDictionary()) continue;
                QPDFObjectHandle ap = annot.getKey("/AP");
                if (!ap.isDictionary()) continue;
                for (char const* key : {"/N", "/R", "/D"}) {
                    QPDFObjectHandle appearance = ap.getKey(key);
                    if (appearance.isStream()) {
                        clampPatternsInResources(appearance.getDict().getKey("/Resources"), seen,
                                                 0);
                    } else if (appearance.isDictionary()) {
                        for (auto const& state : appearance.getDictAsMap()) {
                            if (state.second.isStream())
                                clampPatternsInResources(
                                    state.second.getDict().getKey("/Resources"), seen, 0);
                        }
                    }
                }
            }
        }
    } catch (...) {
        // Pattern repair is best-effort; the writer still emits the document.
    }
}

// Subset every embedded TrueType/OpenType program that the document references.
// When subsetTagged is false, fonts that already carry a subset tag are skipped.
// Defined below with the font helpers.
int subsetEmbeddedFonts(QPDF& qpdf, bool subsetTagged = false);
int32_t applyDocumentOptions(QPDF& pdf, const OptimizeOptions& options) {
    clampPatternSteps(pdf);
    if (options.flags & JPDFIUM_QPDF_QDF) {
        if (options.flags & JPDFIUM_QPDF_LINEARIZE) {
            throw std::runtime_error("QDF mode cannot be combined with linearization");
        }
    }
    if (options.flags & JPDFIUM_QPDF_OPTIMIZE_IMAGES) {
        optimizeImages(pdf, options.jpegQuality);
    }
    // JBIG2 needs PDF 1.4, but only when it actually replaced a stream. Count
    // JBIG2 replacements separately: a CCITT-only replacement must not bump the
    // version just because both passes were requested.
    int32_t jbig2Replaced = 0;
    if (options.flags & JPDFIUM_QPDF_JBIG2) {
        jbig2Replaced = encodeBilevelJbig2(pdf);
    }
    if (options.flags & JPDFIUM_QPDF_CCITT_G4) {
        encodeBilevelImages(pdf);
    }
    if (options.flags & JPDFIUM_QPDF_DEDUPLICATE_IMAGES) {
        deduplicateImages(pdf);
    }
    if (options.flags & JPDFIUM_QPDF_SUBSET_FONTS) {
        subsetEmbeddedFonts(pdf);
    }
    if (options.flags & JPDFIUM_QPDF_REMOVE_UNREFERENCED_RESOURCES) {
        QPDFPageDocumentHelper{pdf}.removeUnreferencedResources();
    }
    return jbig2Replaced;
}

// Shared writer setup; QDF defaults are applied before explicit flags.
void configureWriter(QPDFWriter& w, const OptimizeOptions& options, int32_t jbig2Replaced = 0) {
    // PDF/A 6.1.7.1-2 requires an EOL before the endstream keyword. qpdf's
    // default omits it on generated streams (recompressed content, object
    // streams), so a conformant input can leave this route nonconformant.
    w.setNewlineBeforeEndstream(true);
    if (options.flags & JPDFIUM_QPDF_QDF) {
        w.setQDFMode(true);
        w.setPreserveEncryption(false);
    }
    if (options.flags & JPDFIUM_QPDF_LINEARIZE) w.setLinearization(true);
    if (options.flags & JPDFIUM_QPDF_RECOMPRESS_FLATE) w.setRecompressFlate(true);
    if (options.flags & JPDFIUM_QPDF_COMPRESS_STREAMS) w.setCompressStreams(true);
    if (options.flags & JPDFIUM_QPDF_PRESERVE_UNREFERENCED) w.setPreserveUnreferencedObjects(true);
    if (options.flags & JPDFIUM_QPDF_NORMALIZE_CONTENT) w.setContentNormalization(true);
    // Only raise the floor when a JBIG2 stream was actually written. qpdf's
    // minimum-version setter never lowers an already higher version, so a 1.7
    // source stays 1.7.
    if ((options.flags & JPDFIUM_QPDF_JBIG2) && jbig2Replaced > 0) {
        w.setMinimumPDFVersion("1.4");
    }
    if (options.objectStreamMode >= 0)
        w.setObjectStreamMode(static_cast<qpdf_object_stream_e>(options.objectStreamMode));
    if (options.streamDataMode >= 0)
        w.setStreamDataMode(static_cast<qpdf_stream_data_e>(options.streamDataMode));
    if (options.decodeLevel >= 0)
        w.setDecodeLevel(static_cast<qpdf_stream_decode_level_e>(options.decodeLevel));
}

bool validCompressionLevel(int32_t level) {
    // -1 is qpdf's default. 0 is accepted for compatibility with callers that
    // passed it while the parameter was ignored.
    return level == -1 || level == 0 || (level >= 1 && level <= 9);
}

// Write an already-parsed document straight to a file. QPDFWriter takes
// ownership of the FILE* once setOutputFile returns, so an exception before
// that point closes it here rather than leaking the descriptor.
int writeToFile(const std::shared_ptr<QPDF>& qpdf, const char* out_path,
                const OptimizeOptions& options) {
    if (!validCompressionLevel(options.compressionLevel)) {
        std::fprintf(stderr, "jpdfium qpdf file: invalid compression level %d\n",
                     options.compressionLevel);
        return -1;
    }
    int32_t jbig2Replaced = applyDocumentOptions(*qpdf, options);
    FILE* out = createOutputFile(out_path);
    if (!out) return -1;
    bool writerOwnsFile = false;
    try {
        QPDFWriter w{*qpdf};
        // Encryption is deliberately preserved here: optimize, merge, and
        // extract are round-trip operations, and silently dropping the
        // source encryption would change the document's protection. QDF mode
        // opts out explicitly because readable output cannot stay encrypted.
        w.setOutputFile("jpdfium-out", out, true);
        writerOwnsFile = true;
        configureWriter(w, options, jbig2Replaced);
        WriterLock lock{options.compressionLevel};
        w.write();
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "jpdfium qpdf file: %s\n", e.what());
        if (!writerOwnsFile) std::fclose(out);
        return -1;
    } catch (...) {
        // Non-std throws (e.g. QPDF internal) must still close the descriptor
        // and never cross the C ABI (which would terminate the JVM).
        std::fprintf(stderr, "jpdfium qpdf file: unknown error\n");
        if (!writerOwnsFile) std::fclose(out);
        return -1;
    }
}

QpdfResult optimize(std::span<const uint8_t> input, const OptimizeOptions& options) {
    if (!validCompressionLevel(options.compressionLevel)) {
        return {nullptr, "invalid compression level"};
    }
    try {
        auto qpdf = QPDF::create();
        qpdf->processMemoryFile("jpdfium-input", reinterpret_cast<const char*>(input.data()),
                                input.size());
        int32_t jbig2Replaced = applyDocumentOptions(*qpdf, options);

        QPDFWriter w{*qpdf};
        w.setOutputMemory();
        configureWriter(w, options, jbig2Replaced);
        WriterLock lock{options.compressionLevel};
        w.write();
        return {w.getBufferSharedPointer(), ""};
    } catch (const std::exception& e) {
        return {nullptr, e.what()};
    }
}

// Pages taken from one input, in output order. Out-of-range indices are skipped.
struct PageSelection {
    QPDF* source;
    std::vector<int32_t> pages;
};

std::vector<int32_t> allPageIndices(QPDF& qpdf) {
    std::vector<int32_t> indices(qpdf.getAllPages().size());
    for (size_t i = 0; i < indices.size(); ++i) indices[i] = static_cast<int32_t>(i);
    return indices;
}

// Outline item captured from a source before its pages are moved, so the destination can be
// resolved to the output page index the item ends up on.
struct OutlineNode {
    std::string title;
    QPDF* source = nullptr;
    QPDFObjGen page;
    bool hasPage = false;
    bool hasCount = false;
    int count = 0;
    std::vector<OutlineNode> children;
};

using OutputPageMap = std::map<QPDF*, std::map<QPDFObjGen, int32_t>>;

constexpr int kMaxOutlineDepth = 100;

QPDFObjectHandle outlineDestPage(QPDFObjectHandle const& item, QPDFOutlineDocumentHelper& helper) {
    QPDFObjectHandle dest = item.getKey("/Dest");
    if (dest.isNull()) {
        QPDFObjectHandle action = item.getKey("/A");
        if (action.isDictionary() && action.getKey("/S").isNameAndEquals("/GoTo")) {
            dest = action.getKey("/D");
        }
    }
    if (dest.isName() || dest.isString()) dest = helper.resolveNamedDest(dest);
    if (dest.isArray() && dest.getArrayNItems() > 0 && dest.getArrayItem(0).isIndirect()) {
        return dest.getArrayItem(0);
    }
    return QPDFObjectHandle::newNull();
}

OutlineNode collectOutlineNode(QPDFObjectHandle const& item, QPDF* source,
                               QPDFOutlineDocumentHelper& helper, int depth,
                               std::set<QPDFObjGen>& seen) {
    OutlineNode node;
    node.source = source;
    QPDFObjectHandle title = item.getKey("/Title");
    if (title.isString()) node.title = title.getUTF8Value();
    QPDFObjectHandle destPage = outlineDestPage(item, helper);
    if (!destPage.isNull()) {
        node.page = destPage.getObjGen();
        node.hasPage = true;
    }
    QPDFObjectHandle count = item.getKey("/Count");
    if (count.isInteger()) {
        node.hasCount = true;
        node.count = static_cast<int>(count.getIntValue());
    }
    if (depth >= kMaxOutlineDepth) return node;

    QPDFObjectHandle child = item.getKey("/First");
    while (!child.isNull() && child.isDictionary()) {
        bool indirect = child.isIndirect();
        if (indirect && !seen.insert(child.getObjGen()).second) break;
        node.children.push_back(collectOutlineNode(child, source, helper, depth + 1, seen));
        child = child.getKey("/Next");
    }
    return node;
}

int rebuildOutlineCounts(OutlineNode& node) {
    int visibleDescendants = 0;
    for (auto& child : node.children) {
        int childVisible = rebuildOutlineCounts(child);
        bool childOpen = !child.hasCount || child.count >= 0;
        if (childOpen)
            visibleDescendants += 1 + childVisible;
        else
            visibleDescendants += 1;
    }
    if (!node.children.empty()) {
        bool open = !node.hasCount || node.count >= 0;
        node.hasCount = true;
        node.count = open ? visibleDescendants : -visibleDescendants;
    }
    return visibleDescendants;
}

// Best-effort: a malformed outline tree must not fail the structural merge, which is useful even
// when the navigation data cannot be recovered.
std::vector<OutlineNode> collectOutlines(std::vector<PageSelection> const& selections) {
    std::vector<OutlineNode> outlines;
    std::set<QPDF*> collected;
    for (auto const& selection : selections) {
        QPDF* source = selection.source;
        if (!source || !collected.insert(source).second) continue;
        try {
            QPDFOutlineDocumentHelper& helper = QPDFOutlineDocumentHelper::get(*source);
            if (!helper.hasOutlines()) continue;
            QPDFObjectHandle root = source->getRoot().getKey("/Outlines");
            QPDFObjectHandle item = root.getKey("/First");
            std::set<QPDFObjGen> seen;
            while (!item.isNull() && item.isDictionary()) {
                bool indirect = item.isIndirect();
                if (indirect && !seen.insert(item.getObjGen()).second) break;
                OutlineNode node = collectOutlineNode(item, source, helper, 0, seen);
                rebuildOutlineCounts(node);
                outlines.push_back(std::move(node));
                item = item.getKey("/Next");
            }
        } catch (std::exception const& e) {
            std::fprintf(stderr, "jpdfium qpdf: outlines from merge source dropped: %s\n",
                         e.what());
        }
    }
    return outlines;
}

// Rebuilds one sibling chain and returns its first item, with `last` set for the parent's /Last.
// Only GoTo page destinations are restored; URI and file actions keep their title and hierarchy
// but lose the action.
QPDFObjectHandle buildOutlineList(QPDF& doc, std::vector<OutlineNode> const& nodes,
                                  QPDFObjectHandle const& parent, OutputPageMap const& outputPages,
                                  QPDFObjectHandle& last) {
    if (nodes.empty()) return QPDFObjectHandle::newNull();

    std::vector<QPDFObjectHandle> items;
    items.reserve(nodes.size());
    for (size_t i = 0; i < nodes.size(); ++i) {
        items.push_back(doc.makeIndirectObject(QPDFObjectHandle::newDictionary()));
    }

    for (size_t i = 0; i < nodes.size(); ++i) {
        OutlineNode const& node = nodes[i];
        QPDFObjectHandle item = items[i];
        item.replaceKey("/Title", QPDFObjectHandle::newUnicodeString(node.title));
        if (node.hasPage) {
            auto pagesBySource = outputPages.find(node.source);
            if (pagesBySource != outputPages.end()) {
                auto found = pagesBySource->second.find(node.page);
                if (found != pagesBySource->second.end()) {
                    QPDFObjectHandle page = doc.getAllPages()[static_cast<size_t>(found->second)];
                    item.replaceKey("/Dest", QPDFObjectHandle::newArray(
                                                 {page, QPDFObjectHandle::newName("/Fit")}));
                }
            }
        }
        item.replaceKey("/Parent", parent);
        if (i > 0) item.replaceKey("/Prev", items[i - 1]);
        if (i + 1 < items.size()) item.replaceKey("/Next", items[i + 1]);

        QPDFObjectHandle lastChild;
        QPDFObjectHandle firstChild =
            buildOutlineList(doc, node.children, item, outputPages, lastChild);
        if (!firstChild.isNull()) {
            item.replaceKey("/First", firstChild);
            item.replaceKey("/Last", lastChild);
        }
        if (node.hasCount) item.replaceKey("/Count", QPDFObjectHandle::newInteger(node.count));
    }
    last = items.back();
    return items.front();
}

long long visibleOutlineItems(OutlineNode const& node) {
    long long count = 1;
    if (!node.hasCount || node.count >= 0) {
        for (auto const& child : node.children) count += visibleOutlineItems(child);
    }
    return count;
}

void installOutlines(QPDF& doc, std::vector<OutlineNode> const& outlines,
                     OutputPageMap const& outputPages) {
    if (outlines.empty()) return;

    QPDFObjectHandle outlineRoot = doc.makeIndirectObject(QPDFObjectHandle::newDictionary());
    outlineRoot.replaceKey("/Type", QPDFObjectHandle::newName("/Outlines"));
    QPDFObjectHandle last;
    QPDFObjectHandle first = buildOutlineList(doc, outlines, outlineRoot, outputPages, last);
    outlineRoot.replaceKey("/First", first);
    outlineRoot.replaceKey("/Last", last);
    long long visible = 0;
    for (auto const& node : outlines) visible += visibleOutlineItems(node);
    outlineRoot.replaceKey("/Count", QPDFObjectHandle::newInteger(visible));
    doc.getRoot().replaceKey("/Outlines", outlineRoot);
}

// A page with no label in its source is labelled with its physical number in the output, which
// is what a viewer shows for a file without labels. qpdf's own fabricated label has no /S, which
// renders as a blank label.
QPDFObjectHandle labelFor(QPDFPageLabelDocumentHelper& labels, long long sourceIndex,
                          long long outputIndex) {
    QPDFObjectHandle label = labels.getLabelForPage(sourceIndex);
    if (!label.isDictionary()) {
        label = QPDFObjectHandle::newDictionary();
        label.replaceKey("/S", QPDFObjectHandle::newName("/D"));
        label.replaceKey("/St", QPDFObjectHandle::newInteger(outputIndex + 1));
    }
    return label;
}

void appendLabel(std::vector<QPDFObjectHandle>& nums, long long outputIndex,
                 QPDFObjectHandle label) {
    if (nums.size() >= 2) {
        QPDFObjectHandle previousIndex = nums[nums.size() - 2];
        QPDFObjectHandle previous = nums.back();
        bool continuesPrevious =
            previous.getKey("/S").unparse() == label.getKey("/S").unparse() &&
            previous.getKey("/P").unparseResolved() == label.getKey("/P").unparseResolved() &&
            previous.getKey("/St").isInteger() && label.getKey("/St").isInteger() &&
            label.getKey("/St").getIntValue() - previous.getKey("/St").getIntValue() ==
                outputIndex - previousIndex.getIntValue();
        if (continuesPrevious) return;
    }
    nums.push_back(QPDFObjectHandle::newInteger(outputIndex));
    nums.push_back(label);
}

void nullPagesOutsideTree(QPDF& qpdf) {
    std::set<QPDFObjGen> placed;
    for (auto const& page : qpdf.getAllPages()) placed.insert(page.getObjGen());
    for (auto& object : qpdf.getAllObjects()) {
        if (object.isDictionary() && object.getKey("/Type").isNameAndEquals("/Page") &&
            !placed.count(object.getObjGen())) {
            qpdf.replaceObject(object.getObjGen(), QPDFObjectHandle::newNull());
        }
    }
}

void keepOnlyFields(QPDF& qpdf, std::set<QPDFObjGen> const& keptFields) {
    QPDFObjectHandle root = qpdf.getRoot();
    QPDFObjectHandle acroForm = root.getKey("/AcroForm");
    QPDFObjectHandle fields =
        acroForm.isDictionary() ? acroForm.getKey("/Fields") : QPDFObjectHandle::newNull();
    if (fields.isArray()) {
        std::vector<QPDFObjectHandle> kept;
        for (auto const& field : fields.getArrayAsVector()) {
            if (keptFields.count(field.getObjGen())) kept.push_back(field);
        }
        if (kept.empty()) {
            root.removeKey("/AcroForm");
        } else {
            QPDFObjectHandle keptArray = QPDFObjectHandle::newArray(kept);
            acroForm.replaceKey(
                "/Fields", fields.isIndirect() ? qpdf.makeIndirectObject(keptArray) : keptArray);
        }
    }
    QPDFObjectHandle remainingForm = root.getKey("/AcroForm");
    if (remainingForm.isDictionary()) remainingForm.removeKey("/XFA");
}

// Lays the selected pages out in `primary` the way `qpdf <primary> --pages ... --` does, so the
// primary keeps its document-level data (named destinations, viewer preferences, XMP, language,
// optional content, document info) instead of ending up with a bare catalog. Form fields from
// every input survive, page labels are rebuilt for the new page order, and every page object
// left outside the output's page tree is nulled, so a destination or annotation still pointing
// at one cannot pull it, and everything it draws, back into the file.
//
// With `preserveOutlines`, each source's outline tree is captured before pages move and rebuilt
// against the output page indices. Extraction leaves outlines out: a tree whose destinations
// point at dropped pages is not worth carrying.
//
// Dropped, unlike qpdf: the structure tree, which describes the source's page order and would
// carry every removed page's elements; the XFA form, which viewers would show in place of the
// assembled fields; and usage-rights signatures (/Perms), which any change invalidates.
void assemblePages(QPDF& primary, std::vector<PageSelection> const& selections,
                   bool preserveOutlines = false) {
    std::vector<OutlineNode> outlines =
        preserveOutlines ? collectOutlines(selections) : std::vector<OutlineNode>{};
    std::vector<QPDFObjectHandle> primaryPages = primary.getAllPages();
    for (auto const& page : primaryPages) primary.removePage(page);

    bool anyLabels = false;
    for (auto const& selection : selections) {
        if (QPDFPageLabelDocumentHelper{*selection.source}.hasPageLabels()) anyLabels = true;
    }

    QPDFAcroFormDocumentHelper primaryForms{primary};
    std::map<QPDF*, std::vector<bool>> copied;
    copied[&primary].assign(primaryPages.size(), false);
    std::set<QPDFObjGen> keptFields;
    std::vector<QPDFObjectHandle> labelNums;
    OutputPageMap outputPages;
    long long outputIndex = 0;

    for (auto const& selection : selections) {
        QPDF& source = *selection.source;
        bool fromPrimary = &source == &primary;
        std::vector<QPDFObjectHandle> sourcePages =
            fromPrimary ? primaryPages : source.getAllPages();
        std::vector<bool>& seen =
            copied.try_emplace(&source, sourcePages.size(), false).first->second;
        QPDFPageLabelDocumentHelper sourceLabels{source};
        std::unique_ptr<QPDFAcroFormDocumentHelper> foreignForms;
        if (!fromPrimary) foreignForms = std::make_unique<QPDFAcroFormDocumentHelper>(source);
        QPDFAcroFormDocumentHelper& sourceForms = fromPrimary ? primaryForms : *foreignForms;

        for (int32_t index : selection.pages) {
            if (index < 0 || static_cast<size_t>(index) >= sourcePages.size()) continue;
            QPDFPageObjectHelper page{sourcePages[static_cast<size_t>(index)]};
            bool repeat = seen[static_cast<size_t>(index)];
            if (repeat) {
                page = page.shallowCopyPage();
            } else {
                seen[static_cast<size_t>(index)] = true;
            }
            primary.addPage(page.getObjectHandle(), false);
            QPDFObjectHandle added = primary.getAllPages().back();
            if (preserveOutlines) {
                // First occurrence wins: an outline that points at a repeated page navigates to
                // the copy that appears first in the output.
                outputPages[&source].emplace(sourcePages[static_cast<size_t>(index)].getObjGen(),
                                             static_cast<int32_t>(outputIndex));
            }
            // A repeated page would otherwise share its widgets with the first copy.
            if (repeat || (!fromPrimary && sourceForms.hasAcroForm())) {
                try {
                    primaryForms.fixCopiedAnnotations(added, page.getObjectHandle(), sourceForms,
                                                      &keptFields);
                } catch (const std::exception& e) {
                    std::fprintf(stderr, "jpdfium qpdf: form fields on a copied page lost: %s\n",
                                 e.what());
                }
            }
            if (anyLabels) {
                appendLabel(labelNums, outputIndex, labelFor(sourceLabels, index, outputIndex));
            }
            ++outputIndex;
        }
    }

    QPDFObjectHandle root = primary.getRoot();
    if (anyLabels) {
        root.replaceKey("/PageLabels", QPDFObjectHandle::newDictionary(
                                           {{"/Nums", QPDFObjectHandle::newArray(labelNums)}}));
    }

    std::vector<bool> const& primaryKept = copied[&primary];
    for (size_t i = 0; i < primaryPages.size(); ++i) {
        if (!primaryKept[i]) continue;
        for (auto& field :
             primaryForms.getFormFieldsForPage(QPDFPageObjectHelper{primaryPages[i]})) {
            keptFields.insert(field.getObjectHandle().getObjGen());
        }
    }

    nullPagesOutsideTree(primary);

    keepOnlyFields(primary, keptFields);

    for (char const* key :
         {"/Outlines", "/StructTreeRoot", "/MarkInfo", "/NeedsRendering", "/Perms"}) {
        root.removeKey(key);
    }

    if (preserveOutlines) {
        installOutlines(primary, outlines, outputPages);
    }
}

// Fast structural settings, not an optimization pass: optimize_file owns size tuning. The
// primary's encryption is not carried over, matching the unencrypted output merge and extract
// have always produced.
void configureAssembledWriter(QPDFWriter& w) {
    w.setPreserveEncryption(false);
    w.setObjectStreamMode(qpdf_o_generate);
    w.setCompressStreams(false);
    w.setDecodeLevel(qpdf_dl_none);
    // Merge and extract are qpdf rewrites too; PDF/A 6.1.7.1-2 requires the
    // EOL before endstream on every stream they copy or generate.
    w.setNewlineBeforeEndstream(true);
}

QpdfResult mergePdfs(const uint8_t* const* inputs, const int64_t* inputLens, int32_t count) {
    try {
        if (!inputs || !inputLens || count <= 0) {
            return {nullptr, "invalid merge inputs"};
        }
        std::vector<std::shared_ptr<QPDF>> sources;
        sources.reserve(static_cast<size_t>(count));
        std::vector<PageSelection> selections;

        for (int32_t i = 0; i < count; ++i) {
            const uint8_t* in = inputs[i];
            int64_t len = inputLens[i];
            if (!in || len <= 0) continue;

            auto src = QPDF::create();
            src->processMemoryFile("merge-src", reinterpret_cast<const char*>(in),
                                   static_cast<size_t>(len));
            sources.push_back(src);
            selections.push_back({src.get(), allPageIndices(*src)});
        }
        if (sources.empty()) {
            return {nullptr, "no readable merge inputs"};
        }
        assemblePages(*sources.front(), selections, true);

        QPDFWriter w{*sources.front()};
        w.setOutputMemory();
        configureAssembledWriter(w);
        WriterLock lock{-1};
        w.write();
        return {w.getBufferSharedPointer(), ""};
    } catch (const std::exception& e) {
        return {nullptr, e.what()};
    }
}

struct RangeSource {
    QPDF& pdf;
    std::vector<QPDFObjectHandle> const& pages;
    QPDFAcroFormDocumentHelper forms;
    QPDFPageLabelDocumentHelper labels;
};

QPDFObjectHandle copyInto(QPDF& dest, QPDF& source, QPDFObjectHandle value) {
    if (value.isIndirect()) return dest.copyForeignObject(value);
    return dest.copyForeignObject(source.makeIndirectObject(value));
}

void copyFieldsForPages(QPDF& dest, QPDF& source, std::set<QPDFObjGen> const& pageFields) {
    QPDFObjectHandle acroForm = source.getRoot().getKey("/AcroForm");
    if (!acroForm.isDictionary()) return;
    QPDFObjectHandle fields = acroForm.getKey("/Fields");
    if (!fields.isArray()) return;
    std::vector<QPDFObjectHandle> kept;
    for (auto const& field : fields.getArrayAsVector()) {
        if (field.isIndirect() && pageFields.count(field.getObjGen())) {
            kept.push_back(dest.copyForeignObject(field));
        }
    }
    if (kept.empty()) return;
    QPDFObjectHandle form = QPDFObjectHandle::newDictionary();
    for (auto const& key : acroForm.getKeys()) {
        if (key == "/Fields" || key == "/XFA") continue;
        form.replaceKey(key, copyInto(dest, source, acroForm.getKey(key)));
    }
    form.replaceKey("/Fields", QPDFObjectHandle::newArray(kept));
    dest.getRoot().replaceKey("/AcroForm", dest.makeIndirectObject(form));
}

QPDFObjectHandle ownedLabel(QPDF& dest, QPDFObjectHandle label) {
    QPDFObjectHandle owned = QPDFObjectHandle::newDictionary();
    for (auto const& key : label.getKeys()) {
        QPDFObjectHandle value = label.getKey(key);
        owned.replaceKey(key, value.isIndirect() ? dest.copyForeignObject(value) : value);
    }
    return owned;
}

int writeRange(RangeSource& source, int32_t first, int32_t last, const char* out_path) {
    if (first < 0 || last < first || static_cast<size_t>(last) >= source.pages.size()) return -1;
    auto dest = QPDF::create();
    dest->emptyPDF();
    QPDFObjectHandle srcRoot = source.pdf.getRoot();
    QPDFObjectHandle destRoot = dest->getRoot();
    for (auto const& key : srcRoot.getKeys()) {
        if (key == "/Type" || key == "/Pages" || key == "/AcroForm" || key == "/PageLabels" ||
            key == "/Outlines" || key == "/StructTreeRoot" || key == "/MarkInfo" ||
            key == "/NeedsRendering" || key == "/Perms") {
            continue;
        }
        destRoot.replaceKey(key, copyInto(*dest, source.pdf, srcRoot.getKey(key)));
    }
    QPDFObjectHandle info = source.pdf.getTrailer().getKey("/Info");
    if (info.isDictionary()) {
        dest->getTrailer().replaceKey("/Info", copyInto(*dest, source.pdf, info));
    }

    bool labelled = source.labels.hasPageLabels();
    std::set<QPDFObjGen> pageFields;
    std::vector<QPDFObjectHandle> labelNums;
    for (int32_t index = first; index <= last; ++index) {
        QPDFObjectHandle page = source.pages[static_cast<size_t>(index)];
        dest->addPage(page, false);
        for (auto& field : source.forms.getFormFieldsForPage(QPDFPageObjectHelper{page})) {
            pageFields.insert(field.getObjectHandle().getObjGen());
        }
        if (labelled) {
            long long outputIndex = index - first;
            appendLabel(labelNums, outputIndex,
                        ownedLabel(*dest, labelFor(source.labels, index, outputIndex)));
        }
    }
    if (labelled) {
        destRoot.replaceKey("/PageLabels", QPDFObjectHandle::newDictionary(
                                               {{"/Nums", QPDFObjectHandle::newArray(labelNums)}}));
    }
    copyFieldsForPages(*dest, source.pdf, pageFields);
    nullPagesOutsideTree(*dest);

    FILE* out = createOutputFile(out_path);
    if (!out) {
        std::fprintf(stderr, "jpdfium qpdf file: cannot open output %s\n", out_path);
        return -1;
    }
    bool writerOwnsFile = false;
    try {
        QPDFWriter w{*dest};
        w.setOutputFile("jpdfium-out", out, true);
        writerOwnsFile = true;
        configureAssembledWriter(w);
        w.setMinimumPDFVersion(source.pdf.getPDFVersion(), source.pdf.getExtensionLevel());
        WriterLock lock{-1};
        w.write();
        return 0;
    } catch (...) {
        if (!writerOwnsFile) std::fclose(out);
        throw;
    }
}

QpdfResult extractPages(std::span<const uint8_t> input, const int32_t* pageIndices,
                        int32_t pageCount) {
    try {
        if (!pageIndices || pageCount <= 0) {
            return {nullptr, "invalid page indices"};
        }
        auto src = QPDF::create();
        src->processMemoryFile("extract-src", reinterpret_cast<const char*>(input.data()),
                               input.size());
        assemblePages(*src,
                      {{src.get(), std::vector<int32_t>(pageIndices, pageIndices + pageCount)}});

        QPDFWriter w{*src};
        w.setOutputMemory();
        configureAssembledWriter(w);
        WriterLock lock{-1};
        w.write();
        return {w.getBufferSharedPointer(), ""};
    } catch (const std::exception& e) {
        return {nullptr, e.what()};
    }
}

QpdfResult encryptPdf(std::span<const uint8_t> input, const char* userPassword,
                      const char* ownerPassword, int32_t permissions, int32_t keyLength) {
    try {
        auto qpdf = QPDF::create();
        qpdf->processMemoryFile("encrypt-in", reinterpret_cast<const char*>(input.data()),
                                input.size());

        QPDFWriter w{*qpdf};
        w.setOutputMemory();

        std::string userPass = userPassword ? userPassword : "";
        std::string ownerPass = ownerPassword ? ownerPassword : userPass;

        bool allowPrint =
            (permissions & JPDFIUM_PERM_PRINT_HIGH) || (permissions & JPDFIUM_PERM_PRINT_LOW);
        bool allowExtract = (permissions & JPDFIUM_PERM_EXTRACT) != 0;
        bool allowModify = (permissions & JPDFIUM_PERM_MODIFY) != 0;
        bool allowAccessibility = (permissions & JPDFIUM_PERM_ACCESSIBILITY) != 0;
        bool allowAssemble = (permissions & JPDFIUM_PERM_ASSEMBLE) != 0;
        bool allowAnnotate = (permissions & JPDFIUM_PERM_ANNOTATE) != 0;
        bool allowFillForms = (permissions & JPDFIUM_PERM_FILL_FORMS) != 0;
        qpdf_r3_print_e printMode = allowPrint ? qpdf_r3p_full : qpdf_r3p_none;

        if (keyLength == 256) {
            w.setR6EncryptionParameters(userPass.c_str(), ownerPass.c_str(), allowAccessibility,
                                        allowExtract, allowAssemble, allowAnnotate, allowFillForms,
                                        allowModify, printMode, true);
        } else {
            w.setR5EncryptionParameters(userPass.c_str(), ownerPass.c_str(), allowAccessibility,
                                        allowExtract, allowAssemble, allowAnnotate, allowFillForms,
                                        allowModify, printMode, true);
        }

        WriterLock lock{-1};
        w.write();
        return {w.getBufferSharedPointer(), ""};
    } catch (const std::exception& e) {
        return {nullptr, e.what()};
    }
}

std::string jsonEscape(std::string const& value) {
    std::string escaped;
    escaped.reserve(value.size() + 8);
    for (unsigned char c : value) {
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
                if (c < 0x20) {
                    char buf[7];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    escaped += buf;
                } else {
                    escaped += static_cast<char>(c);
                }
                break;
        }
    }
    return escaped;
}

const char* boolJson(bool value) {
    return value ? "true" : "false";
}

std::string warningsJson(std::vector<QPDFExc> const& warnings) {
    std::ostringstream os;
    os << "[";
    bool first = true;
    for (auto const& warning : warnings) {
        if (!first) os << ",";
        first = false;
        os << "{\"message\":\"" << jsonEscape(warning.what()) << "\"}";
    }
    os << "]";
    return os.str();
}

std::string inspectLoadedPdf(QPDF& pdf) {
    std::ostringstream os;

    int pages = -1;
    bool pageTreeValid = true;
    try {
        pages = static_cast<int>(QPDFPageDocumentHelper{pdf}.getAllPages().size());
    } catch (...) {
        pageTreeValid = false;
    }

    int formFields = -1;
    int signatures = -1;
    try {
        auto fields = QPDFAcroFormDocumentHelper{pdf}.getFormFields();
        formFields = static_cast<int>(fields.size());
        signatures = 0;
        for (auto& field : fields) {
            if (field.getFieldType() == "/Sig") ++signatures;
        }
    } catch (...) {
        // A damaged form tree should not hide the rest of the inspection.
    }

    int attachments = -1;
    try {
        attachments =
            static_cast<int>(QPDFEmbeddedFileDocumentHelper{pdf}.getEmbeddedFiles().size());
    } catch (...) {
        // Ignore malformed embedded-file trees.
    }

    bool pageLabels = false;
    try {
        pageLabels = QPDFPageLabelDocumentHelper::get(pdf).hasPageLabels();
    } catch (...) {
        // Ignore malformed PageLabels trees.
    }

    bool linearized = pdf.isLinearized();
    bool linearizationValid = true;
    if (linearized) {
        try {
            auto logger = QPDFLogger::create();
            auto discard = logger->discard();
            logger->setInfo(discard);
            logger->setWarn(discard);
            logger->setError(discard);
            pdf.setLogger(logger);
            linearizationValid = pdf.checkLinearization();
        } catch (...) {
            linearizationValid = false;
        }
    }

    int revision = 0;
    int permissions = 0;
    int encryptionVersion = 0;
    bool encrypted = false;
    bool ownerPasswordMatched = false;
    bool userPasswordMatched = false;
    QPDF::encryption_method_e streamMethod = QPDF::e_none;
    QPDF::encryption_method_e stringMethod = QPDF::e_none;
    QPDF::encryption_method_e fileMethod = QPDF::e_none;
    try {
        encrypted = pdf.isEncrypted(revision, permissions, encryptionVersion, streamMethod,
                                    stringMethod, fileMethod);
        if (encrypted) {
            ownerPasswordMatched = pdf.ownerPasswordMatched();
            userPasswordMatched = pdf.userPasswordMatched();
        }
    } catch (...) {
        // Report the rest of the document even when the encryption dict is damaged.
    }

    auto warnings = pdf.getWarnings();
    const size_t warningCount = warnings.size();

    os << "{";
    os << "\"status\":\"ok\",";
    os << "\"qpdf_version\":\"" << jsonEscape(QPDF_VERSION) << "\",";
    os << "\"pdf_version\":\"" << jsonEscape(pdf.getPDFVersion()) << "\",";
    os << "\"pages\":" << pages << ",";
    os << "\"page_tree_valid\":" << boolJson(pageTreeValid) << ",";
    os << "\"object_count\":" << pdf.getObjectCount() << ",";
    os << "\"linearized\":" << boolJson(linearized) << ",";
    os << "\"linearization_valid\":" << boolJson(linearizationValid) << ",";
    os << "\"encrypted\":" << boolJson(encrypted) << ",";
    os << "\"requires_password\":false,";
    os << "\"encryption_revision\":" << revision << ",";
    os << "\"encryption_version\":" << encryptionVersion << ",";
    os << "\"permissions\":" << permissions << ",";
    os << "\"owner_password_matched\":" << boolJson(ownerPasswordMatched) << ",";
    os << "\"user_password_matched\":" << boolJson(userPasswordMatched) << ",";
    os << "\"page_labels\":" << boolJson(pageLabels) << ",";
    os << "\"attachments\":" << attachments << ",";
    os << "\"form_fields\":" << formFields << ",";
    os << "\"signatures\":" << signatures << ",";
    os << "\"warning_count\":" << warningCount << ",";
    os << "\"warnings\":" << warningsJson(warnings);
    os << "}";
    return os.str();
}

std::string inspectErrorJson(std::exception const& e) {
    std::ostringstream os;
    auto* qpdfError = dynamic_cast<QPDFExc const*>(&e);
    const bool passwordRequired = qpdfError && qpdfError->getErrorCode() == qpdf_e_password;
    os << "{";
    os << "\"status\":\"" << (passwordRequired ? "password_required" : "error") << "\",";
    os << "\"qpdf_version\":\"" << jsonEscape(QPDF_VERSION) << "\",";
    os << "\"encrypted\":" << boolJson(passwordRequired) << ",";
    os << "\"requires_password\":" << boolJson(passwordRequired) << ",";
    if (qpdfError) {
        os << "\"error_code\":" << static_cast<int>(qpdfError->getErrorCode()) << ",";
    }
    os << "\"error\":\"" << jsonEscape(e.what()) << "\",";
    os << "\"warnings\":[]";
    os << "}";
    return os.str();
}

std::string inspectPdf(const uint8_t* input, int64_t inputLen, const char* password) {
    try {
        QPDF pdf;
        pdf.setSuppressWarnings(false);
        pdf.processMemoryFile("inspect", reinterpret_cast<const char*>(input),
                              static_cast<size_t>(inputLen), password ? password : "");
        return inspectLoadedPdf(pdf);
    } catch (std::exception const& e) {
        return inspectErrorJson(e);
    }
}

std::string inspectPdfFile(const char* path, const char* password) {
    try {
        QPDF pdf;
        pdf.setSuppressWarnings(false);
        if (password && *password) {
            pdf.processFile(path, password);
        } else {
            pdf.processFile(path);
        }
        return inspectLoadedPdf(pdf);
    } catch (std::exception const& e) {
        return inspectErrorJson(e);
    }
}

bool applyDocInfo(QPDF& pdf, const char* const* keys, const char* const* values, int32_t count,
                  std::string& error) {
    if (count < 0 || (count > 0 && (!keys || !values))) {
        error = "invalid metadata arguments";
        return false;
    }

    QPDFObjectHandle info = pdf.getTrailer().getKey("/Info");
    if (!info.isDictionary()) info = QPDFObjectHandle::newDictionary();
    if (!info.isIndirect()) info = pdf.makeIndirectObject(info);
    pdf.getTrailer().replaceKey("/Info", info);

    for (int32_t i = 0; i < count; ++i) {
        if (!keys[i] || !*keys[i]) {
            error = "metadata key must not be empty";
            return false;
        }
        std::string key = keys[i];
        if (key.front() != '/') key.insert(key.begin(), '/');
        if (values[i]) {
            if (key == "/Trapped") {
                std::string val = values[i];
                if (val.empty() || val.front() != '/') {
                    val.insert(val.begin(), '/');
                }
                info.replaceKey(key, QPDFObjectHandle::newName(val));
            } else {
                info.replaceKey(key, QPDFObjectHandle::newUnicodeString(values[i]));
            }
        } else {
            info.removeKey(key);
        }
    }
    return true;
}

QpdfResult setDocInfo(std::span<const uint8_t> input, const char* const* keys,
                      const char* const* values, int32_t count, const char* password) {
    try {
        auto pdf = QPDF::create();
        pdf->processMemoryFile("jpdfium-docinfo", reinterpret_cast<const char*>(input.data()),
                               input.size(), password ? password : "");
        std::string error;
        if (!applyDocInfo(*pdf, keys, values, count, error)) {
            return {nullptr, error};
        }

        QPDFWriter writer{*pdf};
        writer.setOutputMemory();
        WriterLock lock{-1};
        writer.write();
        return {writer.getBufferSharedPointer(), ""};
    } catch (std::exception const& e) {
        return {nullptr, e.what()};
    }
}

int setDocInfoFile(const char* in_path, const char* out_path, const char* const* keys,
                   const char* const* values, int32_t count, const char* password) {
    if (!in_path || !out_path) return -1;
    try {
        auto pdf = QPDF::create();
        if (password && *password) {
            pdf->processFile(in_path, password);
        } else {
            pdf->processFile(in_path);
        }
        std::string error;
        if (!applyDocInfo(*pdf, keys, values, count, error)) {
            std::fprintf(stderr, "jpdfium qpdf docinfo file: %s\n", error.c_str());
            return -1;
        }

        FILE* out = createOutputFile(out_path);
        if (!out) return -1;
        bool writerOwnsFile = false;
        try {
            QPDFWriter writer{*pdf};
            writer.setOutputFile("jpdfium-out", out, true);
            writerOwnsFile = true;
            WriterLock lock{-1};
            writer.write();
            return 0;
        } catch (std::exception const& e) {
            std::fprintf(stderr, "jpdfium qpdf docinfo file: %s\n", e.what());
            if (!writerOwnsFile) std::fclose(out);
            return -1;
        } catch (...) {
            std::fprintf(stderr, "jpdfium qpdf docinfo file: unknown error\n");
            if (!writerOwnsFile) std::fclose(out);
            return -1;
        }
    } catch (std::exception const& e) {
        std::fprintf(stderr, "jpdfium qpdf docinfo file: %s\n", e.what());
        return -1;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

int forceVersionFile(const char* in_path, const char* out_path, const char* version) {
    if (!in_path || !out_path || !version || !*version) return -1;
    try {
        auto pdf = QPDF::create();
        pdf->processFile(in_path);
        pdf->getRoot().removeKey("/Version");

        FILE* out = createOutputFile(out_path);
        if (!out) return -1;
        bool writerOwnsFile = false;
        try {
            QPDFWriter writer{*pdf};
            writer.setOutputFile("jpdfium-out", out, true);
            writerOwnsFile = true;
            writer.forcePDFVersion(version);
            WriterLock lock{-1};
            writer.write();
            return 0;
        } catch (std::exception const& e) {
            std::fprintf(stderr, "jpdfium qpdf force version file: %s\n", e.what());
            if (!writerOwnsFile) std::fclose(out);
            return -1;
        } catch (...) {
            if (!writerOwnsFile) std::fclose(out);
            return JPDFIUM_ERR_NATIVE;
        }
    } catch (std::exception const& e) {
        std::fprintf(stderr, "jpdfium qpdf force version file: %s\n", e.what());
        return -1;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

QpdfResult decryptPdf(std::span<const uint8_t> input, const char* password) {
    try {
        auto qpdf = QPDF::create();
        if (password && *password) {
            qpdf->processMemoryFile("decrypt-in", reinterpret_cast<const char*>(input.data()),
                                    input.size(), password);
        } else {
            qpdf->processMemoryFile("decrypt-in", reinterpret_cast<const char*>(input.data()),
                                    input.size());
        }

        QPDFWriter w{*qpdf};
        // QPDFWriter preserves the source document's encryption by default, so
        // without this the output would still carry /Encrypt and the caller
        // would be told the decryption succeeded.
        w.setPreserveEncryption(false);
        w.setOutputMemory();
        WriterLock lock{-1};
        w.write();
        return {w.getBufferSharedPointer(), ""};
    } catch (const std::exception& e) {
        return {nullptr, e.what()};
    }
}

std::string stripPdfNamePrefix(std::string name) {
    if (!name.empty() && name.front() == '/') name.erase(name.begin());
    return name;
}

struct FontSource {
    std::string name;
    std::span<const uint8_t> data;
};

struct EmbedFontsResult {
    std::shared_ptr<Buffer> buffer;
    std::string error;
    int32_t rc = 0;
};

enum class ProgramKind { TrueType, OpenType, BareCff, Type1 };

struct FontProgram {
    FT_Face face = nullptr;
    ProgramKind kind{};
    bool usable = false;
    bool noSubsetting = false;
    std::string bytes;
    long long length1 = 0, length2 = 0, length3 = 0;
    std::map<std::tuple<ProgramKind, bool, std::set<FT_UInt>>, QPDFObjectHandle> streams;
};

bool splitType1(std::span<const uint8_t> in, FontProgram& out) {
    std::string clear, binary, tail;
    if (in.size() > 6 && in[0] == 0x80) {
        for (size_t i = 0; i + 6 <= in.size() && in[i] == 0x80 && in[i + 1] != 3;) {
            size_t len = in[i + 2] | in[i + 3] << 8 | in[i + 4] << 16 | size_t(in[i + 5]) << 24;
            if (i + 6 + len > in.size()) return false;
            (in[i + 1] == 2 ? binary : (binary.empty() ? clear : tail))
                .append(reinterpret_cast<const char*>(in.data()) + i + 6, len);
            i += 6 + len;
        }
    } else {
        std::string_view s(reinterpret_cast<const char*>(in.data()), in.size());
        size_t eexec = s.find("eexec"), mark = s.rfind("cleartomark");
        if (eexec == s.npos) return false;
        size_t start = s.find_first_not_of(" \t\r\n", eexec + 5);
        if (start == s.npos) return false;
        size_t end = mark == s.npos || mark < start ? s.size() : mark;
        while (end < s.size() && end > start &&
               (s[end - 1] == '0' || std::isspace(uint8_t(s[end - 1]))))
            --end;
        clear = s.substr(0, start);
        tail = s.substr(end);
        auto body = s.substr(start, end - start);
        if (body.size() >= 4 && std::all_of(body.begin(), body.begin() + 4,
                                            [](char c) { return std::isxdigit(uint8_t(c)); })) {
            int hi = -1;
            for (char c : body) {
                if (!std::isxdigit(uint8_t(c))) continue;
                int v = std::isdigit(uint8_t(c)) ? c - '0' : (std::tolower(c) - 'a' + 10);
                if (hi < 0)
                    hi = v;
                else
                    binary.push_back(char(hi << 4 | v)), hi = -1;
            }
        } else {
            binary = body;
        }
    }
    if (clear.empty() || binary.empty()) return false;
    out.bytes = clear + binary + tail;
    out.length1 = clear.size(), out.length2 = binary.size(), out.length3 = tail.size();
    return true;
}

bool loadProgram(FT_Library lib, std::span<const uint8_t> data, FontProgram& p) {
    if (data.size() < 4 || std::memcmp(data.data(), "ttcf", 4) == 0 ||
        FT_New_Memory_Face(lib, data.data(), FT_Long(data.size()), 0, &p.face))
        return false;
    std::string_view format = FT_Get_Font_Format(p.face);
    FT_ULong len = 0;
    if (FT_IS_SFNT(p.face)) {
        if (!FT_Load_Sfnt_Table(p.face, FT_MAKE_TAG('C', 'F', 'F', '2'), 0, nullptr, &len))
            return false;
        bool glyf = !FT_Load_Sfnt_Table(p.face, FT_MAKE_TAG('g', 'l', 'y', 'f'), 0, nullptr, &len);
        p.kind = glyf ? ProgramKind::TrueType : ProgramKind::OpenType;
        FT_ULong os2Len = 0;
        if (!FT_Load_Sfnt_Table(p.face, FT_MAKE_TAG('O', 'S', '/', '2'), 0, nullptr, &os2Len) &&
            os2Len >= 10) {
            std::vector<uint8_t> os2(os2Len);
            if (!FT_Load_Sfnt_Table(p.face, FT_MAKE_TAG('O', 'S', '/', '2'), 0, os2.data(),
                                    &os2Len) &&
                os2Len >= 10) {
                uint16_t fsType = uint16_t(os2[8] << 8 | os2[9]);
                p.noSubsetting = (fsType & 0x0100) != 0;
            }
        }
    } else if (format == "CFF") {
        p.kind = ProgramKind::BareCff;
    } else if (format == "Type 1") {
        p.kind = ProgramKind::Type1;
        return splitType1(data, p);
    } else {
        return false;
    }
    p.bytes.assign(reinterpret_cast<const char*>(data.data()), data.size());
    return true;
}

// Return the raw 'CFF ' table from an OTTO/CFF-in-SFNT program. A PDF before
// 1.6 cannot carry /FontFile3 /Subtype /OpenType, but it can carry the same
// CFF outlines as /Subtype /Type1C when the bare CFF preserves glyph names.
std::string extractCffTable(FT_Library lib, std::string const& sfntBytes) {
    if (sfntBytes.empty()) return {};
    FT_Face face = nullptr;
    if (FT_New_Memory_Face(lib, reinterpret_cast<const FT_Byte*>(sfntBytes.data()),
                           FT_Long(sfntBytes.size()), 0, &face))
        return {};
    std::string cff;
    FT_ULong length = 0;
    if (FT_IS_SFNT(face) &&
        !FT_Load_Sfnt_Table(face, FT_MAKE_TAG('C', 'F', 'F', ' '), 0, nullptr, &length) &&
        length > 0 && length <= std::numeric_limits<unsigned int>::max()) {
        cff.resize(static_cast<size_t>(length));
        FT_ULong loaded = length;
        if (FT_Load_Sfnt_Table(face, FT_MAKE_TAG('C', 'F', 'F', ' '), 0,
                               reinterpret_cast<FT_Byte*>(cff.data()), &loaded) ||
            loaded != length)
            cff.clear();
    }
    FT_Done_Face(face);
    if (!cff.empty()) {
        FT_Face cffFace = nullptr;
        bool valid = !FT_New_Memory_Face(lib, reinterpret_cast<const FT_Byte*>(cff.data()),
                                         FT_Long(cff.size()), 0, &cffFace) &&
                     cffFace && FT_HAS_GLYPH_NAMES(cffFace);
        if (cffFace) FT_Done_Face(cffFace);
        if (!valid) cff.clear();
    }
    return cff;
}

static void ensureMicrosoftUnicodeCmap(std::string& sfnt);

std::string subsetProgram(FontProgram const& p, std::set<FT_UInt> const& glyphs,
                          bool retainGids = true) {
#ifdef JPDFIUM_HAS_RUST_HARFBUZZ
    std::vector<uint32_t> gids;
    gids.reserve(glyphs.size());
    for (FT_UInt g : glyphs) gids.push_back(static_cast<uint32_t>(g));
    std::vector<uint32_t> unicodes;
    FT_UInt gid = 0;
    if (!FT_Select_Charmap(p.face, FT_ENCODING_UNICODE)) {
        for (FT_ULong u = FT_Get_First_Char(p.face, &gid); gid;
             u = FT_Get_Next_Char(p.face, u, &gid)) {
            if (glyphs.contains(gid)) unicodes.push_back(static_cast<uint32_t>(u));
        }
    }
    RustBuffer subset;
    int64_t outLen = 0;
    // The glyphs API always retains GIDs; the codepoint API is the
    // renumbering path for non-symbolic fonts, mirroring the HarfBuzz flags.
    int rc = retainGids ? jpdfium_rust_font_subset_glyphs(
                              reinterpret_cast<const uint8_t*>(p.bytes.data()),
                              static_cast<int64_t>(p.bytes.size()), gids.data(),
                              static_cast<int32_t>(gids.size()), unicodes.data(),
                              static_cast<int32_t>(unicodes.size()), &subset.ptr, &outLen)
                        : jpdfium_rust_font_subset(
                              reinterpret_cast<const uint8_t*>(p.bytes.data()),
                              static_cast<int64_t>(p.bytes.size()), unicodes.data(),
                              static_cast<int32_t>(unicodes.size()), 0, &subset.ptr, &outLen);
    std::string out;
    if (rc == JPDFIUM_OK && subset.ptr && outLen > 0) {
        out.assign(reinterpret_cast<const char*>(subset.ptr), static_cast<size_t>(outLen));
    }
    // An empty result makes the caller keep the original program, which is
    // the required fallback for bare CFF/Type1 fonts skera cannot parse.
    return out;
#else
    if (p.bytes.size() > std::numeric_limits<unsigned int>::max()) return {};
    std::string sfntCopy = p.bytes;
    ensureMicrosoftUnicodeCmap(sfntCopy);
    hb_blob_t* blob = hb_blob_create(sfntCopy.data(), static_cast<unsigned int>(sfntCopy.size()),
                                     HB_MEMORY_MODE_READONLY, nullptr, nullptr);
    hb_face_t* face = hb_face_create(blob, 0);
    hb_blob_destroy(blob);
    std::string out;
    if (hb_subset_input_t* input = hb_subset_input_create_or_fail()) {
        for (FT_UInt g : glyphs) hb_set_add(hb_subset_input_glyph_set(input), g);
        FT_UInt gid = 0;
        if (!FT_Select_Charmap(p.face, FT_ENCODING_UNICODE)) {
            for (FT_ULong u = FT_Get_First_Char(p.face, &gid); gid;
                 u = FT_Get_Next_Char(p.face, u, &gid))
                if (glyphs.contains(gid)) hb_set_add(hb_subset_input_unicode_set(input), u);
        }
        hb_set_t* drop_tables = hb_subset_input_set(input, HB_SUBSET_SETS_DROP_TABLE_TAG);
        for (hb_tag_t tag :
             {HB_TAG('G', 'S', 'U', 'B'), HB_TAG('G', 'P', 'O', 'S'), HB_TAG('G', 'D', 'E', 'F'),
              HB_TAG('B', 'A', 'S', 'E'), HB_TAG('J', 'S', 'T', 'F'), HB_TAG('M', 'A', 'T', 'H'),
              HB_TAG('E', 'B', 'D', 'T'), HB_TAG('E', 'B', 'L', 'C'), HB_TAG('E', 'B', 'S', 'C'),
              HB_TAG('C', 'B', 'D', 'T'), HB_TAG('C', 'B', 'L', 'C'), HB_TAG('s', 'b', 'i', 'x'),
              HB_TAG('S', 'V', 'G', ' '), HB_TAG('h', 'd', 'm', 'x'), HB_TAG('V', 'D', 'M', 'X'),
              HB_TAG('L', 'T', 'S', 'H'), HB_TAG('P', 'C', 'L', 'T'), HB_TAG('D', 'S', 'I', 'G'),
              HB_TAG('k', 'e', 'r', 'n'), HB_TAG('m', 'e', 't', 'a'), HB_TAG('S', 'T', 'A', 'T')}) {
            hb_set_add(drop_tables, tag);
        }
        hb_subset_input_set_flags(input, HB_SUBSET_FLAGS_GLYPH_NAMES |
                                             HB_SUBSET_FLAGS_NOTDEF_OUTLINE |
                                             (retainGids ? HB_SUBSET_FLAGS_RETAIN_GIDS : 0));
        if (hb_face_t* subset = hb_subset_or_fail(face, input)) {
            hb_blob_t* result = hb_face_reference_blob(subset);
            unsigned length = 0;
            const char* data = hb_blob_get_data(result, &length);
            out.assign(data, length);
            hb_blob_destroy(result);
            hb_face_destroy(subset);
        }
        hb_subset_input_destroy(input);
    }
    hb_face_destroy(face);
    return out;
#endif
}

static void ensureMicrosoftUnicodeCmap(std::string& sfnt) {
    if (sfnt.size() < 12) return;
    auto read16 = [&](size_t off) -> uint16_t {
        return (static_cast<uint8_t>(sfnt[off]) << 8) | static_cast<uint8_t>(sfnt[off + 1]);
    };
    auto read32 = [&](size_t off) -> uint32_t {
        return (static_cast<uint32_t>(static_cast<uint8_t>(sfnt[off])) << 24) |
               (static_cast<uint32_t>(static_cast<uint8_t>(sfnt[off + 1])) << 16) |
               (static_cast<uint32_t>(static_cast<uint8_t>(sfnt[off + 2])) << 8) |
               static_cast<uint32_t>(static_cast<uint8_t>(sfnt[off + 3]));
    };
    auto write16 = [&](size_t off, uint16_t v) {
        sfnt[off] = static_cast<char>((v >> 8) & 0xFF);
        sfnt[off + 1] = static_cast<char>(v & 0xFF);
    };
    auto write32 = [&](size_t off, uint32_t v) {
        sfnt[off] = static_cast<char>((v >> 24) & 0xFF);
        sfnt[off + 1] = static_cast<char>((v >> 16) & 0xFF);
        sfnt[off + 2] = static_cast<char>((v >> 8) & 0xFF);
        sfnt[off + 3] = static_cast<char>(v & 0xFF);
    };

    uint16_t numTables = read16(4);
    if (sfnt.size() < 12 + static_cast<size_t>(numTables) * 16) return;

    size_t cmapEntryOff = 0;
    uint32_t cmapOffset = 0;
    uint32_t cmapLength = 0;
    uint32_t headOffset = 0;

    for (size_t i = 0; i < numTables; ++i) {
        size_t entry = 12 + i * 16;
        if (std::memcmp(&sfnt[entry], "cmap", 4) == 0) {
            cmapEntryOff = entry;
            cmapOffset = read32(entry + 8);
            cmapLength = read32(entry + 12);
        } else if (std::memcmp(&sfnt[entry], "head", 4) == 0) {
            headOffset = read32(entry + 8);
        }
    }

    // Compare against remaining size instead of adding the (attacker-controlled)
    // offsets, which would wrap around before the bounds check.
    if (!cmapEntryOff || cmapOffset > sfnt.size() || sfnt.size() - cmapOffset < 4 ||
        cmapLength > sfnt.size() - cmapOffset)
        return;

    uint16_t numSubtables = read16(static_cast<size_t>(cmapOffset) + 2);
    if (cmapLength < 4 || static_cast<size_t>(numSubtables) * 8 > cmapLength - 4) return;

    int unicodeIndex = -1;
    for (size_t i = 0; i < numSubtables; ++i) {
        size_t subOff = cmapOffset + 4 + i * 8;
        uint16_t plat = read16(subOff);
        uint16_t enc = read16(subOff + 2);
        if (plat == 3 && (enc == 1 || enc == 10)) {
            unicodeIndex = static_cast<int>(i);
            break;
        }
    }
    if (unicodeIndex < 0) {
        for (size_t i = 0; i < numSubtables; ++i) {
            size_t subOff = cmapOffset + 4 + i * 8;
            uint16_t plat = read16(subOff);
            uint16_t enc = read16(subOff + 2);
            if (plat == 0 && (enc == 3 || enc == 4 || enc == 0)) {
                uint32_t subtableDataOffset = read32(subOff + 4);
                if (static_cast<size_t>(cmapOffset) + subtableDataOffset + 2 <= sfnt.size() &&
                    read16(static_cast<size_t>(cmapOffset) + subtableDataOffset) == 4) {
                    unicodeIndex = static_cast<int>(i);
                    break;
                }
            }
        }
    }

    if (unicodeIndex < 0) return;

    if (numSubtables > 1 || read16(static_cast<size_t>(cmapOffset) + 4) == 0) {
        if (unicodeIndex > 0) {
            size_t srcOff = static_cast<size_t>(cmapOffset) + 4 + unicodeIndex * 8;
            size_t dstOff = static_cast<size_t>(cmapOffset) + 4;
            std::memmove(&sfnt[dstOff], &sfnt[srcOff], 8);
        }
        if (read16(static_cast<size_t>(cmapOffset) + 4) == 0) {
            write16(static_cast<size_t>(cmapOffset) + 4, 3);
            write16(static_cast<size_t>(cmapOffset) + 6, 1);
        }
        write16(static_cast<size_t>(cmapOffset) + 2, 1);
    }

    // Recalculate cmap checksum
    uint32_t cmapSum = 0;
    for (size_t i = 0; i < cmapLength; i += 4) {
        uint32_t word = 0;
        for (size_t b = 0; b < 4 && i + b < cmapLength; ++b) {
            word = (word << 8) | static_cast<uint8_t>(sfnt[cmapOffset + i + b]);
        }
        if (cmapLength - i < 4) {
            word <<= (4 - (cmapLength - i)) * 8;
        }
        cmapSum += word;
    }
    write32(cmapEntryOff + 4, cmapSum);

    // Recalculate head checkSumAdjustment if head table is present
    if (headOffset && headOffset <= sfnt.size() && sfnt.size() - headOffset >= 12) {
        write32(headOffset + 8, 0);
        uint32_t fontSum = 0;
        for (size_t i = 0; i < sfnt.size(); i += 4) {
            uint32_t word = 0;
            for (size_t b = 0; b < 4 && i + b < sfnt.size(); ++b) {
                word = (word << 8) | static_cast<uint8_t>(sfnt[i + b]);
            }
            if (sfnt.size() - i < 4) {
                word <<= (4 - (sfnt.size() - i)) * 8;
            }
            fontSum += word;
        }
        write32(headOffset + 8, 0xB1B0AFBA - fontSum);
    }
}

QPDFObjectHandle makeProgramStream(QPDF& qpdf, FontProgram const& p, ProgramKind kind, bool cid,
                                   std::string const& subset, bool normalizeCmap = false) {
    std::string bytes = subset.empty() ? p.bytes : subset;
    if (normalizeCmap && kind == ProgramKind::TrueType) ensureMicrosoftUnicodeCmap(bytes);
    auto stream = QPDFObjectHandle::newStream(&qpdf, bytes);
    auto dict = stream.getDict();
    if (kind == ProgramKind::TrueType)
        dict.replaceKey("/Length1", QPDFObjectHandle::newInteger(bytes.size()));
    if (kind == ProgramKind::Type1) {
        dict.replaceKey("/Length1", QPDFObjectHandle::newInteger(p.length1));
        dict.replaceKey("/Length2", QPDFObjectHandle::newInteger(p.length2));
        dict.replaceKey("/Length3", QPDFObjectHandle::newInteger(p.length3));
    }
    char const* subtype = kind == ProgramKind::OpenType  ? "/OpenType"
                          : kind != ProgramKind::BareCff ? nullptr
                          : cid                          ? "/CIDFontType0C"
                                                         : "/Type1C";
    if (subtype) dict.replaceKey("/Subtype", QPDFObjectHandle::newName(subtype));
    return stream;
}

FT_UInt glyphForName(FT_Face face, std::string const& name) {
    if (FT_HAS_GLYPH_NAMES(face)) {
        if (FT_UInt gid = FT_Get_Name_Index(face, name.c_str())) return gid;
    }
    // The AGL uXXXX form requires uppercase digits; uniXXXX keeps its old leniency.
    auto hexValue = [](std::string const& text, bool lowercase) -> uint32_t {
        uint32_t value = 0;
        for (char c : text) {
            int digit = -1;
            if (c >= '0' && c <= '9') digit = c - '0';
            if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
            if (lowercase && c >= 'a' && c <= 'f') digit = c - 'a' + 10;
            if (digit < 0) return 0;
            value = (value << 4) | static_cast<uint32_t>(digit);
        }
        return value;
    };
    uint32_t u = 0;
    if (name.size() == 7 && name.starts_with("uni")) {
        u = hexValue(name.substr(3), true);
    } else if (name.size() >= 5 && name.size() <= 7 && name[0] == 'u' && !name.starts_with("uni")) {
        u = hexValue(name.substr(1), false);
        if (u > 0x10FFFF || (u >= 0xD800 && u <= 0xDFFF)) u = 0;
    } else if (name.size() == 1) {
        u = static_cast<uint8_t>(name[0]);
    }
    if (!u) {
        auto const* first = std::begin(kAdobeGlyphNames);
        auto const* last = std::end(kAdobeGlyphNames);
        auto it = std::lower_bound(first, last, name,
                                   [](AdobeGlyphName const& entry, std::string const& value) {
                                       return std::strcmp(entry.name, value.c_str()) < 0;
                                   });
        if (it != last && name == it->name) u = it->unicode;
    }
    return u && !FT_Select_Charmap(face, FT_ENCODING_UNICODE) ? FT_Get_Char_Index(face, u) : 0;
}

struct SimpleEncoding {
    BaseEncoding base = BaseEncoding::Standard;
    bool namedBase = false;
    std::map<int, std::string> differences;
};

SimpleEncoding parseEncoding(QPDFObjectHandle const& font) {
    SimpleEncoding enc;
    auto encoding = font.getKey("/Encoding");
    auto base = encoding.isDictionary() ? encoding.getKey("/BaseEncoding") : encoding;
    enc.namedBase =
        base.isNameAndEquals("/WinAnsiEncoding") || base.isNameAndEquals("/MacRomanEncoding");
    if (base.isNameAndEquals("/WinAnsiEncoding")) enc.base = BaseEncoding::WinAnsi;
    if (base.isNameAndEquals("/MacRomanEncoding")) enc.base = BaseEncoding::MacRoman;
    auto differences =
        encoding.isDictionary() ? encoding.getKey("/Differences") : QPDFObjectHandle();
    int code = 0;
    for (auto& item :
         differences.isArray() ? differences.getArrayAsVector() : std::vector<QPDFObjectHandle>{}) {
        if (item.isInteger()) {
            code = item.getIntValueAsInt();
        } else if (item.isName()) {
            if (code >= 0 && code <= 255) enc.differences[code] = item.getName().substr(1);
            // A code beyond the single-byte range is already unusable; advancing it
            // further can overflow when a malformed producer writes INT_MAX.
            if (code < 256) ++code;
        }
    }
    return enc;
}

bool hasKnownSimpleEncoding(QPDFObjectHandle const& font) {
    auto encoding = font.getKey("/Encoding");
    if (encoding.isNull()) return true;
    auto known = [](QPDFObjectHandle const& name) {
        return name.isNameAndEquals("/WinAnsiEncoding") ||
               name.isNameAndEquals("/MacRomanEncoding") ||
               name.isNameAndEquals("/StandardEncoding");
    };
    if (encoding.isName()) return known(encoding);
    if (!encoding.isDictionary()) return false;
    auto base = encoding.getKey("/BaseEncoding");
    return base.isNull() || known(base);
}

FT_UInt glyphForCode(FT_Face face, int code, bool symbolic, SimpleEncoding const& enc) {
    if (auto it = enc.differences.find(code); it != enc.differences.end()) {
        FT_UInt gid = it->second == ".notdef" ? 0 : glyphForName(face, it->second);
        if (gid || !symbolic) return gid;
    } else if (uint32_t u = symbolic ? 0 : baseEncodingUnicode(enc.base, code)) {
        if (!FT_Select_Charmap(face, FT_ENCODING_UNICODE)) {
            if (FT_UInt gid = FT_Get_Char_Index(face, u)) return gid;
        }
    }
    if (symbolic) {
        for (int pass = 0; pass < 2; ++pass) {
            for (int i = 0; i < face->num_charmaps; ++i) {
                if ((face->charmaps[i]->encoding == FT_ENCODING_UNICODE) != (pass == 1)) continue;
                FT_Set_Charmap(face, face->charmaps[i]);
                if (FT_UInt gid = FT_Get_Char_Index(face, code)) return gid;
                if (FT_UInt gid = FT_Get_Char_Index(face, 0xF000 | code)) return gid;
            }
        }
    }
    return 0;
}

QPDFObjectHandle buildWidths(QPDFObjectHandle const& font, FT_Face face, bool symbolic) {
    auto enc = parseEncoding(font);
    auto widths = QPDFObjectHandle::newArray();
    bool any_positive = false;
    for (int code = 0; code < 256; ++code) {
        const FT_UInt gid = glyphForCode(face, code, symbolic, enc);
        long w = 0;
        if (gid != 0 && face->units_per_EM != 0) {
            FT_Fixed advance = 0;
            FT_Get_Advance(face, gid, FT_LOAD_NO_SCALE, &advance);
            w = advance * 1000 / face->units_per_EM;
        }
        if (w > 0) any_positive = true;
        widths.appendItem(QPDFObjectHandle::newInteger(w));
    }
    return any_positive ? widths : QPDFObjectHandle();
}

void applyWidths(QPDFObjectHandle& font, QPDFObjectHandle const& widths) {
    font.replaceKey("/FirstChar", QPDFObjectHandle::newInteger(0));
    font.replaceKey("/LastChar", QPDFObjectHandle::newInteger(255));
    font.replaceKey("/Widths", widths);
}

bool reachesSameGlyphs(FT_Library lib, std::string const& subset, FT_Face original,
                       SimpleEncoding const& enc, bool symbolic = false) {
    FT_Face face = nullptr;
    if (subset.empty() || FT_New_Memory_Face(lib, reinterpret_cast<const FT_Byte*>(subset.data()),
                                             FT_Long(subset.size()), 0, &face))
        return false;
    bool same = true;
    for (int code = 0; same && code < 256; ++code)
        same =
            glyphForCode(face, code, symbolic, enc) == glyphForCode(original, code, symbolic, enc);
    FT_Done_Face(face);
    return same;
}

int unicodePreference(FT_ULong u, bool symbolic) {
    if (u >= 0xE000 && u <= 0xF8FF) return 0;
    if (!symbolic) return 1;
    if (u >= 0x2700 && u < 0x27C0) return 4;
    return u < 0x80 ? 1 : u >= 0x2000 && u < 0x2C00 ? 3 : 2;
}

std::map<FT_UInt, FT_ULong> unicodeByGlyph(FT_Face face, bool symbolic) {
    std::map<FT_UInt, FT_ULong> unicodeOf;
    if (FT_Select_Charmap(face, FT_ENCODING_UNICODE)) return unicodeOf;
    FT_UInt gid = 0;
    for (FT_ULong u = FT_Get_First_Char(face, &gid); gid; u = FT_Get_Next_Char(face, u, &gid)) {
        auto it = unicodeOf.try_emplace(gid, u).first;
        if (unicodePreference(u, symbolic) > unicodePreference(it->second, symbolic))
            it->second = u;
    }
    return unicodeOf;
}

std::map<uint32_t, uint32_t> parseToUnicode(QPDFObjectHandle const& font);

void setToUnicode(QPDF& qpdf, QPDFObjectHandle font, std::map<uint32_t, FT_ULong> const& codes,
                  bool twoByte) {
    if (codes.empty()) return;
    if (font.hasKey("/ToUnicode") && !parseToUnicode(font).empty()) return;
    std::vector<std::pair<uint32_t, FT_ULong>> valid;
    valid.reserve(codes.size());
    for (auto [code, u] : codes) {
        if (u == 0 || u == 0xFEFF || u == 0xFFFE || (u >= 0xD800 && u <= 0xDFFF) || u > 0x10FFFF)
            continue;
        valid.emplace_back(code, u);
    }
    if (valid.empty()) return;

    std::string cmap = std::string(
                           "/CIDInit /ProcSet findresource begin 12 dict begin begincmap\n"
                           "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> "
                           "def\n/CMapName /Adobe-Identity-UCS def /CMapType 2 def\n") +
                       (twoByte ? "1 begincodespacerange <0000> <FFFF> endcodespacerange\n"
                                : "1 begincodespacerange <00> <FF> endcodespacerange\n");
    size_t remaining = valid.size();
    auto it = valid.begin();
    while (remaining > 0) {
        size_t chunk = remaining > 100 ? 100 : remaining;
        cmap += std::to_string(chunk) + " beginbfchar\n";
        for (size_t i = 0; i < chunk; ++i, ++it) {
            char entry[40];
            int n = std::snprintf(entry, sizeof entry, twoByte ? "<%04X> " : "<%02X> ", it->first);
            FT_ULong u = it->second;
            if (u > 0xFFFF)
                std::snprintf(entry + n, sizeof entry - n, "<%04lX%04lX>\n",
                              0xD800 + ((u - 0x10000) >> 10), 0xDC00 + ((u - 0x10000) & 0x3FF));
            else
                std::snprintf(entry + n, sizeof entry - n, "<%04lX>\n", u);
            cmap += entry;
        }
        cmap += "endbfchar\n";
        remaining -= chunk;
    }
    cmap += "endcmap CMapName currentdict /CMap defineresource pop end end\n";
    font.replaceKey("/ToUnicode", QPDFObjectHandle::newStream(&qpdf, cmap));
}

struct UnicodeScalar {
    // A ToUnicode destination can pack a surrogate pair into one 32-bit value;
    // FreeType indexes by the decoded scalar instead.
    static uint32_t decode(uint32_t value) {
        if (value <= 0xFFFF) return value;
        uint32_t high = value >> 16, low = value & 0xFFFF;
        if (high < 0xD800 || high > 0xDBFF || low < 0xDC00 || low > 0xDFFF) return 0;
        return 0x10000 + ((high - 0xD800) << 10) + (low - 0xDC00);
    }
};

bool subsetKeepsCidGlyphs(FT_Library lib, std::string const& subset,
                          std::map<uint32_t, uint32_t> const& unicodeByCid,
                          std::map<uint32_t, FT_UInt> const& cidGlyph) {
    FT_Face face = nullptr;
    if (subset.empty() || FT_New_Memory_Face(lib, reinterpret_cast<const FT_Byte*>(subset.data()),
                                             FT_Long(subset.size()), 0, &face))
        return false;
    bool same = !FT_Select_Charmap(face, FT_ENCODING_UNICODE);
    for (auto const& [cid, gid] : cidGlyph) {
        auto it = unicodeByCid.find(cid);
        uint32_t scalar = it == unicodeByCid.end() ? 0 : it->second;
        if (!scalar || FT_Get_Char_Index(face, scalar) != gid) {
            same = false;
            break;
        }
    }
    FT_Done_Face(face);
    return same;
}

// Predefined CJK CMaps mix one- and two-byte character codes. The ToUnicode
// map must use the same code lengths as the source CMap, not the CID values.
void setCjkToUnicode(QPDF& qpdf, QPDFObjectHandle font, std::map<uint32_t, FT_ULong> const& codes,
                     bool rksj) {
    if (codes.empty()) return;
    if (font.hasKey("/ToUnicode") && !parseToUnicode(font).empty()) return;
    std::vector<std::pair<uint32_t, FT_ULong>> valid;
    for (auto [code, u] : codes) {
        if (u == 0 || u == 0xFEFF || u == 0xFFFE || (u >= 0xD800 && u <= 0xDFFF) || u > 0x10FFFF ||
            code > 0xFFFF)
            continue;
        valid.emplace_back(code, u);
    }
    if (valid.empty()) return;
    std::string cmap =
        "/CIDInit /ProcSet findresource begin 12 dict begin begincmap\n"
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
        "/CMapName /Adobe-Identity-UCS def /CMapType 2 def\n";
    if (rksj)
        cmap +=
            "4 begincodespacerange\n<00> <80>\n<A0> <DF>\n<8140> <9FFC>\n<E040> <FCFC>\n"
            "endcodespacerange\n";
    else
        cmap += "2 begincodespacerange\n<00> <80>\n<A1A1> <FEFE>\nendcodespacerange\n";
    size_t remaining = valid.size();
    auto it = valid.begin();
    while (remaining > 0) {
        size_t chunk = remaining > 100 ? 100 : remaining;
        cmap += std::to_string(chunk) + " beginbfchar\n";
        for (size_t i = 0; i < chunk; ++i, ++it) {
            char entry[40];
            int n = it->first <= 0xFF ? std::snprintf(entry, sizeof entry, "<%02X> ", it->first)
                                      : std::snprintf(entry, sizeof entry, "<%04X> ", it->first);
            FT_ULong u = it->second;
            if (u > 0xFFFF)
                std::snprintf(entry + n, sizeof entry - n, "<%04lX%04lX>\n",
                              0xD800 + ((u - 0x10000) >> 10), 0xDC00 + ((u - 0x10000) & 0x3FF));
            else
                std::snprintf(entry + n, sizeof entry - n, "<%04lX>\n", u);
            cmap += entry;
        }
        cmap += "endbfchar\n";
        remaining -= chunk;
    }
    cmap += "endcmap CMapName currentdict /CMap defineresource pop end end\n";
    font.replaceKey("/ToUnicode", QPDFObjectHandle::newStream(&qpdf, cmap));
}

// CIDs are two-byte codes for the Identity encodings this rewrite supports, so a
// ToUnicode mapping outside that range cannot describe the document and is rejected
// instead of being allowed to size the generated CIDToGIDMap.
constexpr uint32_t kMaxCid = 0xFFFF;
// Overlapping full-width ranges would otherwise cost 65536 inserts per line.
constexpr uint64_t kMaxToUnicodeEntries = 1 << 20;

// Values are decoded Unicode scalars; surrogate pairs are resolved here, once.
std::map<uint32_t, uint32_t> parseToUnicode(QPDFObjectHandle const& font) {
    std::map<uint32_t, uint32_t> map;
    auto stream = font.getKey("/ToUnicode");
    if (!stream.isStream()) return map;
    // Inherited mappings are not in this stream; substituting a program without
    // resolving them would drop every inherited code from /CIDToGIDMap.
    if (stream.getDict().hasKey("/UseCMap")) return {};
    std::shared_ptr<Buffer> data;
    try {
        data = stream.getStreamData(qpdf_dl_generalized);
    } catch (std::exception const&) {
        return {};
    }
    if (!data || !data->getSize()) return map;
    std::string text(reinterpret_cast<char const*>(data->getBuffer()), data->getSize());
    if (text.find("usecmap") != std::string::npos) return {};

    // PDF hex strings may interleave whitespace and pad an odd final digit with
    // zero. The byte count decides whether the value can name a CID or a scalar.
    auto hexAt = [&](size_t& pos, uint32_t& value, size_t& bytes) {
        if (pos >= text.size() || text[pos] != '<') return false;
        ++pos;
        std::string digits;
        while (pos < text.size() && text[pos] != '>') {
            unsigned char c = uint8_t(text[pos++]);
            if (std::isspace(c)) continue;
            if (!std::isxdigit(c) || digits.size() >= 8) return false;
            digits += char(c);
        }
        if (pos >= text.size() || digits.empty()) return false;
        ++pos;
        if (digits.size() % 2) digits += '0';
        value = uint32_t(std::strtoul(digits.c_str(), nullptr, 16));
        bytes = digits.size() / 2;
        return true;
    };
    auto validDestination = [](uint32_t value, size_t bytes) {
        if (bytes <= 2) return true;
        // Four bytes is a surrogate pair only when it decodes to a valid scalar.
        return bytes == 4 && UnicodeScalar::decode(value) != 0;
    };
    uint64_t entries = 0;
    auto skipSpace = [&](size_t& pos) {
        while (pos < text.size()) {
            unsigned char c = uint8_t(text[pos]);
            if (std::isspace(c)) {
                ++pos;
            } else if (c == '%') {
                while (pos < text.size() && text[pos] != '\n' && text[pos] != '\r') ++pos;
            } else {
                break;
            }
        }
    };

    auto parseChars = [&](size_t pos, size_t end) {
        while (pos < end) {
            skipSpace(pos);
            if (pos >= end) break;
            uint32_t code = 0;
            size_t codeBytes = 0;
            if (!hexAt(pos, code, codeBytes) || codeBytes > 2 || code > kMaxCid) return false;
            skipSpace(pos);
            uint32_t unicode = 0;
            size_t destinationBytes = 0;
            if (!hexAt(pos, unicode, destinationBytes) ||
                !validDestination(unicode, destinationBytes) || ++entries > kMaxToUnicodeEntries)
                return false;
            map[code] = UnicodeScalar::decode(unicode);
        }
        return true;
    };
    auto parseRanges = [&](size_t pos, size_t end) {
        while (pos < end) {
            skipSpace(pos);
            if (pos >= end) break;
            uint32_t low = 0;
            size_t lowBytes = 0;
            if (!hexAt(pos, low, lowBytes) || lowBytes > 2) return false;
            skipSpace(pos);
            uint32_t high = 0;
            size_t highBytes = 0;
            if (!hexAt(pos, high, highBytes) || highBytes > 2 || high < low || high > kMaxCid)
                return false;
            skipSpace(pos);
            if (pos < end && text[pos] == '[') {
                ++pos;
                uint64_t expected = uint64_t(high) - low + 1;
                if ((entries += expected) > kMaxToUnicodeEntries) return false;
                for (uint64_t i = 0; i < expected; ++i) {
                    skipSpace(pos);
                    uint32_t unicode = 0;
                    size_t destinationBytes = 0;
                    if (!hexAt(pos, unicode, destinationBytes) ||
                        !validDestination(unicode, destinationBytes))
                        return false;
                    map[low + uint32_t(i)] = UnicodeScalar::decode(unicode);
                }
                skipSpace(pos);
                if (pos >= end || text[pos] != ']') return false;
                ++pos;
            } else {
                uint32_t unicode = 0;
                size_t destinationBytes = 0;
                if (!hexAt(pos, unicode, destinationBytes)) return false;
                if (!validDestination(unicode, destinationBytes)) return false;
                if ((entries += uint64_t(high) - low + 1) > kMaxToUnicodeEntries) return false;
                if (destinationBytes == 4) {
                    // A supplementary scalar can seed a range as long as the
                    // low byte does not overflow and every decoded value is a
                    // valid scalar.
                    if ((unicode & 0xFF) + (high - low) > 0xFF) return false;
                    for (uint32_t code = low; code <= high; ++code) {
                        uint32_t value = UnicodeScalar::decode(unicode + (code - low));
                        if (value == 0) return false;
                        map[code] = value;
                    }
                } else if (destinationBytes <= 2) {
                    uint64_t base = unicode;
                    for (uint32_t code = low; code <= high; ++code) {
                        uint64_t value = base + (code - low);
                        // A two-byte destination cannot carry past U+FFFF; leave it unmapped.
                        map[code] = value > 0xFFFF ? 0 : uint32_t(value);
                    }
                } else {
                    return false;
                }
            }
        }
        return true;
    };

    size_t pos = 0;
    while ((pos = text.find("beginbfchar", pos)) != std::string::npos) {
        pos += std::strlen("beginbfchar");
        size_t end = text.find("endbfchar", pos);
        if (end == std::string::npos || !parseChars(pos, end)) return {};
        pos = end + std::strlen("endbfchar");
    }
    pos = 0;
    while ((pos = text.find("beginbfrange", pos)) != std::string::npos) {
        pos += std::strlen("beginbfrange");
        size_t end = text.find("endbfrange", pos);
        if (end == std::string::npos || !parseRanges(pos, end)) return {};
        pos = end + std::strlen("endbfrange");
    }
    return map;
}

std::set<uint32_t> widthCids(QPDFObjectHandle const& font) {
    std::set<uint32_t> cids;
    auto widths = font.getKey("/W");
    if (!widths.isArray()) return cids;
    auto items = widths.getArrayAsVector();
    for (size_t i = 0; i < items.size();) {
        if (!items[i].isInteger()) break;
        long long first = items[i++].getIntValue();
        if (first < 0 || first > static_cast<long long>(kMaxCid) || i >= items.size()) break;
        if (items[i].isArray()) {
            auto list = items[i++].getArrayAsVector();
            for (size_t j = 0; j < list.size() && size_t(first) + j <= kMaxCid; ++j)
                cids.insert(uint32_t(first + static_cast<long long>(j)));
        } else if (items[i].isInteger()) {
            long long last = items[i++].getIntValue();
            if (i >= items.size()) break;
            ++i;
            if (last < first || last > static_cast<long long>(kMaxCid)) break;
            for (uint32_t cid = uint32_t(first); cid <= uint32_t(last); ++cid) cids.insert(cid);
        } else {
            break;
        }
    }
    return cids;
}

struct ContentOperand {
    enum class Kind { Name, String, Array, Other };
    Kind kind = Kind::Other;
    std::string text;
    std::vector<std::string> strings;
};

struct ContentToken {
    bool word = false;
    std::string text;
    ContentOperand operand;
};

// PDF whitespace includes NUL, which std::isspace does not recognize. Using
// std::isspace here would split a token at NUL and can desynchronize the
// content scan that decides whether a CID substitute is safe.
inline bool isPdfWhitespace(unsigned char c) {
    return c == 0x00 || c == 0x09 || c == 0x0A || c == 0x0C || c == 0x0D || c == 0x20;
}

inline bool isPdfDelimiter(unsigned char c) {
    return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' || c == '{' ||
           c == '}' || c == '/' || c == '%';
}

struct ContentLexer {
    std::string_view data;
    size_t pos = 0;
    bool malformed = false;
    int array_depth = 0;

    void skipSpace() {
        while (pos < data.size()) {
            unsigned char c = static_cast<unsigned char>(data[pos]);
            if (isPdfWhitespace(c)) {
                ++pos;
            } else if (c == '%') {
                while (pos < data.size() && data[pos] != '\n' && data[pos] != '\r') ++pos;
            } else {
                break;
            }
        }
    }

    bool literal(std::string& out) {
        if (pos >= data.size() || data[pos] != '(') return false;
        ++pos;
        int depth = 1;
        while (pos < data.size() && depth > 0) {
            char c = data[pos++];
            if (c == '\\') {
                if (pos >= data.size()) break;
                char e = data[pos++];
                switch (e) {
                    case 'n':
                        out += '\n';
                        break;
                    case 'r':
                        out += '\r';
                        break;
                    case 't':
                        out += '\t';
                        break;
                    case 'b':
                        out += '\b';
                        break;
                    case 'f':
                        out += '\f';
                        break;
                    case '\n':
                        break;
                    case '\r':
                        if (pos < data.size() && data[pos] == '\n') ++pos;
                        break;
                    default:
                        if (e >= '0' && e <= '7') {
                            int value = e - '0';
                            for (int i = 0;
                                 i < 2 && pos < data.size() && data[pos] >= '0' && data[pos] <= '7';
                                 ++i) {
                                value = value * 8 + (data[pos++] - '0');
                            }
                            out += static_cast<char>(value & 0xFF);
                        } else {
                            out += e;
                        }
                }
            } else if (c == '(') {
                ++depth;
                out += c;
            } else if (c == ')') {
                --depth;
                if (depth > 0) out += c;
            } else {
                out += c;
            }
        }
        return depth == 0;
    }

    bool hex(std::string& out) {
        if (pos >= data.size() || data[pos] != '<') return false;
        ++pos;
        int first_nibble = -1;
        while (pos < data.size() && data[pos] != '>') {
            unsigned char c = static_cast<unsigned char>(data[pos++]);
            if (isPdfWhitespace(c)) continue;
            int val = -1;
            if (c >= '0' && c <= '9') {
                val = c - '0';
            } else if (c >= 'a' && c <= 'f') {
                val = c - 'a' + 10;
            } else if (c >= 'A' && c <= 'F') {
                val = c - 'A' + 10;
            } else {
                return false;
            }
            if (first_nibble < 0) {
                first_nibble = val;
            } else {
                out += static_cast<char>((first_nibble << 4) | val);
                first_nibble = -1;
            }
        }
        if (pos >= data.size()) return false;
        ++pos;
        if (first_nibble >= 0) {
            out += static_cast<char>(first_nibble << 4);
        }
        return true;
    }

    bool name(std::string& out) {
        if (pos >= data.size() || data[pos] != '/') return false;
        ++pos;
        out += '/';
        auto hex_val = [](char ch) -> int {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
            if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
            return 0;
        };
        while (pos < data.size()) {
            unsigned char c = static_cast<unsigned char>(data[pos]);
            if (isPdfWhitespace(c) || isPdfDelimiter(c)) {
                break;
            }
            if (c == '#' && pos + 2 < data.size() &&
                std::isxdigit(static_cast<unsigned char>(data[pos + 1])) &&
                std::isxdigit(static_cast<unsigned char>(data[pos + 2]))) {
                out += static_cast<char>((hex_val(data[pos + 1]) << 4) | hex_val(data[pos + 2]));
                pos += 3;
            } else {
                out += static_cast<char>(c);
                ++pos;
            }
        }
        return true;
    }

    bool dictionary() {
        if (pos + 1 >= data.size() || data[pos] != '<' || data[pos + 1] != '<') return false;
        pos += 2;
        int depth = 1;
        while (pos < data.size() && depth > 0) {
            if (data[pos] == '(') {
                std::string ignored;
                if (!literal(ignored)) return false;
            } else if (data[pos] == '<' && pos + 1 < data.size() && data[pos + 1] == '<') {
                pos += 2;
                ++depth;
            } else if (data[pos] == '>' && pos + 1 < data.size() && data[pos + 1] == '>') {
                pos += 2;
                --depth;
            } else if (data[pos] == '<') {
                std::string ignored;
                if (!hex(ignored)) return false;
            } else {
                ++pos;
            }
        }
        return depth == 0;
    }

    bool array(ContentOperand& out) {
        if (pos >= data.size() || data[pos] != '[') return false;
        ++pos;
        if (++array_depth > 32) {
            malformed = true;
            --array_depth;
            return false;
        }
        out.kind = ContentOperand::Kind::Array;
        while (pos < data.size()) {
            skipSpace();
            if (pos >= data.size()) {
                --array_depth;
                return false;
            }
            if (data[pos] == ']') {
                ++pos;
                --array_depth;
                return true;
            }
            ContentToken token;
            if (!next(token)) {
                --array_depth;
                return false;
            }
            if (!token.word) {
                if (token.operand.kind == ContentOperand::Kind::String) {
                    out.strings.push_back(token.operand.text);
                } else if (token.operand.kind == ContentOperand::Kind::Array) {
                    out.strings.insert(out.strings.end(), token.operand.strings.begin(),
                                       token.operand.strings.end());
                }
            }
        }
        --array_depth;
        return false;
    }

    bool next(ContentToken& out) {
        skipSpace();
        if (pos >= data.size()) return false;
        out = ContentToken{};
        char c = data[pos];
        if (c == '(') {
            out.operand.kind = ContentOperand::Kind::String;
            if (!literal(out.operand.text)) {
                malformed = true;
                return false;
            }
            return true;
        }
        if (c == '<') {
            if (pos + 1 < data.size() && data[pos + 1] == '<') {
                out.operand.kind = ContentOperand::Kind::Other;
                if (!dictionary()) {
                    malformed = true;
                    return false;
                }
                return true;
            }
            out.operand.kind = ContentOperand::Kind::String;
            if (!hex(out.operand.text)) {
                malformed = true;
                return false;
            }
            return true;
        }
        if (c == '[') {
            if (!array(out.operand)) {
                malformed = true;
                return false;
            }
            return true;
        }
        if (c == ']' || c == '>' || c == ')' || c == '}' || c == '{') {
            ++pos;
            out.operand.kind = ContentOperand::Kind::Other;
            return true;
        }
        if (c == '/') {
            out.operand.kind = ContentOperand::Kind::Name;
            return name(out.operand.text);
        }
        size_t start = pos;
        while (pos < data.size()) {
            unsigned char ch = static_cast<unsigned char>(data[pos]);
            if (isPdfWhitespace(ch) || isPdfDelimiter(ch)) {
                break;
            }
            ++pos;
        }
        if (pos == start) return false;
        std::string value(data.substr(start, pos - start));
        bool numeric = value.find_first_not_of("0123456789+-.") == std::string::npos;
        if (numeric) {
            out.word = false;
            out.operand.kind = ContentOperand::Kind::Other;
            out.operand.text = std::move(value);
        } else {
            out.word = true;
            out.text = std::move(value);
        }
        return true;
    }

    void skipInlineImage() {
        // ISO 32000-1 7.2.2: EI is a token, so it must be separated from the
        // image bytes by whitespace and from the next token by whitespace or a
        // delimiter. Requiring both boundaries avoids treating a binary "EI"
        // sequence inside the image data as the end marker. A stream that
        // violates the delimiter rule is reported malformed so callers fail
        // closed instead of trusting a partial scan.
        ContentToken token;
        while (next(token)) {
            if (token.word && token.text == "ID") {
                if (pos < data.size() && isPdfWhitespace(static_cast<unsigned char>(data[pos])))
                    ++pos;
                while (pos + 1 < data.size()) {
                    if (pos > 0 && isPdfWhitespace(static_cast<unsigned char>(data[pos - 1])) &&
                        data[pos] == 'E' && data[pos + 1] == 'I') {
                        const size_t after = pos + 2;
                        if (after >= data.size() ||
                            isPdfWhitespace(static_cast<unsigned char>(data[after])) ||
                            isPdfDelimiter(static_cast<unsigned char>(data[after]))) {
                            pos = after;
                            return;
                        }
                    }
                    ++pos;
                }
                malformed = true;
                return;
            }
        }
        malformed = true;
    }
};

bool sameFont(QPDFObjectHandle const& a, QPDFObjectHandle const& b) {
    if (!a.isDictionary() || !b.isDictionary()) return false;
    if (a.isIndirect() && b.isIndirect()) return a.getObjGen() == b.getObjGen();
    try {
        return a.unparse() == b.unparse();
    } catch (...) {
        return false;
    }
}

enum class CidEncoding {
    TwoByte,
    SingleByte,
    Rksj,
    RksjProp,
    RksjVert,
    RksjPropVert,
    KscEuc,
    KscEucVert,
    GbEuc,
    GbEucVert
};

constexpr bool isRksjCidEncoding(CidEncoding enc) {
    return enc == CidEncoding::Rksj || enc == CidEncoding::RksjProp ||
           enc == CidEncoding::RksjVert || enc == CidEncoding::RksjPropVert;
}

constexpr bool isRksjPropCidEncoding(CidEncoding enc) {
    return enc == CidEncoding::RksjProp || enc == CidEncoding::RksjPropVert;
}

constexpr bool isKscEucCidEncoding(CidEncoding enc) {
    return enc == CidEncoding::KscEuc || enc == CidEncoding::KscEucVert;
}

constexpr bool isGbEucCidEncoding(CidEncoding enc) {
    return enc == CidEncoding::GbEuc || enc == CidEncoding::GbEucVert;
}

constexpr bool isVerticalCidEncoding(CidEncoding enc) {
    return enc == CidEncoding::RksjVert || enc == CidEncoding::RksjPropVert ||
           enc == CidEncoding::KscEucVert || enc == CidEncoding::GbEucVert;
}

template <typename Range, size_t N>
bool lookupCMapRange(Range const (&ranges)[N], uint16_t code, uint32_t& out) {
    auto it = std::lower_bound(std::begin(ranges), std::end(ranges), code,
                               [](Range const& range, uint16_t value) { return range.hi < value; });
    if (it == std::end(ranges) || code < it->lo) return false;
    out = it->cid + (code - it->lo);
    return true;
}

bool japan1CidForCode(uint16_t code, uint32_t& cid, bool proportional = false,
                      bool vertical = false) {
    if (vertical && lookupCMapRange(kJapan1VertCodeRanges, code, cid)) return true;
    // Codes in the printable ASCII block map linearly; skip the table search.
    if (proportional && code >= 0x0020 && code <= 0x007E) {
        cid = 1 + (code - 0x0020);
        return true;
    }
    if (code >= 0x0020 && code <= 0x007D) {
        cid = 231 + (code - 0x0020);
        return true;
    }
    if (code < 0x0020) return false;
    static thread_local Japan1CodeRange const* last = nullptr;
    if (last && code >= last->lo && code <= last->hi) {
        cid = last->cid + (code - last->lo);
        return true;
    }
    auto it = std::lower_bound(
        std::begin(kJapan1CodeRanges), std::end(kJapan1CodeRanges), code,
        [](Japan1CodeRange const& range, uint16_t value) { return range.hi < value; });
    if (it == std::end(kJapan1CodeRanges) || code < it->lo) return false;
    last = &*it;
    cid = it->cid + (code - it->lo);
    return true;
}

bool japan1UnicodeForCid(uint32_t cid, uint32_t& unicode) {
    if (cid > 0xFFFF) return false;
    auto const cid16 = static_cast<uint16_t>(cid);
    // Adjacent CIDs usually resolve to the same range; probe it first.
    static thread_local Japan1UnicodeRange const* last = nullptr;
    if (last && cid16 >= last->cidLo && cid16 <= last->cidHi) {
        unicode = last->unicode + (cid - last->cidLo);
        return true;
    }
    auto it = std::lower_bound(
        std::begin(kJapan1UnicodeRanges), std::end(kJapan1UnicodeRanges), cid16,
        [](Japan1UnicodeRange const& range, uint16_t value) { return range.cidHi < value; });
    if (it == std::end(kJapan1UnicodeRanges) || cid < it->cidLo) return false;
    last = &*it;
    unicode = it->unicode + (cid - it->cidLo);
    return true;
}

bool korea1CidForCode(uint16_t code, uint32_t& cid, bool vertical = false) {
    if (vertical && lookupCMapRange(kKorea1VertCodeRanges, code, cid)) return true;
    if (code >= 0x0020 && code <= 0x007E) {
        cid = 8094 + (code - 0x0020);
        return true;
    }
    if (code < 0x0020) return false;
    static thread_local Korea1CodeRange const* last = nullptr;
    if (last && code >= last->lo && code <= last->hi) {
        cid = last->cid + (code - last->lo);
        return true;
    }
    auto it = std::lower_bound(
        std::begin(kKorea1CodeRanges), std::end(kKorea1CodeRanges), code,
        [](Korea1CodeRange const& range, uint16_t value) { return range.hi < value; });
    if (it == std::end(kKorea1CodeRanges) || code < it->lo) return false;
    last = &*it;
    cid = it->cid + (code - it->lo);
    return true;
}

bool korea1UnicodeForCid(uint32_t cid, uint32_t& unicode) {
    if (cid > 0xFFFF) return false;
    auto const cid16 = static_cast<uint16_t>(cid);
    // Adjacent CIDs usually resolve to the same range; probe it first.
    static thread_local Korea1UnicodeRange const* last = nullptr;
    if (last && cid16 >= last->cidLo && cid16 <= last->cidHi) {
        unicode = last->unicode + (cid - last->cidLo);
        return true;
    }
    auto it = std::lower_bound(
        std::begin(kKorea1UnicodeRanges), std::end(kKorea1UnicodeRanges), cid16,
        [](Korea1UnicodeRange const& range, uint16_t value) { return range.cidHi < value; });
    if (it == std::end(kKorea1UnicodeRanges) || cid < it->cidLo) return false;
    last = &*it;
    unicode = it->unicode + (cid - it->cidLo);
    return true;
}

bool gb1CidForCode(uint16_t code, uint32_t& cid, bool vertical = false) {
    if (vertical && lookupCMapRange(kGb1VertCodeRanges, code, cid)) return true;
    if (code == 0x0020) {
        cid = 7716;
        return true;
    }
    if (code >= 0x0021 && code <= 0x007E) {
        cid = 814 + (code - 0x0021);
        return true;
    }
    if (code < 0x0020) return false;
    static thread_local Gb1CodeRange const* last = nullptr;
    if (last && code >= last->lo && code <= last->hi) {
        cid = last->cid + (code - last->lo);
        return true;
    }
    auto it = std::lower_bound(
        std::begin(kGb1CodeRanges), std::end(kGb1CodeRanges), code,
        [](Gb1CodeRange const& range, uint16_t value) { return range.hi < value; });
    if (it == std::end(kGb1CodeRanges) || code < it->lo) return false;
    last = &*it;
    cid = it->cid + (code - it->lo);
    return true;
}

bool gb1UnicodeForCid(uint32_t cid, uint32_t& unicode) {
    if (cid > 0xFFFF) return false;
    auto const cid16 = static_cast<uint16_t>(cid);
    // Adjacent CIDs usually resolve to the same range; probe it first.
    static thread_local Gb1UnicodeRange const* last = nullptr;
    if (last && cid16 >= last->cidLo && cid16 <= last->cidHi) {
        unicode = last->unicode + (cid - last->cidLo);
        return true;
    }
    auto it = std::lower_bound(
        std::begin(kGb1UnicodeRanges), std::end(kGb1UnicodeRanges), cid16,
        [](Gb1UnicodeRange const& range, uint16_t value) { return range.cidHi < value; });
    if (it == std::end(kGb1UnicodeRanges) || cid < it->cidLo) return false;
    last = &*it;
    unicode = it->unicode + (cid - it->cidLo);
    return true;
}

void collectStringCids(std::string_view bytes, std::set<uint32_t>& cids, std::set<uint32_t>* codes,
                       bool& complete, CidEncoding encoding = CidEncoding::TwoByte) {
    if (encoding == CidEncoding::SingleByte) {
        for (unsigned char ch : bytes) {
            cids.insert(static_cast<uint32_t>(ch));
            if (codes) codes->insert(static_cast<uint32_t>(ch));
        }
        return;
    }
    if (isRksjCidEncoding(encoding)) {
        bool proportional = isRksjPropCidEncoding(encoding);
        bool vertical = isVerticalCidEncoding(encoding);
        for (size_t i = 0; i < bytes.size();) {
            unsigned char lead = static_cast<unsigned char>(bytes[i]);
            uint16_t code = lead;
            if ((lead >= 0x81 && lead <= 0x9F) || (lead >= 0xE0 && lead <= 0xFC)) {
                if (i + 1 >= bytes.size()) {
                    complete = false;
                    return;
                }
                code =
                    static_cast<uint16_t>((lead << 8) | static_cast<unsigned char>(bytes[i + 1]));
                i += 2;
            } else {
                ++i;
            }
            uint32_t cid = 0;
            if (!japan1CidForCode(code, cid, proportional, vertical)) {
                complete = false;
                return;
            }
            if (codes) codes->insert(code);
            if (cid) cids.insert(cid);
        }
        return;
    }
    if (isKscEucCidEncoding(encoding) || isGbEucCidEncoding(encoding)) {
        bool ksc = isKscEucCidEncoding(encoding);
        bool vertical = isVerticalCidEncoding(encoding);
        for (size_t i = 0; i < bytes.size();) {
            unsigned char lead = static_cast<unsigned char>(bytes[i]);
            uint16_t code = lead;
            if (lead >= 0x80) {
                if (i + 1 >= bytes.size()) {
                    complete = false;
                    return;
                }
                code =
                    static_cast<uint16_t>((lead << 8) | static_cast<unsigned char>(bytes[i + 1]));
                i += 2;
            } else {
                ++i;
            }
            uint32_t cid = 0;
            bool ok =
                ksc ? korea1CidForCode(code, cid, vertical) : gb1CidForCode(code, cid, vertical);
            if (!ok) {
                complete = false;
                return;
            }
            if (codes) codes->insert(code);
            if (cid) cids.insert(cid);
        }
        return;
    }
    if ((bytes.size() % 2) != 0) complete = false;
    for (size_t i = 0; i + 1 < bytes.size(); i += 2) {
        uint32_t cid = (static_cast<uint32_t>(static_cast<unsigned char>(bytes[i])) << 8) |
                       static_cast<unsigned char>(bytes[i + 1]);
        if (codes) codes->insert(cid);
        if (cid) cids.insert(cid);
    }
}

struct CidScanResult {
    std::set<uint32_t> cids;
    std::set<uint32_t> codes;
    bool complete = true;
};

// Stream, inherited font selection, and the inherited resources its names resolve in.
using ScanKey = std::tuple<QPDFObjGen, bool, QPDFObjGen>;

// Keys persist so shared streams are scanned once per document; a stream inheriting
// direct resources cannot be pinned, so its key is released after the scan.
bool enterScan(std::set<ScanKey>& seen, QPDFObjectHandle const& stream, bool selected,
               QPDFObjectHandle const& fallback, ScanKey& key, bool& release) {
    release = false;
    if (!stream.isIndirect()) return true;
    bool inherits = !stream.getDict().getKey("/Resources").isDictionary();
    bool pinned = !inherits || fallback.isIndirect();
    key = {stream.getObjGen(), selected,
           inherits && fallback.isIndirect() ? fallback.getObjGen() : QPDFObjGen()};
    if (!seen.insert(key).second) return false;
    release = !pinned;
    return true;
}

void scanResourceStreams(QPDFObjectHandle const& resources, QPDFObjectHandle const& target,
                         std::set<uint32_t>& cids, std::set<uint32_t>& codes, int depth,
                         std::set<ScanKey>& seenStreams, int& budget, bool& complete,
                         CidEncoding encoding = CidEncoding::TwoByte);

void scanContentStream(std::string_view data, QPDFObjectHandle const& resources,
                       QPDFObjectHandle const& target, std::set<uint32_t>& cids,
                       std::set<uint32_t>& codes, int depth, std::set<ScanKey>& seenStreams,
                       int& budget, bool& complete, CidEncoding encoding = CidEncoding::TwoByte,
                       bool initialSelected = false) {
    if (depth > 16 || budget-- <= 0) {
        complete = false;
        return;
    }
    ContentLexer lexer{data};
    std::vector<ContentOperand> operands;
    std::vector<bool> fontStack;
    operands.reserve(64);
    fontStack.reserve(16);
    QPDFObjectHandle fonts;
    QPDFObjectHandle extgstate;
    QPDFObjectHandle xobjects;
    if (resources.isDictionary()) {
        fonts = resources.getKey("/Font");
        extgstate = resources.getKey("/ExtGState");
        xobjects = resources.getKey("/XObject");
    }
    bool selected = initialSelected;
    ContentToken token;
    while (lexer.next(token)) {
        if (!token.word) {
            operands.push_back(std::move(token.operand));
            if (operands.size() > 64) operands.erase(operands.begin(), operands.begin() + 32);
            continue;
        }
        std::string const& op = token.text;
        if (op == "q") {
            fontStack.push_back(selected);
        } else if (op == "Q") {
            if (!fontStack.empty()) {
                selected = fontStack.back();
                fontStack.pop_back();
            }
        } else if (op == "Tf" && operands.size() >= 2) {
            // Resolve the named font before collecting its text codes.
            auto const& fontName = operands[operands.size() - 2];
            selected = false;
            if (fontName.kind == ContentOperand::Kind::Name) {
                if (fonts.isDictionary()) {
                    auto font = fonts.getKey(fontName.text);
                    selected = sameFont(font, target);
                }
            }
        } else if (op == "gs" && !operands.empty() &&
                   operands.back().kind == ContentOperand::Kind::Name) {
            if (extgstate.isDictionary()) {
                auto gsDict = extgstate.getKey(operands.back().text);
                if (gsDict.isDictionary() && gsDict.hasKey("/Font")) {
                    auto fontEntry = gsDict.getKey("/Font");
                    if (fontEntry.isArray() && fontEntry.getArrayNItems() > 0) {
                        selected = sameFont(fontEntry.getArrayItem(0), target);
                    } else {
                        complete = false;
                    }
                }
            }
        } else if (op == "Tj" && !operands.empty() &&
                   operands.back().kind == ContentOperand::Kind::String) {
            // Strings are the only source of character codes.
            if (selected) collectStringCids(operands.back().text, cids, &codes, complete, encoding);
        } else if (op == "TJ" && !operands.empty() &&
                   operands.back().kind == ContentOperand::Kind::Array) {
            if (selected)
                for (auto const& text : operands.back().strings)
                    collectStringCids(text, cids, &codes, complete, encoding);
        } else if ((op == "'" || op == "\"") && !operands.empty() &&
                   operands.back().kind == ContentOperand::Kind::String) {
            if (selected) collectStringCids(operands.back().text, cids, &codes, complete, encoding);
        } else if (op == "Do" && !operands.empty() &&
                   operands.back().kind == ContentOperand::Kind::Name) {
            if (resources.isDictionary()) {
                auto xobjectDict = resources.getKey("/XObject");
                if (xobjectDict.isDictionary()) {
                    auto form = xobjectDict.getKey(operands.back().text);
                    if (form.isStream() &&
                        form.getDict().getKey("/Subtype").isNameAndEquals("/Form")) {
                        ScanKey key;
                        bool release = false;
                        if (enterScan(seenStreams, form, selected, resources, key, release)) {
                            auto formResources = form.getDict().getKey("/Resources");
                            if (!formResources.isDictionary()) formResources = resources;
                            try {
                                auto streamData = form.getStreamData(qpdf_dl_generalized);
                                if (streamData && streamData->getSize()) {
                                    std::string_view content(
                                        reinterpret_cast<char const*>(streamData->getBuffer()),
                                        streamData->getSize());
                                    scanContentStream(content, formResources, target, cids, codes,
                                                      depth + 1, seenStreams, budget, complete,
                                                      encoding, selected);
                                    scanResourceStreams(formResources, target, cids, codes,
                                                        depth + 1, seenStreams, budget, complete,
                                                        encoding);
                                }
                            } catch (...) {
                                complete = false;
                            }
                            if (release) seenStreams.erase(key);
                        }
                    }
                }
            }
        } else if (op == "BI") {
            lexer.skipInlineImage();
        }
        operands.clear();
    }
    lexer.skipSpace();
    if (lexer.malformed || lexer.pos < lexer.data.size()) complete = false;
}

void scanResourceStreams(QPDFObjectHandle const& resources, QPDFObjectHandle const& target,
                         std::set<uint32_t>& cids, std::set<uint32_t>& codes, int depth,
                         std::set<ScanKey>& seenStreams, int& budget, bool& complete,
                         CidEncoding encoding) {
    if (depth > 16 || budget <= 0 || !resources.isDictionary()) {
        if (budget <= 0) complete = false;
        return;
    }
    auto scanStream = [&](QPDFObjectHandle stream, QPDFObjectHandle const& fallbackResources) {
        if (!stream.isStream() || budget <= 0) {
            if (budget <= 0) complete = false;
            return;
        }
        ScanKey key;
        bool release = false;
        if (!enterScan(seenStreams, stream, false, fallbackResources, key, release)) return;
        auto streamResources = stream.getDict().getKey("/Resources");
        if (!streamResources.isDictionary()) streamResources = fallbackResources;
        try {
            auto data = stream.getStreamData(qpdf_dl_generalized);
            if (data && data->getSize()) {
                std::string_view content(reinterpret_cast<char const*>(data->getBuffer()),
                                         data->getSize());
                scanContentStream(content, streamResources, target, cids, codes, depth + 1,
                                  seenStreams, budget, complete, encoding);
                scanResourceStreams(streamResources, target, cids, codes, depth + 1, seenStreams,
                                    budget, complete, encoding);
            }
        } catch (...) {
            complete = false;
        }
        if (release) seenStreams.erase(key);
    };

    auto patterns = resources.getKey("/Pattern");
    if (patterns.isDictionary()) {
        for (auto const& entry : patterns.getDictAsMap()) scanStream(entry.second, resources);
    }

    auto extGStates = resources.getKey("/ExtGState");
    if (extGStates.isDictionary()) {
        for (auto const& entry : extGStates.getDictAsMap()) {
            auto gs = entry.second;
            if (!gs.isDictionary()) continue;
            auto smask = gs.getKey("/SMask");
            if (!smask.isDictionary()) continue;
            auto g = smask.getKey("/G");
            if (!g.isStream()) continue;
            auto gResources = g.getDict().getKey("/Resources");
            if (!gResources.isDictionary()) gResources = resources;
            scanStream(g, gResources);
        }
    }

    auto fonts = resources.getKey("/Font");
    if (fonts.isDictionary()) {
        for (auto const& entry : fonts.getDictAsMap()) {
            auto font = entry.second;
            if (!font.isDictionary() || !font.getKey("/Subtype").isNameAndEquals("/Type3"))
                continue;
            auto charProcs = font.getKey("/CharProcs");
            if (!charProcs.isDictionary()) continue;
            auto fontResources = font.getKey("/Resources");
            if (!fontResources.isDictionary()) fontResources = resources;
            for (auto const& glyph : charProcs.getDictAsMap())
                scanStream(glyph.second, fontResources);
        }
    }
}

struct FontUsageIndex {
    std::map<QPDFObjGen, CidScanResult> byFont;
    std::map<std::string, CidScanResult> byDirect;
    bool complete = true;

    CidScanResult* slot(QPDFObjectHandle const& font) {
        if (!font.isDictionary()) return nullptr;
        return font.isIndirect() ? &byFont[font.getObjGen()] : &byDirect[objectKey(font)];
    }

    // Scans text bytes straight into the font's own CID/code sets so the
    // common path allocates no temporaries.
    void collectString(QPDFObjectHandle const& font, std::string_view bytes, bool& ok,
                       CidEncoding encoding) {
        CidScanResult* usage = slot(font);
        if (!usage) return;
        bool localOk = true;
        collectStringCids(bytes, usage->cids, nullptr, localOk, encoding);
        usage->complete = usage->complete && localOk;
        complete = complete && localOk;
        ok = localOk;
    }

    CidScanResult const* find(QPDFObjectHandle const& font) const {
        if (!font.isDictionary()) return nullptr;
        if (font.isIndirect()) {
            auto it = byFont.find(font.getObjGen());
            return it == byFont.end() ? nullptr : &it->second;
        }
        auto it = byDirect.find(objectKey(font));
        return it == byDirect.end() ? nullptr : &it->second;
    }

    static std::string objectKey(QPDFObjectHandle const& object) {
        if (!object.isInitialized()) return {};
        if (object.isIndirect()) {
            auto id = object.getObjGen();
            return std::to_string(id.getObj()) + ":" + std::to_string(id.getGen());
        }
        try {
            return object.unparse();
        } catch (...) {
            return {};
        }
    }

    static bool isCompositeFont(QPDFObjectHandle const& font) {
        return font.isDictionary() && font.getKey("/Subtype").isNameAndEquals("/Type0");
    }
};

struct FontUsageIndexes {
    FontUsageIndex cid;
    FontUsageIndex simple;
};

struct StreamVisitKey {
    QPDFObjGen fontGen;
    QPDFObjGen streamGen;
    bool fontIsDirect = false;
    std::string directFontKey;
    bool operator<(StreamVisitKey const& o) const {
        if (streamGen != o.streamGen) return streamGen < o.streamGen;
        if (fontIsDirect != o.fontIsDirect) return fontIsDirect < o.fontIsDirect;
        if (fontIsDirect) return directFontKey < o.directFontKey;
        return fontGen < o.fontGen;
    }
};

bool makeStreamVisitKey(QPDFObjectHandle const& font, QPDFObjectHandle const& stream,
                        StreamVisitKey& key) {
    if (stream.isIndirect()) {
        key.streamGen = stream.getObjGen();
    } else if (FontUsageIndex::objectKey(stream).empty()) {
        return false;
    }
    if (font.isIndirect()) {
        key.fontGen = font.getObjGen();
    } else {
        key.fontIsDirect = true;
        key.directFontKey = FontUsageIndex::objectKey(font);
    }
    return true;
}

void collectIndexedText(QPDFObjectHandle const& font, std::string_view text,
                        FontUsageIndex& cidIndex, FontUsageIndex& simpleIndex, bool& complete) {
    bool composite = FontUsageIndex::isCompositeFont(font);
    FontUsageIndex& index = composite ? cidIndex : simpleIndex;
    bool ok = true;
    index.collectString(font, text, ok, composite ? CidEncoding::TwoByte : CidEncoding::SingleByte);
    complete = complete && ok;
}

void scanResourceStreamsAll(QPDFObjectHandle const& resources, QPDFObjectHandle const& currentFont,
                            FontUsageIndex& cidIndex, FontUsageIndex& simpleIndex, int depth,
                            std::set<StreamVisitKey>& seenStreams, int& budget, bool& complete);

void scanContentStreamAll(std::string_view data, QPDFObjectHandle const& resources,
                          QPDFObjectHandle currentFont, FontUsageIndex& cidIndex,
                          FontUsageIndex& simpleIndex, int depth,
                          std::set<StreamVisitKey>& seenStreams, int& budget, bool& complete) {
    if (depth > 16 || budget-- <= 0) {
        complete = false;
        return;
    }
    ContentLexer lexer{data};
    std::vector<ContentOperand> operands;
    std::vector<QPDFObjectHandle> fontStack;
    operands.reserve(64);
    fontStack.reserve(16);
    QPDFObjectHandle fonts;
    QPDFObjectHandle extgstate;
    QPDFObjectHandle xobjects;
    if (resources.isDictionary()) {
        fonts = resources.getKey("/Font");
        extgstate = resources.getKey("/ExtGState");
        xobjects = resources.getKey("/XObject");
    }
    ContentToken token;
    while (lexer.next(token)) {
        if (!token.word) {
            operands.push_back(std::move(token.operand));
            if (operands.size() > 64) operands.erase(operands.begin(), operands.begin() + 32);
            continue;
        }
        std::string const& op = token.text;
        // Text selection follows the graphics-state stack.
        if (op == "q") {
            fontStack.push_back(currentFont);
        } else if (op == "Q") {
            if (!fontStack.empty()) {
                currentFont = fontStack.back();
                fontStack.pop_back();
            }
        } else if (op == "Tf" && operands.size() >= 2) {
            auto const& fontName = operands[operands.size() - 2];
            if (fontName.kind == ContentOperand::Kind::Name) {
                if (fonts.isDictionary()) {
                    auto font = fonts.getKey(fontName.text);
                    if (font.isDictionary()) currentFont = font;
                }
            }
        } else if (op == "gs" && !operands.empty() &&
                   operands.back().kind == ContentOperand::Kind::Name) {
            if (extgstate.isDictionary()) {
                auto gsDict = extgstate.getKey(operands.back().text);
                if (gsDict.isDictionary() && gsDict.hasKey("/Font")) {
                    auto fontEntry = gsDict.getKey("/Font");
                    if (fontEntry.isArray() && fontEntry.getArrayNItems() > 0) {
                        auto font = fontEntry.getArrayItem(0);
                        if (font.isDictionary()) currentFont = font;
                    } else {
                        complete = false;
                    }
                }
            }
        } else if (op == "Tj" && !operands.empty() &&
                   operands.back().kind == ContentOperand::Kind::String) {
            collectIndexedText(currentFont, operands.back().text, cidIndex, simpleIndex, complete);
        } else if (op == "TJ" && !operands.empty() &&
                   operands.back().kind == ContentOperand::Kind::Array) {
            for (auto const& text : operands.back().strings)
                collectIndexedText(currentFont, text, cidIndex, simpleIndex, complete);
        } else if ((op == "'" || op == "\"") && !operands.empty() &&
                   operands.back().kind == ContentOperand::Kind::String) {
            collectIndexedText(currentFont, operands.back().text, cidIndex, simpleIndex, complete);
        } else if (op == "Do" && !operands.empty() &&
                   operands.back().kind == ContentOperand::Kind::Name) {
            // Form XObjects inherit the caller's current font unless they set Tf.
            if (xobjects.isDictionary()) {
                auto form = xobjects.getKey(operands.back().text);
                if (form.isStream() && form.getDict().getKey("/Subtype").isNameAndEquals("/Form")) {
                    StreamVisitKey visitKey;
                    if (!makeStreamVisitKey(currentFont, form, visitKey)) {
                        complete = false;
                    } else if (seenStreams.insert(visitKey).second) {
                        auto formResources = form.getDict().getKey("/Resources");
                        if (!formResources.isDictionary()) formResources = resources;
                        try {
                            auto formData = form.getStreamData(qpdf_dl_generalized);
                            if (formData && formData->getSize()) {
                                std::string_view content(
                                    reinterpret_cast<char const*>(formData->getBuffer()),
                                    formData->getSize());
                                scanContentStreamAll(content, formResources, currentFont, cidIndex,
                                                     simpleIndex, depth + 1, seenStreams, budget,
                                                     complete);
                                scanResourceStreamsAll(formResources, currentFont, cidIndex,
                                                       simpleIndex, depth + 1, seenStreams, budget,
                                                       complete);
                            }
                        } catch (...) {
                            complete = false;
                        }
                        seenStreams.erase(visitKey);
                    }
                }
            }
        } else if (op == "BI") {
            lexer.skipInlineImage();
        }
        operands.clear();
    }
    lexer.skipSpace();
    if (lexer.malformed || lexer.pos < lexer.data.size()) complete = false;
}

void scanResourceStreamsAll(QPDFObjectHandle const& resources, QPDFObjectHandle const& currentFont,
                            FontUsageIndex& cidIndex, FontUsageIndex& simpleIndex, int depth,
                            std::set<StreamVisitKey>& seenStreams, int& budget, bool& complete) {
    if (depth > 16 || budget <= 0 || !resources.isDictionary()) {
        if (budget <= 0) complete = false;
        return;
    }
    auto scanStream = [&](QPDFObjectHandle stream, QPDFObjectHandle const& fallback) {
        if (!stream.isStream() || budget <= 0) {
            if (budget <= 0) complete = false;
            return;
        }
        StreamVisitKey visitKey;
        if (!makeStreamVisitKey(currentFont, stream, visitKey)) {
            complete = false;
            return;
        }
        if (!seenStreams.insert(visitKey).second) return;
        auto streamResources = stream.getDict().getKey("/Resources");
        if (!streamResources.isDictionary()) streamResources = fallback;
        try {
            auto data = stream.getStreamData(qpdf_dl_generalized);
            if (data && data->getSize()) {
                std::string_view content(reinterpret_cast<char const*>(data->getBuffer()),
                                         data->getSize());
                scanContentStreamAll(content, streamResources, currentFont, cidIndex, simpleIndex,
                                     depth + 1, seenStreams, budget, complete);
                scanResourceStreamsAll(streamResources, currentFont, cidIndex, simpleIndex,
                                       depth + 1, seenStreams, budget, complete);
            }
        } catch (...) {
            complete = false;
        }
        seenStreams.erase(visitKey);
    };

    auto patterns = resources.getKey("/Pattern");
    if (patterns.isDictionary())
        for (auto const& entry : patterns.getDictAsMap()) scanStream(entry.second, resources);

    auto extGStates = resources.getKey("/ExtGState");
    if (extGStates.isDictionary()) {
        for (auto const& entry : extGStates.getDictAsMap()) {
            auto gs = entry.second;
            if (!gs.isDictionary() || !gs.getKey("/SMask").isDictionary()) continue;
            auto g = gs.getKey("/SMask").getKey("/G");
            if (!g.isStream()) continue;
            auto gResources = g.getDict().getKey("/Resources");
            if (!gResources.isDictionary()) gResources = resources;
            scanStream(g, gResources);
        }
    }

    auto fonts = resources.getKey("/Font");
    if (fonts.isDictionary()) {
        for (auto const& entry : fonts.getDictAsMap()) {
            auto font = entry.second;
            if (!font.isDictionary() || !font.getKey("/Subtype").isNameAndEquals("/Type3"))
                continue;
            auto charProcs = font.getKey("/CharProcs");
            if (!charProcs.isDictionary()) continue;
            auto fontResources = font.getKey("/Resources");
            if (!fontResources.isDictionary()) fontResources = resources;
            for (auto const& glyph : charProcs.getDictAsMap())
                scanStream(glyph.second, fontResources);
        }
    }
}

FontUsageIndexes buildFontUsageIndexes(QPDF& qpdf) {
    FontUsageIndexes indexes;
    FontUsageIndex& cidIndex = indexes.cid;
    FontUsageIndex& simpleIndex = indexes.simple;
    bool complete = true;
    int budget = 2048;
    std::set<StreamVisitKey> seenStreams;
    try {
        for (auto& page : QPDFPageDocumentHelper{qpdf}.getAllPages()) {
            auto pageObj = page.getObjectHandle();
            auto resources = pageObj.getKey("/Resources");
            if (!resources.isDictionary()) resources = page.getAttribute("/Resources", false);
            auto contents = pageObj.getKey("/Contents");
            std::vector<QPDFObjectHandle> streams;
            if (contents.isArray())
                for (auto& item : contents.getArrayAsVector()) streams.push_back(item);
            else if (contents.isStream())
                streams.push_back(contents);
            constexpr size_t kMaxPageContent = 64u * 1024u * 1024u;
            if (streams.size() == 1 && streams[0].isStream()) {
                try {
                    auto data = streams[0].getStreamData(qpdf_dl_generalized);
                    if (data && data->getSize()) {
                        std::string_view content(reinterpret_cast<char const*>(data->getBuffer()),
                                                 data->getSize());
                        scanContentStreamAll(content, resources, QPDFObjectHandle(), cidIndex,
                                             simpleIndex, 0, seenStreams, budget, complete);
                    }
                } catch (...) {
                    complete = false;
                }
            } else {
                std::string pageContent;
                size_t bytes = 0;
                for (auto& stream : streams) {
                    if (!stream.isStream()) {
                        complete = false;
                        break;
                    }
                    try {
                        auto data = stream.getStreamData(qpdf_dl_generalized);
                        if (data && data->getSize()) {
                            size_t separator = pageContent.empty() ? 0 : 1;
                            if (bytes > kMaxPageContent || separator > kMaxPageContent - bytes ||
                                data->getSize() > kMaxPageContent - bytes - separator) {
                                complete = false;
                                break;
                            }
                            // Match PDFium's renderer join byte: a space after
                            // each stream, never '\n' (comment termination and
                            // 0x0A-vs-0x20 inside seam-split literal strings
                            // would mispredict rendered CIDs).
                            if (separator) pageContent.push_back(' ');
                            pageContent.append(reinterpret_cast<char const*>(data->getBuffer()),
                                               data->getSize());
                            bytes += data->getSize() + separator;
                        }
                    } catch (...) {
                        complete = false;
                        break;
                    }
                }
                if (!pageContent.empty())
                    scanContentStreamAll(pageContent, resources, QPDFObjectHandle(), cidIndex,
                                         simpleIndex, 0, seenStreams, budget, complete);
            }

            auto scanAppearance = [&](QPDFObjectHandle stream,
                                      QPDFObjectHandle const& fallbackResources) {
                if (!stream.isStream()) return;
                auto streamResources = stream.getDict().getKey("/Resources");
                if (!streamResources.isDictionary()) streamResources = fallbackResources;
                try {
                    auto data = stream.getStreamData(qpdf_dl_generalized);
                    if (!data || !data->getSize()) return;
                    std::string_view content(reinterpret_cast<char const*>(data->getBuffer()),
                                             data->getSize());
                    scanContentStreamAll(content, streamResources, QPDFObjectHandle(), cidIndex,
                                         simpleIndex, 0, seenStreams, budget, complete);
                    scanResourceStreamsAll(streamResources, QPDFObjectHandle(), cidIndex,
                                           simpleIndex, 0, seenStreams, budget, complete);
                } catch (...) {
                    complete = false;
                }
            };
            auto annots = pageObj.getKey("/Annots");
            if (annots.isArray()) {
                for (auto& annot : annots.getArrayAsVector()) {
                    if (!annot.isDictionary()) continue;
                    auto ap = annot.getKey("/AP");
                    if (!ap.isDictionary()) continue;
                    for (char const* key : {"/N", "/R", "/D"}) {
                        auto appearance = ap.getKey(key);
                        if (appearance.isStream()) {
                            scanAppearance(appearance, resources);
                        } else if (appearance.isDictionary()) {
                            for (auto const& entry : appearance.getDictAsMap())
                                scanAppearance(entry.second, resources);
                        }
                    }
                }
            }
            if (resources.isDictionary())
                scanResourceStreamsAll(resources, QPDFObjectHandle(), cidIndex, simpleIndex, 0,
                                       seenStreams, budget, complete);
        }
    } catch (...) {
        complete = false;
    }
    if (!complete) {
        cidIndex.complete = false;
        simpleIndex.complete = false;
    }
    return indexes;
}

CidScanResult usedCidsForFont(QPDF& qpdf, QPDFObjectHandle const& target,
                              CidEncoding encoding = CidEncoding::TwoByte,
                              FontUsageIndex const* index = nullptr) {
    if (index && index->complete) {
        if (auto const* found = index->find(target)) return *found;
        // Direct dictionaries can be rewritten after indexing; only indirect
        // fonts have a stable key that proves the font was not reached.
        if (target.isIndirect()) return {};
    }
    CidScanResult result;
    int budget = 2048;
    std::set<ScanKey> seenStreams;
    try {
        for (auto& page : QPDFPageDocumentHelper{qpdf}.getAllPages()) {
            auto pageObj = page.getObjectHandle();
            auto resources = pageObj.getKey("/Resources");
            if (!resources.isDictionary()) resources = page.getAttribute("/Resources", false);
            auto contents = pageObj.getKey("/Contents");
            std::vector<QPDFObjectHandle> streams;
            if (contents.isArray()) {
                for (auto& item : contents.getArrayAsVector()) streams.push_back(item);
            } else if (contents.isStream()) {
                streams.push_back(contents);
            }
            auto scanStreamData = [&](QPDFObjectHandle stream,
                                      QPDFObjectHandle const& fallbackResources) {
                if (!stream.isStream()) return;
                ScanKey key;
                bool release = false;
                if (!enterScan(seenStreams, stream, false, fallbackResources, key, release)) return;
                auto streamResources = stream.getDict().getKey("/Resources");
                if (!streamResources.isDictionary()) streamResources = fallbackResources;
                try {
                    auto data = stream.getStreamData(qpdf_dl_generalized);
                    if (!data || !data->getSize()) return;
                    std::string_view content(reinterpret_cast<char const*>(data->getBuffer()),
                                             data->getSize());
                    scanContentStream(content, streamResources, target, result.cids, result.codes,
                                      0, seenStreams, budget, result.complete, encoding);
                    scanResourceStreams(streamResources, target, result.cids, result.codes, 0,
                                        seenStreams, budget, result.complete, encoding);
                } catch (...) {
                    result.complete = false;
                }
                if (release) seenStreams.erase(key);
            };
            constexpr size_t kMaxPageContent = 64u * 1024u * 1024u;
            if (streams.size() == 1 && streams[0].isStream()) {
                try {
                    auto data = streams[0].getStreamData(qpdf_dl_generalized);
                    if (data && data->getSize()) {
                        std::string_view content(reinterpret_cast<char const*>(data->getBuffer()),
                                                 data->getSize());
                        scanContentStream(content, resources, target, result.cids, result.codes, 0,
                                          seenStreams, budget, result.complete, encoding);
                    }
                } catch (...) {
                    result.complete = false;
                }
            } else {
                std::string pageContent;
                size_t pageContentBytes = 0;
                bool contentsComplete = true;
                for (auto& stream : streams) {
                    if (!stream.isStream()) {
                        contentsComplete = false;
                        break;
                    }
                    try {
                        auto data = stream.getStreamData(qpdf_dl_generalized);
                        if (data && data->getSize()) {
                            size_t separator = pageContent.empty() ? 0 : 1;
                            if (pageContentBytes > kMaxPageContent ||
                                separator > kMaxPageContent - pageContentBytes ||
                                data->getSize() > kMaxPageContent - pageContentBytes - separator) {
                                // Joining is only an optimization for scanners that need
                                // tokens to span stream boundaries. Past the cap, stop
                                // accumulating and let the /W fallback handle the font.
                                contentsComplete = false;
                                break;
                            }
                            // Match PDFium's renderer join byte: a space after
                            // each stream, never '\n' (comment termination and
                            // 0x0A-vs-0x20 inside seam-split literal strings
                            // would mispredict rendered CIDs).
                            if (separator) pageContent.push_back(' ');
                            pageContent.append(reinterpret_cast<char const*>(data->getBuffer()),
                                               data->getSize());
                            pageContentBytes += data->getSize() + separator;
                        }
                    } catch (...) {
                        contentsComplete = false;
                        break;
                    }
                }
                if (!contentsComplete) result.complete = false;
                if (!pageContent.empty()) {
                    scanContentStream(pageContent, resources, target, result.cids, result.codes, 0,
                                      seenStreams, budget, result.complete, encoding);
                }
            }

            // Annotation appearance streams can draw glyphs that no page content
            // stream references.
            auto annots = pageObj.getKey("/Annots");
            if (annots.isArray()) {
                for (auto& annot : annots.getArrayAsVector()) {
                    if (!annot.isDictionary()) continue;
                    auto ap = annot.getKey("/AP");
                    if (!ap.isDictionary()) continue;
                    for (char const* key : {"/N", "/R", "/D"}) {
                        auto appearance = ap.getKey(key);
                        if (appearance.isStream()) {
                            scanStreamData(appearance, resources);
                        } else if (appearance.isDictionary()) {
                            for (auto const& entry : appearance.getDictAsMap())
                                scanStreamData(entry.second, resources);
                        }
                    }
                }
            }

            if (resources.isDictionary())
                scanResourceStreams(resources, target, result.cids, result.codes, 0, seenStreams,
                                    budget, result.complete, encoding);
        }
    } catch (...) {
        result.complete = false;
        return result;
    }
    return result;
}

bool coversWidthCids(QPDFObjectHandle const& font, std::map<uint32_t, uint32_t> const& unicodeByCid,
                     std::set<uint32_t> const& usedCids, bool scanComplete) {
    // A scan that exhausted its budget cannot prove that every drawn CID is
    // mapped; leave the font unchanged rather than falling back to /W.
    if (!scanComplete) return false;
    // Prefer the CIDs the content actually draws with. /W remains the fallback
    // when the content scan finds nothing, because a partial map that turns an
    // unseen CID into .notdef is worse than refusing the font.
    if (!usedCids.empty()) {
        for (uint32_t cid : usedCids)
            if (cid && !unicodeByCid.contains(cid)) return false;
        return true;
    }
    for (uint32_t cid : widthCids(font))
        if (cid && !unicodeByCid.contains(cid)) return false;
    return true;
}

bool cidGlyphOrderMatches(FT_Face face, std::map<uint32_t, uint32_t> const& unicodeByCid) {
    if (unicodeByCid.empty() || FT_Select_Charmap(face, FT_ENCODING_UNICODE)) return false;
    for (auto const& [cid, scalar] : unicodeByCid) {
        if (!scalar || FT_Get_Char_Index(face, scalar) != cid) return false;
    }
    return true;
}

bool mapCidsToGlyphs(FT_Face face, std::map<uint32_t, uint32_t> const& unicodeByCid,
                     std::set<uint32_t> const& usedCids, std::map<uint32_t, FT_UInt>& cidGlyph) {
    cidGlyph.clear();
    if (unicodeByCid.empty() || FT_Select_Charmap(face, FT_ENCODING_UNICODE)) return false;
    for (auto const& [cid, scalar] : unicodeByCid) {
        FT_UInt gid = scalar ? FT_Get_Char_Index(face, scalar) : 0;
        if (!gid) {
            if (!usedCids.empty() && !usedCids.contains(cid)) {
                // Undrawn CIDs without a donor glyph do not block remapping
                // and must not inflate CIDToGIDMap past the drawn CIDs.
                continue;
            }
            cidGlyph.clear();
            return false;
        }
        cidGlyph[cid] = gid;
    }
    return !cidGlyph.empty();
}

bool sharedCidDescendant(std::vector<QPDFObjectHandle> const& fonts,
                         QPDFObjectHandle const& target) {
    if (!target.isIndirect()) return false;
    QPDFObjGen targetObj = target.getObjGen();
    std::set<QPDFObjGen> seen;
    int parents = 0;
    for (auto const& font : fonts) {
        if (font.isIndirect() && !seen.insert(font.getObjGen()).second) continue;
        auto descendants = font.getKey("/DescendantFonts");
        if (!descendants.isArray() || descendants.getArrayNItems() == 0) continue;
        auto candidate = descendants.getArrayItem(0);
        if (candidate.isIndirect() && candidate.getObjGen() == targetObj && ++parents > 1) {
            return true;
        }
    }
    return false;
}

// Subset a CID TrueType program while keeping the glyph ids that /CIDToGIDMap
// names. Prefer the CIDs the content actually draws; fall back to every CID the
// ToUnicode CMap describes when the scan found no text.
std::string subsetCidProgram(FontProgram const& program, std::set<uint32_t> const& usedCids,
                             std::map<uint32_t, FT_UInt> const& cidGlyph,
                             std::map<uint32_t, FT_UInt>& remappedGlyph,
                             std::set<FT_UInt>& targetGlyphs) {
    remappedGlyph.clear();
    targetGlyphs.clear();
    if ((program.kind != ProgramKind::TrueType &&
         (program.kind != ProgramKind::OpenType || FT_IS_CID_KEYED(program.face))) ||
        program.noSubsetting)
        return {};
    for (uint32_t cid : usedCids) {
        if (cid && !cidGlyph.contains(cid)) return {};
    }
    for (auto const& [cid, gid] : cidGlyph) {
        if (usedCids.empty() || usedCids.contains(cid)) remappedGlyph[cid] = gid;
    }
    if (remappedGlyph.empty()) remappedGlyph = cidGlyph;
    targetGlyphs.insert(0);
    for (auto const& [cid, gid] : remappedGlyph) {
        (void)cid;
        targetGlyphs.insert(gid);
    }
    return subsetProgram(program, targetGlyphs);
}

void writeCidWidths(QPDFObjectHandle& target, FT_Face face,
                    std::map<uint32_t, FT_UInt> const& cidGlyph) {
    if (!face || face->units_per_EM == 0 || cidGlyph.empty()) return;
    QPDFObjectHandle widths = QPDFObjectHandle::newArray();
    for (auto const& [cid, gid] : cidGlyph) {
        FT_Fixed advance = 0;
        if (FT_Get_Advance(face, gid, FT_LOAD_NO_SCALE, &advance)) continue;
        long scaled = std::lround(static_cast<double>(advance) * 1000.0 / face->units_per_EM);
        if (scaled < 0) continue;
        widths.appendItem(QPDFObjectHandle::newInteger(cid));
        QPDFObjectHandle one = QPDFObjectHandle::newArray();
        one.appendItem(QPDFObjectHandle::newInteger(scaled));
        widths.appendItem(one);
    }
    if (widths.getArrayNItems() > 0) target.replaceKey("/W", widths);
}

void pinTrueTypeMapping(QPDF& qpdf, QPDFObjectHandle font, FT_Face face, bool symbolic) {
    if (symbolic) {
        font.removeKey("/Encoding");
        auto unicodeOf = unicodeByGlyph(face, symbolic);
        std::map<uint32_t, FT_ULong> codes;
        SimpleEncoding none;
        for (int code = 0; code < 256; ++code) {
            FT_UInt gid = glyphForCode(face, code, true, none);
            if (gid) {
                if (auto it = unicodeOf.find(gid); it != unicodeOf.end()) codes[code] = it->second;
            }
        }
        setToUnicode(qpdf, font, codes, false);
        return;
    }
    auto enc = parseEncoding(font);
    auto unicodeOf = unicodeByGlyph(face, symbolic);
    std::map<uint32_t, FT_ULong> codes;
    auto differences = QPDFObjectHandle::newArray();
    int lastCode = -2;
    for (int code = 0; code < 256; ++code) {
        FT_UInt gid = glyphForCode(face, code, symbolic, enc);
        bool differs = enc.differences.contains(code);
        FT_ULong u = differs ? 0 : baseEncodingUnicode(enc.base, code);
        if (auto it = unicodeOf.find(gid); !u && gid && it != unicodeOf.end()) u = it->second;
        if ((code >= 0x20 || differs) &&
            (differs || (u != 0 && u != baseEncodingUnicode(BaseEncoding::WinAnsi, code)))) {
            char name[64] = "";
            auto uniName = [&] {
                if (u) std::snprintf(name, sizeof name, u > 0xFFFF ? "u%lX" : "uni%04lX", u);
            };
            if (const char* agl = adobeGlyphNameForUnicode(static_cast<uint32_t>(u))) {
                std::snprintf(name, sizeof name, "%s", agl);
            } else if (differs) {
                // No AGL name: keep the original, then the post name, then uniXXXX.
                std::string const& original = enc.differences.at(code);
                bool postName = !unicodeForGlyphName(original) && gid && FT_HAS_GLYPH_NAMES(face) &&
                                !FT_Get_Glyph_Name(face, gid, name, sizeof name) && name[0] &&
                                std::strcmp(name, ".notdef") != 0;
                if (!postName) {
                    name[0] = '\0';
                    if (!unicodeForGlyphName(original)) uniName();
                    if (!name[0]) std::snprintf(name, sizeof name, "%s", original.c_str());
                }
            } else {
                uniName();
            }
            if (name[0]) {
                if (code != lastCode + 1) {
                    differences.appendItem(QPDFObjectHandle::newInteger(code));
                }
                differences.appendItem(QPDFObjectHandle::newName(std::string("/") + name));
                lastCode = code;
            }
        }
        if (gid && u) codes[code] = u;
    }
    if (differences.getArrayAsVector().empty()) {
        font.replaceKey("/Encoding", QPDFObjectHandle::newName("/WinAnsiEncoding"));
    } else {
        auto encoding = QPDFObjectHandle::newDictionary();
        encoding.replaceKey("/Type", QPDFObjectHandle::newName("/Encoding"));
        encoding.replaceKey("/BaseEncoding", QPDFObjectHandle::newName("/WinAnsiEncoding"));
        encoding.replaceKey("/Differences", differences);
        font.replaceKey("/Encoding", qpdf.makeIndirectObject(encoding));
    }
    setToUnicode(qpdf, font, codes, false);
}

// A font without /Encoding is selected through its built-in cmap (PDF 32000-1
// 9.6.6.4). Keep that mapping and add a ToUnicode map for text extraction.
void pinBuiltInTrueTypeMapping(QPDF& qpdf, QPDFObjectHandle font, FT_Face face) {
    font.removeKey("/Encoding");
    auto unicodeOf = unicodeByGlyph(face, true);
    SimpleEncoding builtIn;
    std::map<uint32_t, FT_ULong> codes;
    for (int code = 0; code < 256; ++code) {
        FT_UInt gid = glyphForCode(face, code, true, builtIn);
        if (!gid) continue;
        if (auto it = unicodeOf.find(gid); it != unicodeOf.end()) {
            codes[code] = it->second;
        } else if (FT_HAS_GLYPH_NAMES(face)) {
            char name[256] = "";
            if (FT_Get_Glyph_Name(face, gid, name, sizeof(name)) == 0 && name[0]) {
                if (uint32_t unicode = unicodeForGlyphName(name)) codes[code] = unicode;
            }
        }
    }
    setToUnicode(qpdf, font, codes, false);
}

// Synthesize an accurate /CIDSet bitset for a CIDFont descriptor. CID 0 is
// always described because it is the .notdef glyph.
void updateCidSet(QPDF& qpdf, QPDFObjectHandle descriptor, std::set<uint32_t> const& activeCids) {
    if (!descriptor.isDictionary()) return;
    uint32_t maxCid = 0;
    for (auto it = activeCids.rbegin(); it != activeCids.rend(); ++it) {
        if (*it > kMaxCid) continue;
        maxCid = *it;
        break;
    }
    std::string bits((maxCid / 8) + 1, '\0');
    bits[0] |= static_cast<char>(0x80U);
    for (uint32_t c : activeCids) {
        if (c > kMaxCid) break;
        bits[c / 8] |= static_cast<char>(0x80U >> (c & 7));
    }
    descriptor.replaceKey("/CIDSet", QPDFObjectHandle::newStream(&qpdf, bits));
}

// CIDs whose glyph index survived a GID-retaining subset. CIDToGIDMap may
// alias several CIDs to one retained glyph, so mapping the retained GIDs back
// through the installed map is required; the drawn CID set alone is too small.
std::set<uint32_t> cidsForRetainedGlyphs(QPDFObjectHandle const& target,
                                         std::string const& mapBytes,
                                         std::set<FT_UInt> const& glyphs) {
    std::set<uint32_t> cids{0};
    auto map = target.getKey("/CIDToGIDMap");
    if (map.isStream() && !mapBytes.empty()) {
        const auto* bytes = reinterpret_cast<const uint8_t*>(mapBytes.data());
        const size_t entries = mapBytes.size() / 2;
        for (size_t c = 0; c < entries && c <= kMaxCid; ++c) {
            const uint32_t gid = (static_cast<uint32_t>(bytes[2 * c]) << 8) | bytes[2 * c + 1];
            if (glyphs.contains(static_cast<FT_UInt>(gid))) cids.insert(static_cast<uint32_t>(c));
        }
        return cids;
    }
    if (map.isNull() || map.isNameAndEquals("/Identity")) {
        for (FT_UInt gid : glyphs)
            if (gid <= kMaxCid) cids.insert(static_cast<uint32_t>(gid));
    }
    return cids;
}

// CIDs that exist in the embedded CID font program. PDF/A-2 6.2.11.4 test 4
// requires the CIDSet to describe every one, including CIDs mapped to GID 0;
// describing only the CIDs drawn by content leaves the bitmap too short.
std::set<uint32_t> cidsPresentInProgram(QPDFObjectHandle const& target, FT_Face face) {
    std::set<uint32_t> cids;
    auto map = target.getKey("/CIDToGIDMap");
    if (map.isStream()) {
        try {
            std::shared_ptr<Buffer> data = map.getStreamData(qpdf_dl_generalized);
            if (data) {
                const size_t entries = data->getSize() / 2;
                auto const* bytes = reinterpret_cast<uint8_t const*>(data->getBuffer());
                for (size_t i = 0; i < entries && i <= kMaxCid; ++i) {
                    uint32_t gid = (uint32_t(bytes[2 * i]) << 8) | bytes[2 * i + 1];
                    if (!face || gid < static_cast<uint32_t>(face->num_glyphs))
                        cids.insert(static_cast<uint32_t>(i));
                }
            }
        } catch (...) {
            cids.clear();
        }
        return cids;
    }
    if (face && FT_IS_CID_KEYED(face)) {
        for (FT_UInt gid = 0; gid < static_cast<FT_UInt>(face->num_glyphs); ++gid) {
            FT_UInt cid = 0;
            if (FT_Get_CID_From_Glyph_Index(face, gid, &cid) == 0 && cid <= kMaxCid)
                cids.insert(static_cast<uint32_t>(cid));
        }
        return cids;
    }
    if (face && face->num_glyphs > 0) {
        const long max_gid = std::min<long>(face->num_glyphs - 1, kMaxCid);
        for (long gid = 0; gid <= max_gid; ++gid) cids.insert(static_cast<uint32_t>(gid));
    }
    return cids;
}

bool hasSubsetTag(std::string const& name) {
    if (name.size() <= 7 || name[6] != '+') return false;
    return std::all_of(name.begin(), name.begin() + 6,
                       [](unsigned char c) { return c >= 'A' && c <= 'Z'; });
}

std::string makeSubsetTag(std::string const& name, std::set<FT_UInt> const& glyphs) {
    size_t hash = std::hash<std::string>{}(name);
    for (FT_UInt g : glyphs) hash = hash * 31 + g;
    std::string tag;
    for (int i = 0; i < 6; ++i, hash /= 26) tag += char('A' + hash % 26);
    return tag;
}

bool subsetKeepsAdvances(FT_Library lib, std::string const& subsetBytes, FT_Face original,
                         std::set<FT_UInt> const& glyphs) {
    FT_Face face = nullptr;
    if (subsetBytes.empty() ||
        FT_New_Memory_Face(lib, reinterpret_cast<const FT_Byte*>(subsetBytes.data()),
                           FT_Long(subsetBytes.size()), 0, &face))
        return false;
    bool same = face->num_glyphs > 0;
    for (FT_UInt gid : glyphs) {
        if (!same) break;
        FT_Fixed before = 0, after = 0;
        if (FT_Get_Advance(original, gid, FT_LOAD_NO_SCALE, &before) ||
            FT_Get_Advance(face, gid, FT_LOAD_NO_SCALE, &after) || before != after)
            same = false;
    }
    FT_Done_Face(face);
    return same;
}

bool subsetKeepsSimpleGlyphs(FT_Library lib, std::string const& subsetBytes, FT_Face original,
                             bool symbolic, SimpleEncoding const& enc,
                             std::set<uint32_t> const& codes, bool retainGids) {
    FT_Face face = nullptr;
    if (subsetBytes.empty() ||
        FT_New_Memory_Face(lib, reinterpret_cast<const FT_Byte*>(subsetBytes.data()),
                           FT_Long(subsetBytes.size()), 0, &face))
        return false;
    bool same = true;
    for (uint32_t code : codes) {
        if (!same || code >= 256) continue;
        FT_UInt before = glyphForCode(original, static_cast<int>(code), symbolic, enc);
        FT_UInt after = glyphForCode(face, static_cast<int>(code), symbolic, enc);
        if (retainGids) {
            same = before == after;
        } else if (before == 0 || after == 0) {
            same = before == after;
        } else {
            // Without RETAIN_GIDS the outline indices are renumbered. The PDF
            // encoding reaches glyphs by name (or Unicode cmap), so compare the
            // resolved name rather than the index.
            char beforeName[256] = "";
            char afterName[256] = "";
            if (FT_HAS_GLYPH_NAMES(original) && FT_HAS_GLYPH_NAMES(face) &&
                FT_Get_Glyph_Name(original, before, beforeName, sizeof(beforeName)) == 0 &&
                FT_Get_Glyph_Name(face, after, afterName, sizeof(afterName)) == 0) {
                same = std::strcmp(beforeName, afterName) == 0;
            } else {
                same = false;
            }
        }
        if (!same) continue;
        FT_Fixed beforeAdvance = 0;
        FT_Fixed afterAdvance = 0;
        if (before && after &&
            (FT_Get_Advance(original, before, FT_LOAD_NO_SCALE, &beforeAdvance) ||
             FT_Get_Advance(face, after, FT_LOAD_NO_SCALE, &afterAdvance) ||
             beforeAdvance != afterAdvance)) {
            same = false;
        }
    }
    FT_Done_Face(face);
    return same;
}

// Subset an already-embedded Identity-H or Identity-V Type0/CIDFont TrueType/OpenType
// program to the CIDs drawn in the document. Returns true if the font stream was rewritten.
bool subsetEmbeddedCidFont(QPDF& qpdf, FT_Library lib, QPDFObjectHandle& font,
                           QPDFObjectHandle& target, QPDFObjectHandle& descriptor,
                           FontProgram const& program, std::string const& baseName) {
    if (!font.getKey("/Encoding").isNameAndEquals("/Identity-H") &&
        !font.getKey("/Encoding").isNameAndEquals("/Identity-V"))
        return false;
    if (FT_IS_CID_KEYED(program.face)) return false;

    // Scan all content streams referencing this Type0 font; fail closed if incomplete.
    auto scan = usedCidsForFont(qpdf, font, CidEncoding::TwoByte);
    if (!scan.complete || scan.cids.empty()) return false;

    // Resolve each used CID through /CIDToGIDMap (/Identity or explicit 2-byte stream).
    auto cidMap = target.getKey("/CIDToGIDMap");
    bool identity = cidMap.isNull() || cidMap.isNameAndEquals("/Identity");
    std::shared_ptr<Buffer> mapBytes;
    if (!identity) {
        if (!cidMap.isStream()) return false;
        try {
            mapBytes = cidMap.getStreamData(qpdf_dl_generalized);
        } catch (...) {
            return false;
        }
        if (!mapBytes) return false;
    }

    std::set<FT_UInt> targetGlyphs{0};
    for (uint32_t c : scan.cids) {
        uint32_t gid = c;
        if (!identity) {
            if (mapBytes->getSize() < 2 * (size_t(c) + 1)) return false;
            auto const* bytes = mapBytes->getBuffer();
            gid = (uint32_t(bytes[2 * c]) << 8) | bytes[2 * c + 1];
        }
        if (gid >= static_cast<uint32_t>(program.face->num_glyphs)) return false;
        targetGlyphs.insert(gid);
    }
    if (targetGlyphs.size() >= static_cast<size_t>(program.face->num_glyphs)) return false;

    // Build and verify the GID-preserving subset before replacing the stream.
    std::string subset = subsetProgram(program, targetGlyphs);
    if (subset.empty() || subset.size() + 64 >= program.bytes.size()) return false;
    if (!subsetKeepsAdvances(lib, subset, program.face, targetGlyphs)) return false;

    std::string tag = makeSubsetTag(baseName, targetGlyphs);
    auto tagged = QPDFObjectHandle::newName("/" + tag + "+" + baseName);
    font.replaceKey("/BaseFont", tagged);
    target.replaceKey("/BaseFont", tagged);
    descriptor.replaceKey("/FontName", tagged);

    for (char const* key : {"/FontFile", "/FontFile2", "/FontFile3"}) descriptor.removeKey(key);
    descriptor.replaceKey(program.kind == ProgramKind::TrueType ? "/FontFile2" : "/FontFile3",
                          makeProgramStream(qpdf, program, program.kind, true, subset));
    if (descriptor.hasKey("/CIDSet")) {
        std::string map_view;
        if (!identity && mapBytes) {
            size_t map_size =
                std::min<size_t>(mapBytes->getSize(), 2 * (static_cast<size_t>(kMaxCid) + 1));
            map_view.assign(reinterpret_cast<const char*>(mapBytes->getBuffer()), map_size);
        }
        auto retainedCids = cidsForRetainedGlyphs(target, map_view, targetGlyphs);
        if (!retainedCids.empty()) updateCidSet(qpdf, descriptor, retainedCids);
    }
    return true;
}

// Subset an already-embedded simple (8-bit) TrueType/OpenType font program to the
// character codes drawn in the document. Returns true if the font stream was rewritten.
bool subsetEmbeddedSimpleFont(QPDF& qpdf, FT_Library lib, QPDFObjectHandle& font,
                              QPDFObjectHandle& target, QPDFObjectHandle& descriptor,
                              FontProgram const& program, std::string const& baseName) {
    // Scan all content streams referencing this simple font; fail closed if incomplete.
    auto scan = usedCidsForFont(qpdf, font, CidEncoding::SingleByte);
    if (!scan.complete || scan.cids.empty()) return false;

    // An unknown named /Encoding cannot be resolved to glyph names. Subsetting
    // from the wrong code map would drop the glyphs the renderer actually uses.
    if (!hasKnownSimpleEncoding(target)) return false;

    auto flags = descriptor.getKey("/Flags");
    bool symbolic = flags.isInteger() ? (flags.getIntValue() & 4) != 0
                                      : baseName == "Symbol" || baseName == "ZapfDingbats";
    auto enc = parseEncoding(target);

    // Collect every candidate glyph index that any PDF viewer encoding path may select.
    std::set<FT_UInt> targetGlyphs{0};
    for (uint32_t code : scan.cids) {
        if (code >= 256) continue;
        targetGlyphs.insert(glyphForCode(program.face, static_cast<int>(code), false, enc));
        targetGlyphs.insert(glyphForCode(program.face, static_cast<int>(code), true, enc));
        if (code < static_cast<uint32_t>(program.face->num_glyphs))
            targetGlyphs.insert(static_cast<FT_UInt>(code));
        if (!FT_Select_Charmap(program.face, FT_ENCODING_UNICODE)) {
            for (auto base :
                 {BaseEncoding::Standard, BaseEncoding::WinAnsi, BaseEncoding::MacRoman})
                targetGlyphs.insert(
                    FT_Get_Char_Index(program.face, baseEncodingUnicode(base, int(code))));
        }
    }
    if (targetGlyphs.size() >= static_cast<size_t>(program.face->num_glyphs)) return false;

    // Build and verify the subset program before installing it into the descriptor.
    // Symbolic fonts keep their glyph indices because PDFium resolves their
    // built-in encodings through the program's cmap/GID table.
    bool retainGids = symbolic;
    std::string subset = subsetProgram(program, targetGlyphs, retainGids);
    if (subset.empty() || subset.size() + 64 >= program.bytes.size()) return false;
    if (!subsetKeepsSimpleGlyphs(lib, subset, program.face, symbolic, enc, scan.cids, retainGids))
        return false;

    std::string tag = makeSubsetTag(baseName, targetGlyphs);
    auto tagged = QPDFObjectHandle::newName("/" + tag + "+" + baseName);
    target.replaceKey("/BaseFont", tagged);
    descriptor.replaceKey("/FontName", tagged);

    for (char const* key : {"/FontFile", "/FontFile2", "/FontFile3"}) descriptor.removeKey(key);
    descriptor.replaceKey(program.kind == ProgramKind::TrueType ? "/FontFile2" : "/FontFile3",
                          makeProgramStream(qpdf, program, program.kind, false, subset));
    std::string charsetStr;
    char glyphName[256];
    for (FT_UInt gid : targetGlyphs) {
        if (gid == 0) continue;
        if (FT_HAS_GLYPH_NAMES(program.face) &&
            FT_Get_Glyph_Name(program.face, gid, glyphName, sizeof(glyphName)) == 0 &&
            std::strcmp(glyphName, ".notdef") != 0) {
            charsetStr += "/";
            charsetStr += glyphName;
        }
    }
    if (!charsetStr.empty() && program.kind != ProgramKind::TrueType) {
        descriptor.replaceKey("/CharSet", QPDFObjectHandle::newString(charsetStr));
    }
    return true;
}

// Inspect a single font resource and subset its embedded SFNT stream when safe.
bool subsetEmbeddedFontResource(QPDF& qpdf, FT_Library lib, QPDFObjectHandle& font,
                                std::map<QPDFObjGen, int> const& descriptorUseCount,
                                std::map<QPDFObjGen, int> const& streamUseCount,
                                bool subsetTagged = false) {
    auto descendants = font.getKey("/DescendantFonts");
    bool cid = descendants.isArray() && descendants.getArrayNItems() > 0 &&
               descendants.getArrayItem(0).isDictionary();
    auto target = cid ? descendants.getArrayItem(0) : font;
    auto descriptor = target.getKey("/FontDescriptor");
    if (!descriptor.isDictionary()) return false;

    // Skip fonts that are already subset-tagged (unless subsetTagged is enabled)
    // or share a descriptor/stream with another font.
    auto baseFont = target.getKey("/BaseFont");
    if (!baseFont.isName()) baseFont = font.getKey("/BaseFont");
    auto fontBaseFont = font.getKey("/BaseFont");
    std::string baseName =
        baseFont.isName() ? stripPdfNamePrefix(baseFont.getName()) : std::string();
    std::string parentName =
        fontBaseFont.isName() ? stripPdfNamePrefix(fontBaseFont.getName()) : std::string();
    if (!subsetTagged) {
        if (hasSubsetTag(baseName) || hasSubsetTag(parentName)) return false;
    } else {
        if (hasSubsetTag(baseName)) baseName = baseName.substr(7);
        if (hasSubsetTag(parentName)) parentName = parentName.substr(7);
    }
    if (descriptor.isIndirect()) {
        auto it = descriptorUseCount.find(descriptor.getObjGen());
        if (it != descriptorUseCount.end() && it->second > 1) return false;
    }

    auto stream = descriptor.getKey("/FontFile2");
    if (!stream.isStream()) {
        auto ff3 = descriptor.getKey("/FontFile3");
        if (ff3.isStream() && ff3.getDict().getKey("/Subtype").isNameAndEquals("/OpenType"))
            stream = ff3;
    }
    if (!stream.isStream()) return false;
    if (stream.isIndirect()) {
        auto it = streamUseCount.find(stream.getObjGen());
        if (it != streamUseCount.end() && it->second > 1) return false;
    }

    // Decompress and parse the embedded SFNT program with FreeType.
    std::shared_ptr<Buffer> data;
    try {
        data = stream.getStreamData(qpdf_dl_generalized);
    } catch (...) {
        return false;
    }
    if (!data || data->getSize() < 64) return false;

    FontProgram program;
    struct FaceGuard {
        FT_Face& face;
        ~FaceGuard() {
            if (face) FT_Done_Face(face);
        }
    } guard{program.face};
    bool loaded = loadProgram(lib, {data->getBuffer(), data->getSize()}, program);
    program.usable = loaded;
    if (!loaded || !program.usable || program.noSubsetting) return false;
    if ((program.kind != ProgramKind::TrueType && program.kind != ProgramKind::OpenType) ||
        program.face->num_glyphs <= 1)
        return false;

    return cid ? subsetEmbeddedCidFont(qpdf, lib, font, target, descriptor, program, baseName)
               : subsetEmbeddedSimpleFont(qpdf, lib, font, target, descriptor, program, baseName);
}

// Subset every embedded TrueType/OpenType program that the document references.
// When subsetTagged is false, fonts that already carry a subset tag are skipped.
// Returns the number of fonts rewritten.
int subsetEmbeddedFonts(QPDF& qpdf, bool subsetTagged) {
    auto hasSignatureValue = [](QPDFObjectHandle const& field) {
        if (!field.isDictionary()) return false;
        auto value = field.getKey("/V");
        return field.hasKey("/ByteRange") || (value.isDictionary() && value.hasKey("/ByteRange"));
    };

    // Collect top-level font dictionaries across all objects and resource dictionaries.
    std::vector<QPDFObjectHandle> fonts;
    auto collectFromResources = [&](QPDFObjectHandle const& res) {
        auto fontDict = res.isDictionary() ? res.getKey("/Font") : QPDFObjectHandle();
        if (!fontDict.isDictionary()) return;
        for (auto const& [name, font] : fontDict.getDictAsMap())
            if (font.isDictionary()) fonts.push_back(font);
    };
    for (auto& object : qpdf.getAllObjects()) {
        auto dict = object.isStream() ? object.getDict() : object;
        if (!dict.isDictionary()) continue;
        if (hasSignatureValue(dict)) return 0;
        auto type = dict.getKey("/Type");
        auto subtypeName = dict.getKey("/Subtype");
        bool cidDescendant = subtypeName.isName() && (subtypeName.getName() == "/CIDFontType0" ||
                                                      subtypeName.getName() == "/CIDFontType2");
        if (type.isName() && type.getName() == "/Font" && !cidDescendant) fonts.push_back(dict);
        collectFromResources(dict.getKey("/Resources"));
    }

    // Refuse to modify signed documents discovered via the AcroForm field tree.
    auto acroForm = qpdf.getRoot().getKey("/AcroForm");
    std::vector<QPDFObjectHandle> pendingFields{acroForm};
    std::set<QPDFObjGen> visitedFields;
    while (!pendingFields.empty()) {
        QPDFObjectHandle field = pendingFields.back();
        pendingFields.pop_back();
        if (!field.isDictionary()) continue;
        if (field.isIndirect() && !visitedFields.insert(field.getObjGen()).second) continue;
        if (hasSignatureValue(field)) return 0;
        for (char const* key : {"/Fields", "/Kids"}) {
            QPDFObjectHandle children = field.getKey(key);
            if (!children.isArray()) continue;
            for (auto& child : children.getArrayAsVector()) pendingFields.push_back(child);
        }
    }
    // Fonts reachable from /AcroForm /DR may be used for interactive text entry
    // in form fields that never reference them from a page /Resources. They are
    // never subset candidates: collect them separately so their descriptors and
    // programs can be marked as shared (see below) and excluded from uniqueFonts.
    std::vector<QPDFObjectHandle> formFonts;
    std::set<QPDFObjGen> visitedFormResources;
    std::set<QPDFObjGen> visitedFormXObjects;
    std::vector<std::pair<QPDFObjectHandle, int>> pendingFormResources{
        {acroForm.isDictionary() ? acroForm.getKey("/DR") : QPDFObjectHandle(), 0}};
    // Cap depth and visits as a backstop; refuse to subset if the walk is cut short.
    size_t formResourceVisits = 0;
    while (!pendingFormResources.empty()) {
        auto [res, depth] = pendingFormResources.back();
        pendingFormResources.pop_back();
        if (!res.isDictionary()) continue;
        if (depth > 32 || ++formResourceVisits > 4096) return 0;
        if (res.isIndirect() && !visitedFormResources.insert(res.getObjGen()).second) continue;
        auto fontDict = res.getKey("/Font");
        if (fontDict.isDictionary()) {
            for (auto const& [name, font] : fontDict.getDictAsMap()) {
                if (!font.isDictionary()) continue;
                formFonts.push_back(font);
                auto descendants = font.getKey("/DescendantFonts");
                if (!descendants.isArray()) continue;
                for (auto& descendant : descendants.getArrayAsVector())
                    if (descendant.isDictionary()) formFonts.push_back(descendant);
            }
        }
        auto xobjects = res.getKey("/XObject");
        if (xobjects.isDictionary()) {
            for (auto const& [name, xobject] : xobjects.getDictAsMap()) {
                if (!xobject.isStream()) continue;
                if (xobject.isIndirect() && !visitedFormXObjects.insert(xobject.getObjGen()).second)
                    continue;
                pendingFormResources.emplace_back(xobject.getDict().getKey("/Resources"),
                                                  depth + 1);
            }
        }
    }
    std::set<QPDFObjGen> formFontObjects;
    for (auto const& font : formFonts)
        if (font.isIndirect()) formFontObjects.insert(font.getObjGen());

    // Deduplicate indirect font dictionaries and count shared descriptors/streams.
    std::set<QPDFObjGen> seenFonts;
    std::vector<QPDFObjectHandle> uniqueFonts;
    for (auto const& font : fonts) {
        if (font.isIndirect() && !seenFonts.insert(font.getObjGen()).second) continue;
        if (font.isIndirect() && formFontObjects.contains(font.getObjGen())) continue;
        uniqueFonts.push_back(font);
    }

    std::map<QPDFObjGen, int> descriptorUseCount;
    std::map<QPDFObjGen, int> streamUseCount;
    for (auto const& font : uniqueFonts) {
        auto descendants = font.getKey("/DescendantFonts");
        bool cid = descendants.isArray() && descendants.getArrayNItems() > 0 &&
                   descendants.getArrayItem(0).isDictionary();
        auto descriptor = (cid ? descendants.getArrayItem(0) : font).getKey("/FontDescriptor");
        if (descriptor.isIndirect()) ++descriptorUseCount[descriptor.getObjGen()];
        if (!descriptor.isDictionary()) continue;
        auto stream = descriptor.getKey("/FontFile2");
        if (!stream.isStream()) {
            auto ff3 = descriptor.getKey("/FontFile3");
            if (ff3.isStream() && ff3.getDict().getKey("/Subtype").isNameAndEquals("/OpenType"))
                stream = ff3;
        }
        if (stream.isIndirect()) ++streamUseCount[stream.getObjGen()];
    }

    // Sentinel counts keep AcroForm /DR fonts, descriptors and programs out of
    // subsetting even when a page /Resources also references them. Subsetting
    // form fonts would break interactive entry for characters not yet drawn.
    for (auto const& font : formFonts) {
        auto descriptor = font.getKey("/FontDescriptor");
        if (!descriptor.isDictionary()) continue;
        if (descriptor.isIndirect()) descriptorUseCount[descriptor.getObjGen()] = 999999;
        for (char const* key : {"/FontFile", "/FontFile2", "/FontFile3"}) {
            auto stream = descriptor.getKey(key);
            if (stream.isStream() && stream.isIndirect())
                streamUseCount[stream.getObjGen()] = 999999;
        }
    }

    FT_Library lib = nullptr;
    struct LibraryGuard {
        FT_Library& library;
        ~LibraryGuard() {
            if (library) FT_Done_FreeType(library);
        }
    } libraryGuard{lib};
    if (FT_Init_FreeType(&lib)) return 0;

    int subsetCount = 0;
    for (auto& font : uniqueFonts) {
        try {
            if (subsetEmbeddedFontResource(qpdf, lib, font, descriptorUseCount, streamUseCount,
                                           subsetTagged))
                ++subsetCount;
        } catch (...) {
            // Isolate failure to this specific font and continue
        }
    }
    return subsetCount;
}

QPDFObjectHandle newDescriptor(QPDF& qpdf, QPDFObjectHandle font, FT_Face face, bool symbolic) {
    auto scaled = [&](long v) {
        return QPDFObjectHandle::newInteger(v * 1000 /
                                            (face->units_per_EM ? face->units_per_EM : 1000));
    };
    bool italic = face->style_flags & FT_STYLE_FLAG_ITALIC;
    auto* os2 = static_cast<TT_OS2*>(FT_Get_Sfnt_Table(face, FT_SFNT_OS2));
    auto bbox = QPDFObjectHandle::newArray();
    for (long v : {face->bbox.xMin, face->bbox.yMin, face->bbox.xMax, face->bbox.yMax})
        bbox.appendItem(scaled(v));
    auto d = QPDFObjectHandle::newDictionary();
    d.replaceKey("/Type", QPDFObjectHandle::newName("/FontDescriptor"));
    d.replaceKey("/FontName", font.getKey("/BaseFont"));
    d.replaceKey("/Flags", QPDFObjectHandle::newInteger((symbolic ? 4 : 32) | (italic ? 64 : 0) |
                                                        (FT_IS_FIXED_WIDTH(face) ? 1 : 0)));
    d.replaceKey("/FontBBox", bbox);
    d.replaceKey("/ItalicAngle", QPDFObjectHandle::newInteger(italic ? -12 : 0));
    d.replaceKey("/Ascent", scaled(face->ascender));
    d.replaceKey("/Descent", scaled(face->descender));
    d.replaceKey("/CapHeight", scaled(os2 && os2->sCapHeight ? os2->sCapHeight : face->ascender));
    d.replaceKey("/StemV",
                 QPDFObjectHandle::newInteger(face->style_flags & FT_STYLE_FLAG_BOLD ? 120 : 80));
    return qpdf.makeIndirectObject(d);
}

/**
 * Loads a PDF through {@p load}, embeds the requested font programs, and
 * optionally writes the rewritten document to {@p out}.
 *
 * <p>When {@p onlyMissing} is true, fonts whose family is already embedded are
 * left untouched. The returned result carries the output bytes, a diagnostic
 * message on failure, and the number of embedded faces.
 */
EmbedFontsResult embedFonts(std::function<void(QPDF&)> const& load,
                            std::vector<FontSource> const& sources, int32_t mode,
                            FILE* out = nullptr, bool stripSignatures = false) {
    struct Programs : std::vector<FontProgram> {
        FT_Library lib = nullptr;
        ~Programs() {
            for (auto& p : *this)
                if (p.face) FT_Done_Face(p.face);
            if (lib) FT_Done_FreeType(lib);
        }
    } programs;
    programs.resize(sources.size());
    FT_Library& lib = programs.lib;
    try {
        if (FT_Init_FreeType(&lib)) return {nullptr, "FreeType init failed", -1};
        auto qpdf = QPDF::create();
        load(*qpdf);

        // Reject signed documents before touching any object: incremental
        // saves and signature byte ranges cannot survive a font rewrite.
        auto hasSignatureValue = [](QPDFObjectHandle const& field) {
            if (!field.isDictionary()) return false;
            auto value = field.getKey("/V");
            return field.hasKey("/ByteRange") ||
                   (value.isDictionary() && value.hasKey("/ByteRange"));
        };

        if (stripSignatures) {
            constexpr size_t kMaxFieldVisit = 4096;
            constexpr int kMaxFieldDepth = 256;
            auto isSigDict = [&](QPDFObjectHandle const& d) {
                if (!d.isDictionary()) return false;
                auto ft = d.getKey("/FT");
                auto type = d.getKey("/Type");
                return hasSignatureValue(d) || (ft.isName() && ft.getName() == "/Sig") ||
                       (type.isName() && type.getName() == "/Sig");
            };
            auto collectFieldSubtree = [&](QPDFObjectHandle rootNode, std::set<QPDFObjGen>& out) {
                struct StackItem {
                    QPDFObjectHandle obj;
                    int depth;
                };
                std::vector<StackItem> stack;
                std::set<QPDFObjGen> visited;
                stack.push_back({rootNode, 0});
                size_t steps = 0;
                while (!stack.empty() && steps < kMaxFieldVisit) {
                    auto [cur, depth] = stack.back();
                    stack.pop_back();
                    ++steps;
                    if (cur.isIndirect()) {
                        out.insert(cur.getObjGen());
                        if (!visited.insert(cur.getObjGen()).second) continue;
                    }
                    if (depth >= kMaxFieldDepth || !cur.isDictionary()) continue;
                    auto kids = cur.getKey("/Kids");
                    if (!kids.isArray()) continue;
                    for (auto& kid : kids.getArrayAsVector()) {
                        if (kid.isIndirect() && visited.count(kid.getObjGen())) continue;
                        stack.push_back({kid, depth + 1});
                    }
                }
            };

            std::set<QPDFObjGen> sigObjects;
            std::vector<QPDFObjectHandle> initialSigs;
            for (auto& object : qpdf->getAllObjects()) {
                auto dict = object.isStream() ? object.getDict() : object;
                if (!isSigDict(dict)) continue;
                sigObjects.insert(object.getObjGen());
                auto v = dict.getKey("/V");
                if (v.isIndirect()) sigObjects.insert(v.getObjGen());
                initialSigs.push_back(object);
            }
            for (auto& sigObj : initialSigs) collectFieldSubtree(sigObj, sigObjects);

            auto isSignatureOrChild = [&](QPDFObjectHandle obj) {
                if (obj.isIndirect() && sigObjects.count(obj.getObjGen())) return true;
                if (isSigDict(obj)) return true;
                std::set<QPDFObjGen> seenParents;
                QPDFObjectHandle cur = obj;
                for (int hop = 0; hop < 32 && cur.isDictionary(); ++hop) {
                    QPDFObjectHandle parent = cur.getKey("/Parent");
                    if (!parent.isDictionary()) break;
                    if (parent.isIndirect()) {
                        auto og = parent.getObjGen();
                        if (!seenParents.insert(og).second) break;
                        if (sigObjects.count(og)) return true;
                    }
                    if (isSigDict(parent)) return true;
                    cur = parent;
                }
                return false;
            };

            auto root = qpdf->getRoot();
            if (root.hasKey("/AcroForm")) {
                auto acroForm = root.getKey("/AcroForm");
                if (acroForm.isDictionary()) {
                    struct FieldFrame {
                        QPDFObjectHandle node;
                        int depth;
                    };
                    std::vector<FieldFrame> worklist;
                    std::set<QPDFObjGen> visitedNodes;
                    worklist.push_back({acroForm, 0});
                    size_t visitedCount = 0;
                    while (!worklist.empty() && visitedCount < kMaxFieldVisit) {
                        auto [node, depth] = worklist.back();
                        worklist.pop_back();
                        ++visitedCount;
                        if (!node.isDictionary()) continue;
                        if (node.isIndirect() && !visitedNodes.insert(node.getObjGen()).second)
                            continue;
                        if (depth >= kMaxFieldDepth) continue;
                        for (char const* key : {"/Fields", "/Kids"}) {
                            if (!node.hasKey(key) || !node.getKey(key).isArray()) continue;
                            auto arr = node.getKey(key);
                            auto items = arr.getArrayAsVector();
                            std::vector<QPDFObjectHandle> kept;
                            kept.reserve(items.size());
                            for (auto& item : items) {
                                if (isSignatureOrChild(item)) {
                                    collectFieldSubtree(item, sigObjects);
                                    continue;
                                }
                                if (item.isDictionary() &&
                                    (!item.isIndirect() || !visitedNodes.count(item.getObjGen()))) {
                                    worklist.push_back({item, depth + 1});
                                }
                                kept.push_back(item);
                            }
                            if (kept.size() != items.size()) {
                                node.replaceKey(key, QPDFObjectHandle::newArray(kept));
                            }
                        }
                    }
                    if (acroForm.hasKey("/SigFlags")) acroForm.removeKey("/SigFlags");
                }
            }

            auto pages = qpdf->getAllPages();
            for (auto& page : pages) {
                if (page.hasKey("/Annots") && page.getKey("/Annots").isArray()) {
                    auto annots = page.getKey("/Annots");
                    auto items = annots.getArrayAsVector();
                    std::vector<QPDFObjectHandle> kept;
                    kept.reserve(items.size());
                    for (auto& annot : items) {
                        if (isSignatureOrChild(annot)) continue;
                        kept.push_back(annot);
                    }
                    if (kept.size() != items.size()) {
                        page.replaceKey("/Annots", QPDFObjectHandle::newArray(kept));
                    }
                }
            }

            if (root.hasKey("/Perms")) {
                auto perms = root.getKey("/Perms");
                if (perms.isDictionary()) {
                    perms.removeKey("/DocMDP");
                    perms.removeKey("/UR3");
                    if (perms.getKeys().empty()) root.removeKey("/Perms");
                }
            }
            if (root.hasKey("/DSS")) root.removeKey("/DSS");

            for (auto& object : qpdf->getAllObjects()) {
                auto dict = object.isStream() ? object.getDict() : object;
                if (!dict.isDictionary()) continue;
                if (dict.hasKey("/ByteRange")) dict.removeKey("/ByteRange");
                if (dict.hasKey("/Contents") && dict.hasKey("/Type") &&
                    dict.getKey("/Type").isName() && dict.getKey("/Type").getName() == "/Sig") {
                    dict.removeKey("/Contents");
                }
            }
        }

        // Index every font resource and the streams that can draw it.
        std::vector<QPDFObjectHandle> fonts;
        auto collectFromResources = [&](QPDFObjectHandle const& res) {
            auto fontDict = res.isDictionary() ? res.getKey("/Font") : QPDFObjectHandle();
            if (!fontDict.isDictionary()) return;
            for (auto const& [name, font] : fontDict.getDictAsMap())
                if (font.isDictionary()) fonts.push_back(font);
        };
        for (auto& object : qpdf->getAllObjects()) {
            auto dict = object.isStream() ? object.getDict() : object;
            if (!dict.isDictionary()) continue;
            if (!stripSignatures && hasSignatureValue(dict)) {
                return {nullptr, "document is signed; refusing to rewrite", -3};
            }
            auto type = dict.getKey("/Type");
            auto subtypeName = dict.getKey("/Subtype");
            bool cidDescendant =
                subtypeName.isName() && (subtypeName.getName() == "/CIDFontType0" ||
                                         subtypeName.getName() == "/CIDFontType2");
            if (type.isName() && type.getName() == "/Font" && !cidDescendant) fonts.push_back(dict);
            collectFromResources(dict.getKey("/Resources"));
        }
        // AcroForm /DR fonts are live resources too, and signed fields abort.
        auto acroForm = qpdf->getRoot().getKey("/AcroForm");
        std::vector<QPDFObjectHandle> pendingFields{acroForm};
        std::set<QPDFObjGen> visitedFields;
        bool signedForm = false;
        while (!pendingFields.empty()) {
            QPDFObjectHandle field = pendingFields.back();
            pendingFields.pop_back();
            if (!field.isDictionary()) continue;
            if (field.isIndirect() && !visitedFields.insert(field.getObjGen()).second) continue;
            if (hasSignatureValue(field)) {
                signedForm = true;
                break;
            }
            for (char const* key : {"/Fields", "/Kids"}) {
                QPDFObjectHandle children = field.getKey(key);
                if (!children.isArray()) continue;
                for (auto& child : children.getArrayAsVector()) pendingFields.push_back(child);
            }
        }
        if (acroForm.isDictionary()) {
            if (!stripSignatures && signedForm) {
                return {nullptr, "document is signed; refusing to rewrite", -3};
            }
            collectFromResources(acroForm.getKey("/DR"));
        }

        // Parse each supplied program once. Unusable programs are fatal unless
        // the caller asked for best-effort missing-only embedding.
        for (size_t i = 0; i < sources.size(); ++i) {
            programs[i].usable = loadProgram(lib, sources[i].data, programs[i]);
            if (!programs[i].usable && mode <= 0) {
                return {nullptr, "unusable font program for /BaseFont " + sources[i].name, -4};
            }
        }
        auto nameOf = [](QPDFObjectHandle const& font) {
            auto base = font.getKey("/BaseFont");
            return base.isName() ? stripPdfNamePrefix(base.getName()) : std::string();
        };
        auto asLatin1 = [](std::string const& raw) {
            std::string utf8;
            for (unsigned char c : raw) {
                if (c >= 0x80) utf8 += char(0xC0 | c >> 6), c = 0x80 | (c & 0x3F);
                utf8 += char(c);
            }
            return utf8;
        };
        FontUsageIndexes usage;
        bool indexedUsage = mode == 1 && fonts.size() > 1;
        if (indexedUsage) usage = buildFontUsageIndexes(*qpdf);
        int embedded = 0;
        bool openType = false;
        std::set<QPDFObjGen> seen;
        for (auto& font : fonts) {
            if (font.isIndirect() && !seen.insert(font.getObjGen()).second) continue;
            auto descendants = font.getKey("/DescendantFonts");
            bool cid = descendants.isArray() && descendants.getArrayNItems() > 0 &&
                       descendants.getArrayItem(0).isDictionary();
            auto target = cid ? descendants.getArrayItem(0) : font;
            std::string fontName = nameOf(font), targetName = nameOf(target);
            auto source = std::ranges::find_if(sources, [&](FontSource const& s) {
                auto name = stripPdfNamePrefix(s.name);
                return name == fontName || name == targetName || name == asLatin1(fontName) ||
                       name == asLatin1(targetName);
            });
            if (source == sources.end()) continue;
            auto subtype = target.getKey("/Subtype");
            if (subtype.isName() && subtype.getName() == "/Type3") continue;
            auto& program = programs[source - sources.begin()];
            if (!program.usable) continue;
            auto descriptor = target.getKey("/FontDescriptor");
            bool hasProgram = descriptor.isDictionary() &&
                              (descriptor.hasKey("/FontFile") || descriptor.hasKey("/FontFile2") ||
                               descriptor.hasKey("/FontFile3"));
            if (hasProgram && mode == 1) continue;
            if (!hasProgram && mode < 0) continue;
            if (cid && program.kind == ProgramKind::Type1) {
                return {nullptr, "a Type 1 program cannot back a CIDFont: " + fontName, -4};
            }
            if (font.getKey("/Encoding").isDictionary()
                    ? font.getKey("/Encoding")
                          .getKey("/BaseEncoding")
                          .isNameAndEquals("/MacExpertEncoding")
                    : font.getKey("/Encoding").isNameAndEquals("/MacExpertEncoding")) {
                if (mode == 1) continue;
                return {nullptr,
                        "MacExpertEncoding fonts cannot be substituted safely: " + fontName, -4};
            }
            auto cidMap = target.getKey("/CIDToGIDMap");
            bool identityCidMap = cidMap.isNull() || cidMap.isNameAndEquals("/Identity");
            bool identityEncoding = font.getKey("/Encoding").isNameAndEquals("/Identity-H") ||
                                    font.getKey("/Encoding").isNameAndEquals("/Identity-V");
            QPDFObjectHandle cjkEncoding = font.getKey("/Encoding");
            bool cjkVertical = cid && !hasProgram && mode == 1 &&
                               (cjkEncoding.isNameAndEquals("/90ms-RKSJ-V") ||
                                cjkEncoding.isNameAndEquals("/90msp-RKSJ-V") ||
                                cjkEncoding.isNameAndEquals("/KSC-EUC-V") ||
                                cjkEncoding.isNameAndEquals("/GB-EUC-V"));
            bool japan1Proportional = cid && !hasProgram && mode == 1 &&
                                      (cjkEncoding.isNameAndEquals("/90msp-RKSJ-H") ||
                                       cjkEncoding.isNameAndEquals("/90msp-RKSJ-V"));
            bool japan1Rksj = cid && !hasProgram && mode == 1 &&
                              (cjkEncoding.isNameAndEquals("/90ms-RKSJ-H") ||
                               cjkEncoding.isNameAndEquals("/90ms-RKSJ-V") || japan1Proportional);
            bool korea1Ksc = cid && !hasProgram && mode == 1 &&
                             (cjkEncoding.isNameAndEquals("/KSC-EUC-H") ||
                              cjkEncoding.isNameAndEquals("/KSC-EUC-V"));
            bool gb1Gb = cid && !hasProgram && mode == 1 &&
                         (cjkEncoding.isNameAndEquals("/GB-EUC-H") ||
                          cjkEncoding.isNameAndEquals("/GB-EUC-V"));
            bool predefinedCjk = japan1Rksj || korea1Ksc || gb1Gb;
            std::map<uint32_t, uint32_t> cidUnicode;
            std::map<uint32_t, uint32_t> codeUnicode;
            std::map<uint32_t, FT_UInt> cidGlyph;
            std::set<uint32_t> usedCids;
            bool cidRemap = false;
            bool explicitCidMapping = false;
            if (cid && !hasProgram && mode == 1) {
                if (sharedCidDescendant(fonts, target)) continue;
                if (!identityCidMap) continue;
                if (predefinedCjk) {
                    CidEncoding enc =
                        japan1Proportional
                            ? (cjkVertical ? CidEncoding::RksjPropVert : CidEncoding::RksjProp)
                        : japan1Rksj ? (cjkVertical ? CidEncoding::RksjVert : CidEncoding::Rksj)
                        : korea1Ksc  ? (cjkVertical ? CidEncoding::KscEucVert : CidEncoding::KscEuc)
                                     : (cjkVertical ? CidEncoding::GbEucVert : CidEncoding::GbEuc);
                    auto scan = usedCidsForFont(*qpdf, font, enc);
                    usedCids = scan.cids;
                    if (!scan.complete || usedCids.empty()) continue;
                    for (uint32_t c : usedCids) {
                        uint32_t unicode = 0;
                        bool found = japan1Rksj  ? japan1UnicodeForCid(c, unicode)
                                     : korea1Ksc ? korea1UnicodeForCid(c, unicode)
                                                 : gb1UnicodeForCid(c, unicode);
                        if (!found) {
                            cidUnicode.clear();
                            break;
                        }
                        cidUnicode[c] = unicode;
                    }
                    for (uint32_t code : scan.codes) {
                        if (code > 0xFFFF) continue;
                        uint32_t cidFromCode = 0;
                        bool found =
                            japan1Rksj  ? japan1CidForCode(static_cast<uint16_t>(code), cidFromCode,
                                                           japan1Proportional, cjkVertical)
                            : korea1Ksc ? korea1CidForCode(static_cast<uint16_t>(code), cidFromCode,
                                                           cjkVertical)
                                        : gb1CidForCode(static_cast<uint16_t>(code), cidFromCode,
                                                        cjkVertical);
                        if (!found) continue;
                        if (auto it = cidUnicode.find(cidFromCode); it != cidUnicode.end())
                            codeUnicode[code] = it->second;
                    }
                    if (cidUnicode.empty() ||
                        !coversWidthCids(target, cidUnicode, usedCids, scan.complete))
                        continue;
                } else {
                    // ToUnicode keys are character codes, which equal CIDs only for
                    // the Identity encodings this rewrite can remap.
                    if (!identityEncoding) continue;
                    cidUnicode = parseToUnicode(font);
                    auto scan = usedCidsForFont(*qpdf, font, CidEncoding::TwoByte,
                                                indexedUsage ? &usage.cid : nullptr);
                    usedCids = scan.cids;
                    if (cidUnicode.empty() ||
                        !coversWidthCids(target, cidUnicode, usedCids, scan.complete))
                        continue;
                }
                if (program.kind == ProgramKind::TrueType) {
                    cidRemap = !cidGlyphOrderMatches(program.face, cidUnicode);
                    // Every drawn CID must reach a glyph before the font is touched;
                    // a partial map would silently turn drawn CIDs into .notdef.
                    if (!mapCidsToGlyphs(program.face, cidUnicode, usedCids, cidGlyph)) continue;
                    writeCidWidths(target, program.face, cidGlyph);
                } else {
                    if (!cidGlyphOrderMatches(program.face, cidUnicode)) continue;
                    for (auto const& [mappedCid, unicode] : cidUnicode) {
                        uint32_t scalar = UnicodeScalar::decode(unicode);
                        if (!scalar) {
                            cidGlyph.clear();
                            break;
                        }
                        cidGlyph[mappedCid] = FT_Get_Char_Index(program.face, scalar);
                    }
                    if (cidGlyph.empty()) continue;
                    writeCidWidths(target, program.face, cidGlyph);
                }
            } else if (cid && !hasProgram && mode != 1 && !font.hasKey("/ToUnicode")) {
                // Explicit embedding has no source CMap to preserve. The donor's
                // glyph order is recovered after the symbolic flag is known.
                explicitCidMapping = true;
            }
            auto flags =
                descriptor.isDictionary() ? descriptor.getKey("/Flags") : QPDFObjectHandle();
            bool hasEncoding = font.hasKey("/Encoding") || target.hasKey("/Encoding");
            bool builtInMapping = !cid && !hasEncoding;
            bool isSymbolName = (targetName == "Symbol" || targetName == "ZapfDingbats" ||
                                 targetName.find("Symbol") != std::string::npos ||
                                 targetName.find("Dingbats") != std::string::npos);
            bool symbolic = builtInMapping &&
                            (isSymbolName || (flags.isInteger() && (flags.getIntValue() & 4) != 0));
            bool mapBuiltIn = builtInMapping && symbolic;
            QPDFObjectHandle pendingWidths;
            if (!cid && (mode == 1 || !target.getKey("/Widths").isArray())) {
                pendingWidths = buildWidths(target, program.face, mapBuiltIn);
                if (!pendingWidths.isInitialized()) continue;
            }
            if (!cid && !hasProgram && mode == 1) {
                // A substitute must cover every character the content actually
                // draws. Installing a program with missing glyphs silently
                // turns text into .notdef and can truncate extraction.
                auto scan = usedCidsForFont(*qpdf, font, CidEncoding::SingleByte,
                                            indexedUsage ? &usage.simple : nullptr);
                if (!scan.complete) continue;
                auto enc = parseEncoding(target);
                bool covered = true;
                for (uint32_t code : scan.cids) {
                    if (code >= 256) continue;
                    if (glyphForCode(program.face, static_cast<int>(code), symbolic, enc) == 0) {
                        covered = false;
                        break;
                    }
                }
                if (!covered) continue;
            }
            if (descriptor.isIndirect()) {
                // Isolate a possibly shared descriptor before installing a program;
                // done after the coverage check so a skipped font keeps its original program.
                descriptor = qpdf->makeIndirectObject(
                    QPDFObjectHandle::newDictionary(descriptor.getDictAsMap()));
                for (char const* key : {"/FontFile", "/FontFile2", "/FontFile3"})
                    descriptor.removeKey(key);
                descriptor.replaceKey("/FontName", target.getKey("/BaseFont"));
                target.replaceKey("/FontDescriptor", descriptor);
            }
            if (pendingWidths.isInitialized()) applyWidths(target, pendingWidths);
            target.replaceKey("/Type", QPDFObjectHandle::newName("/Font"));
            if (cid) font.replaceKey("/Type", QPDFObjectHandle::newName("/Font"));
            if (explicitCidMapping) {
                for (auto const& [gid, unicode] : unicodeByGlyph(program.face, symbolic))
                    cidUnicode[gid] = unicode;
            }
            if (!descriptor.isDictionary()) {
                descriptor = newDescriptor(*qpdf, target, program.face, symbolic);
                target.replaceKey("/FontDescriptor", descriptor);
            }
            if (mode == 1 && descriptor.isDictionary() && descriptor.hasKey("/Flags") &&
                descriptor.getKey("/Flags").isInteger()) {
                long long f = descriptor.getKey("/Flags").getIntValue();
                if (symbolic) {
                    f = (f | 4) & ~32;
                } else {
                    f = (f & ~4) | 32;
                }
                descriptor.replaceKey("/Flags", QPDFObjectHandle::newInteger(f));
            }
            std::set<FT_UInt> glyphs;
            std::string subset;
            // Missing simple fonts are embedded whole. Subsetting a
            // replacement is an optimization, not part of the repair contract:
            // a scanner that misses one code would drop a glyph and truncate
            // text extraction (sample_fonts_solidconvertor.pdf). Compression
            // has its own opt-in compact subsetter for fonts that are already
            // embedded and whose encoding is known.
            std::string current = subtype.isName() ? subtype.getName() : "";
            auto wrapper = descriptor.getKey("/FontFile3");
            bool wrapped = wrapper.isStream() &&
                           wrapper.getDict().getKey("/Subtype").isNameAndEquals("/OpenType");
            auto kind = program.kind == ProgramKind::TrueType && wrapped ? ProgramKind::OpenType
                                                                         : program.kind;
            bool glyf = program.kind == ProgramKind::TrueType;
            bool trueTypeFont = current == "/TrueType" || current == "/CIDFontType2";
            bool pinSimpleMapping = !cid && (glyf != trueTypeFont || (!hasProgram && mode == 1));
            if (glyf != trueTypeFont) {
                target.replaceKey("/Subtype", QPDFObjectHandle::newName(
                                                  cid ? (glyf ? "/CIDFontType2" : "/CIDFontType0")
                                                      : (glyf ? "/TrueType" : "/Type1")));
                if (cid && glyf && !target.hasKey("/CIDToGIDMap"))
                    target.replaceKey("/CIDToGIDMap", QPDFObjectHandle::newName("/Identity"));
            }
            if (pinSimpleMapping) {
                if (mapBuiltIn) {
                    pinBuiltInTrueTypeMapping(*qpdf, target, program.face);
                } else {
                    pinTrueTypeMapping(*qpdf, target, program.face, symbolic);
                }
            }
            // OTTO/CFF can be carried by a pre-1.6 PDF as /FontFile3
            // /Subtype /Type1C or /CIDFontType0C instead of requiring /Subtype /OpenType
            // and a PDF 1.6 bump (which would violate PDF/A-1).
            if (kind == ProgramKind::OpenType && !wrapped &&
                qpdf->getPDFVersion() < std::string("1.6")) {
                std::string cff = extractCffTable(lib, subset.empty() ? program.bytes : subset);
                if (cff.empty() && !subset.empty()) {
                    cff = extractCffTable(lib, program.bytes);
                    if (!cff.empty()) glyphs.clear();
                }
                if (!cff.empty()) {
                    if (cid) {
                        // Keep the OpenType wrapper for CID-keyed CFF. Converting
                        // it to a bare /CIDFontType0C stream changes glyph
                        // rasterization in PDFium (pdfjs-issue5334, 738 pixels).
                        // The writer below bumps the PDF version to 1.6 instead.
                    } else {
                        auto enc = parseEncoding(target);
                        if (reachesSameGlyphs(lib, cff, program.face, enc, symbolic)) {
                            kind = ProgramKind::BareCff;
                            subset = std::move(cff);
                            pinTrueTypeMapping(*qpdf, target, program.face, symbolic);
                        }
                    }
                }
            }
            std::map<uint32_t, FT_UInt> remappedGlyph;
            std::set<FT_UInt> targetGlyphs;
            if (cid && glyf && (identityEncoding || predefinedCjk) && identityCidMap) {
                std::map<uint32_t, FT_ULong> codes;
                if (predefinedCjk && !codeUnicode.empty()) {
                    for (auto const& [code, unicode] : codeUnicode) codes[code] = unicode;
                } else if (!cidUnicode.empty()) {
                    for (auto const& [code, unicode] : cidUnicode) codes[code] = unicode;
                } else if (!hasProgram) {
                    // Explicit replacement keeps the supplied program's glyph order, so
                    // its own Unicode cmap is the only source for a missing ToUnicode.
                    for (auto [gid, unicode] : unicodeByGlyph(program.face, symbolic))
                        codes[gid] = unicode;
                }
                auto writeCidToGidMap = [&](std::map<uint32_t, FT_UInt> const& mapping) {
                    uint32_t maxCid = 0;
                    for (auto const& [code, gid] : mapping) maxCid = std::max(maxCid, code);
                    std::vector<uint8_t> map(2 * (size_t(maxCid) + 1), 0);
                    for (auto const& [code, gid] : mapping) {
                        map[2 * code] = uint8_t(gid >> 8);
                        map[2 * code + 1] = uint8_t(gid & 0xFF);
                    }
                    target.replaceKey("/CIDToGIDMap",
                                      QPDFObjectHandle::newStream(
                                          qpdf.get(), std::string(map.begin(), map.end())));
                };
                if (cid && !cidGlyph.empty()) {
                    if (!hasProgram) {
                        subset = subsetCidProgram(program, usedCids, cidGlyph, remappedGlyph,
                                                  targetGlyphs);
                    }
                    if (!subset.empty() &&
                        subsetKeepsCidGlyphs(lib, subset, cidUnicode, remappedGlyph)) {
                        glyphs = std::move(targetGlyphs);
                        writeCidToGidMap(remappedGlyph);
                    } else {
                        subset.clear();
                        glyphs.clear();
                        // The fallback installs the full program and retains the
                        // mapping actually written below. Keeping the subset's
                        // remap here would make CIDSet describe CIDs that the
                        // installed mapping does not contain.
                        remappedGlyph.clear();
                        targetGlyphs.clear();
                        if (cidRemap) {
                            writeCidToGidMap(cidGlyph);
                        } else {
                            // Identity over the full program makes every glyph a live CID,
                            // so let /CIDSet enumerate the program rather than cidGlyph.
                            cidGlyph.clear();
                            if (target.getKey("/CIDToGIDMap").isNull())
                                target.replaceKey("/CIDToGIDMap",
                                                  QPDFObjectHandle::newName("/Identity"));
                        }
                    }
                }
                if (predefinedCjk)
                    setCjkToUnicode(*qpdf, font, codes, japan1Rksj);
                else
                    setToUnicode(*qpdf, font, codes, true);
            }
            // Reuse the generated program stream for fonts with identical kind,
            // CID mode and glyph subset.
            auto& stream = program.streams[{kind, cid, glyphs}];
            if (!stream.isInitialized())
                stream = makeProgramStream(*qpdf, program, kind, cid, subset, mode == 1);
            if (!glyphs.empty() && !(targetName.size() > 7 && targetName[6] == '+')) {
                size_t hash = std::hash<std::string>{}(targetName);
                for (FT_UInt g : glyphs) hash = hash * 31 + g;
                std::string tag;
                for (int i = 0; i < 6; ++i, hash /= 26) tag += char('A' + hash % 26);
                auto tagged = QPDFObjectHandle::newName("/" + tag + "+" + targetName);
                target.replaceKey("/BaseFont", tagged);
                descriptor.replaceKey("/FontName", tagged);
            }
            for (char const* key : {"/FontFile", "/FontFile2", "/FontFile3"})
                descriptor.removeKey(key);
            descriptor.replaceKey(kind == ProgramKind::TrueType ? "/FontFile2"
                                  : kind == ProgramKind::Type1  ? "/FontFile"
                                                                : "/FontFile3",
                                  stream);
            if (cid) {
                std::set<uint32_t> activeCids;
                if (!glyphs.empty()) {
                    std::string map_view;
                    auto map = target.getKey("/CIDToGIDMap");
                    if (map.isStream()) {
                        try {
                            auto data = map.getStreamData(qpdf_dl_generalized);
                            if (data) {
                                map_view.assign(reinterpret_cast<const char*>(data->getBuffer()),
                                                data->getSize());
                            }
                        } catch (...) {
                        }
                    }
                    activeCids = cidsForRetainedGlyphs(target, map_view, glyphs);
                } else {
                    activeCids = cidsPresentInProgram(target, program.face);
                }
                if (activeCids.empty()) {
                    // The installed map could not be read back. Derive the bitmap
                    // from the mapping this rewrite actually wrote, or leave the
                    // CIDSet absent when the mapping is unknown.
                    activeCids.insert(0);
                    bool cidSetComplete = true;
                    if (!remappedGlyph.empty()) {
                        for (auto const& [c, gid] : remappedGlyph) {
                            (void)gid;
                            activeCids.insert(c);
                        }
                    } else if (!cidGlyph.empty()) {
                        for (auto const& [c, gid] : cidGlyph) {
                            (void)gid;
                            activeCids.insert(c);
                        }
                    } else if (identityCidMap) {
                        long maxGlyph = std::min<long>(program.face->num_glyphs - 1, kMaxCid);
                        for (long g = 0; g <= maxGlyph; ++g)
                            activeCids.insert(static_cast<uint32_t>(g));
                    } else {
                        cidSetComplete = false;
                    }
                    if (!cidSetComplete) {
                        activeCids.clear();
                        descriptor.removeKey("/CIDSet");
                    }
                }
                if (!activeCids.empty()) updateCidSet(*qpdf, descriptor, activeCids);
            }
            openType |= kind == ProgramKind::OpenType;
            ++embedded;
        }
        if (embedded == 0) return {nullptr, "no matching font", 1};

        // Write once, after every matching font has been updated.
        QPDFWriter writer{*qpdf};
        writer.setCompressStreams(true);
        writer.setDecodeLevel(qpdf_dl_none);
        // PDF/A 6.1.7.1-2 requires an EOL before endstream. qpdf's default
        // omits it on some generated streams, which made a valid PDF/A-2u
        // input fail after font embedding.
        writer.setNewlineBeforeEndstream(true);
        if (openType) writer.setMinimumPDFVersion("1.6");
        if (out) {
            writer.setOutputFile("font-out", out, false);
        } else {
            writer.setOutputMemory();
        }
        WriterLock lock{9};
        writer.write();
        return {out ? nullptr : writer.getBufferSharedPointer(), "", 0};
    } catch (QPDFExc const& e) {
        if (e.getErrorCode() == qpdf_e_password) return {nullptr, "password protected", -2};
        return {nullptr, e.what(), -1};
    } catch (std::exception const& e) {
        return {nullptr, e.what(), -1};
    }
}

// PDF names are byte strings. Legacy CJK producers put GBK/Shift-JIS bytes in
// /BaseFont; re-encode those as Latin-1 so the JSON stays valid UTF-8 and the
// original byte values remain recoverable in Java.
std::string latin1ToUtf8(std::string const& raw) {
    std::string utf8;
    utf8.reserve(raw.size() * 2);
    for (unsigned char c : raw) {
        if (c < 0x80) {
            utf8 += static_cast<char>(c);
        } else {
            utf8 += static_cast<char>(0xC0 | (c >> 6));
            utf8 += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    return utf8;
}

struct FontInventoryEntry {
    QPDFObjectHandle font;
    QPDFObjGen objgen;
    std::string directKey;
    std::set<int> pages;
};

void collectResourceFonts(QPDFObjectHandle const& resources, int page,
                          std::map<QPDFObjGen, std::set<int>>& indirectUse,
                          std::map<std::string, std::set<int>>& directUse,
                          std::set<QPDFObjGen>& reachableIndirect,
                          std::set<std::string>& reachableDirect,
                          std::vector<QPDFObjectHandle>& directFonts,
                          std::set<QPDFObjGen>& seenForms, int depth) {
    if (!resources.isDictionary() || depth > 32) return;
    auto note = [&](QPDFObjectHandle const& font) {
        if (!font.isDictionary()) return;
        if (font.isIndirect()) {
            reachableIndirect.insert(font.getObjGen());
            if (page >= 0) indirectUse[font.getObjGen()].insert(page);
        } else {
            try {
                std::string key = font.unparse();
                reachableDirect.insert(key);
                directFonts.push_back(font);
                if (page >= 0) directUse[key].insert(page);
                // NOLINTNEXTLINE(bugprone-empty-catch) - malformed direct dictionary
            } catch (...) {
            }
        }
    };
    try {
        auto fonts = resources.getKey("/Font");
        if (fonts.isDictionary())
            for (auto const& [name, font] : fonts.getDictAsMap()) note(font);
        // NOLINTNEXTLINE(bugprone-empty-catch) - malformed /Font dictionary
    } catch (...) {
    }
    try {
        auto extgstates = resources.getKey("/ExtGState");
        if (extgstates.isDictionary()) {
            for (auto const& [name, gs] : extgstates.getDictAsMap()) {
                if (!gs.isDictionary()) continue;
                auto gsFonts = gs.getKey("/Font");
                if (gsFonts.isArray()) {
                    for (auto& font : gsFonts.getArrayAsVector()) note(font);
                }
                auto smask = gs.getKey("/SMask");
                if (!smask.isDictionary()) continue;
                auto group = smask.getKey("/G");
                if (!group.isStream()) continue;
                if (group.isIndirect() && !seenForms.insert(group.getObjGen()).second) continue;
                collectResourceFonts(group.getDict().getKey("/Resources"), page, indirectUse,
                                     directUse, reachableIndirect, reachableDirect, directFonts,
                                     seenForms, depth + 1);
            }
        }
    } catch (...) {
        // A malformed graphics state must not hide page fonts.
    }
    auto walkNested = [&](char const* key) {
        try {
            auto dict = resources.getKey(key);
            if (!dict.isDictionary()) return;
            for (auto const& [name, item] : dict.getDictAsMap()) {
                if (!item.isStream()) continue;
                if (item.isIndirect() && !seenForms.insert(item.getObjGen()).second) continue;
                collectResourceFonts(item.getDict().getKey("/Resources"), page, indirectUse,
                                     directUse, reachableIndirect, reachableDirect, directFonts,
                                     seenForms, depth + 1);
            }
            // NOLINTNEXTLINE(bugprone-empty-catch) - malformed nested resources
        } catch (...) {
        }
    };
    walkNested("/XObject");
    walkNested("/Pattern");
}

void collectAppearanceFonts(QPDFObjectHandle const& appearance, int page,
                            std::map<QPDFObjGen, std::set<int>>& indirectUse,
                            std::map<std::string, std::set<int>>& directUse,
                            std::set<QPDFObjGen>& reachableIndirect,
                            std::set<std::string>& reachableDirect,
                            std::vector<QPDFObjectHandle>& directFonts,
                            std::set<QPDFObjGen>& seenForms, int depth) {
    if (depth > 8) return;
    if (appearance.isStream()) {
        seenForms.clear();
        collectResourceFonts(appearance.getDict().getKey("/Resources"), page, indirectUse,
                             directUse, reachableIndirect, reachableDirect, directFonts, seenForms,
                             0);
    } else if (appearance.isDictionary()) {
        for (auto const& [state, value] : appearance.getDictAsMap())
            collectAppearanceFonts(value, page, indirectUse, directUse, reachableIndirect,
                                   reachableDirect, directFonts, seenForms, depth + 1);
    }
}

std::string inspectFonts(QPDF& qpdf) {
    std::map<QPDFObjGen, std::set<int>> indirectUse;
    std::map<std::string, std::set<int>> directUse;
    std::set<QPDFObjGen> reachableIndirect;
    std::set<std::string> reachableDirect;
    std::vector<QPDFObjectHandle> directFonts;
    std::set<QPDFObjGen> seenForms;
    std::vector<QPDFPageObjectHelper> pages;
    try {
        pages = QPDFPageDocumentHelper{qpdf}.getAllPages();
        // NOLINTNEXTLINE(bugprone-empty-catch) - damaged page tree
    } catch (...) {
    }
    auto objects = qpdf.getAllObjects();
    for (size_t i = 0; i < pages.size(); ++i) {
        auto pageObj = pages[i].getObjectHandle();
        QPDFObjectHandle resources;
        try {
            resources = pages[i].getAttribute("/Resources", false);
        } catch (...) {
            resources = pageObj.getKey("/Resources");
        }
        seenForms.clear();
        collectResourceFonts(resources, static_cast<int>(i), indirectUse, directUse,
                             reachableIndirect, reachableDirect, directFonts, seenForms, 0);
        try {
            auto annots = pageObj.getKey("/Annots");
            if (!annots.isArray()) continue;
            for (auto& annot : annots.getArrayAsVector()) {
                if (!annot.isDictionary()) continue;
                auto ap = annot.getKey("/AP");
                if (!ap.isDictionary()) continue;
                for (auto const& [name, appearance] : ap.getDictAsMap())
                    collectAppearanceFonts(appearance, static_cast<int>(i), indirectUse, directUse,
                                           reachableIndirect, reachableDirect, directFonts,
                                           seenForms, 0);
            }
            // NOLINTNEXTLINE(bugprone-empty-catch) - malformed annotations
        } catch (...) {
        }
    }

    try {
        auto acroForm = qpdf.getRoot().getKey("/AcroForm");
        if (acroForm.isDictionary()) {
            seenForms.clear();
            collectResourceFonts(acroForm.getKey("/DR"), -1, indirectUse, directUse,
                                 reachableIndirect, reachableDirect, directFonts, seenForms, 0);
        }
        // NOLINTNEXTLINE(bugprone-empty-catch) - damaged AcroForm
    } catch (...) {
    }

    // Type 3 glyph procedures can reference their own resources, including
    // other Type 3 fonts. Repeat until the reachable set stops growing so
    // object order cannot hide a nested Type 3 font.
    std::set<QPDFObjGen> scannedType3Indirect;
    std::set<std::string> scannedType3Direct;
    for (;;) {
        size_t before = reachableIndirect.size() + reachableDirect.size();
        for (auto& object : objects) {
            if (!object.isIndirect() || !reachableIndirect.contains(object.getObjGen())) continue;
            auto subtype = object.getKey("/Subtype");
            if (!subtype.isName() || subtype.getName() != "/Type3") continue;
            if (!scannedType3Indirect.insert(object.getObjGen()).second) continue;
            seenForms.clear();
            auto const& p = indirectUse[object.getObjGen()];
            if (p.empty()) {
                collectResourceFonts(object.getKey("/Resources"), -1, indirectUse, directUse,
                                     reachableIndirect, reachableDirect, directFonts, seenForms, 0);
            } else {
                for (int page : p) {
                    collectResourceFonts(object.getKey("/Resources"), page, indirectUse, directUse,
                                         reachableIndirect, reachableDirect, directFonts, seenForms,
                                         0);
                }
            }
        }
        for (size_t directIndex = 0; directIndex < directFonts.size(); ++directIndex) {
            QPDFObjectHandle directFont = directFonts[directIndex];
            std::string key = directFont.unparse();
            if (!reachableDirect.contains(key)) continue;
            auto subtype = directFont.getKey("/Subtype");
            if (!subtype.isName() || subtype.getName() != "/Type3") continue;
            if (!scannedType3Direct.insert(key).second) continue;
            seenForms.clear();
            auto const& p = directUse[key];
            if (p.empty()) {
                collectResourceFonts(directFont.getKey("/Resources"), -1, indirectUse, directUse,
                                     reachableIndirect, reachableDirect, directFonts, seenForms, 0);
            } else {
                for (int page : p) {
                    collectResourceFonts(directFont.getKey("/Resources"), page, indirectUse,
                                         directUse, reachableIndirect, reachableDirect, directFonts,
                                         seenForms, 0);
                }
            }
        }
        if (reachableIndirect.size() + reachableDirect.size() == before) break;
    }

    std::vector<FontInventoryEntry> fonts;
    std::set<QPDFObjGen> seenFonts;
    std::set<std::string> seenDirect;
    auto eligible = [](QPDFObjectHandle const& object) {
        auto dict = object.isStream() ? object.getDict() : object;
        if (!dict.isDictionary()) return false;
        auto type = dict.getKey("/Type");
        auto subtype = dict.getKey("/Subtype");
        bool fontType = type.isName() && type.getName() == "/Font";
        bool fontSubtype =
            subtype.isName() && (subtype.getName() == "/Type0" || subtype.getName() == "/Type1" ||
                                 subtype.getName() == "/MMType1" ||
                                 subtype.getName() == "/TrueType" || subtype.getName() == "/Type3");
        // Some producers omit /Type on font dictionaries. A font subtype plus
        // /BaseFont is enough to identify them without inventing non-font entries.
        if (!fontType && !(fontSubtype && dict.hasKey("/BaseFont"))) return false;
        // CID descendants are part of their Type 0 parent; reporting both would
        // duplicate the same program (or its absence).
        return !subtype.isName() ||
               (subtype.getName() != "/CIDFontType0" && subtype.getName() != "/CIDFontType2");
    };
    for (auto& object : objects) {
        if (!object.isIndirect() || !eligible(object)) continue;
        auto objgen = object.getObjGen();
        if (!reachableIndirect.contains(objgen)) continue;
        if (!seenFonts.insert(objgen).second) continue;
        FontInventoryEntry entry{object, objgen, {}, {}};
        if (auto it = indirectUse.find(objgen); it != indirectUse.end()) entry.pages = it->second;
        fonts.push_back(std::move(entry));
    }
    // Direct font dictionaries never appear in getAllObjects(). They are
    // collected during the resource walk and reported here.
    for (auto const& object : directFonts) {
        if (!eligible(object)) continue;
        std::string key;
        try {
            key = object.unparse();
        } catch (...) {
            key = object.getKey("/BaseFont").isName() ? object.getKey("/BaseFont").getName()
                                                      : "direct-font";
        }
        if (!seenDirect.insert(key).second) continue;
        FontInventoryEntry entry{object, {}, key, {}};
        if (auto it = directUse.find(key); it != directUse.end()) entry.pages = it->second;
        fonts.push_back(std::move(entry));
    }

    std::string json;
    json.reserve(fonts.size() * 160 + 2);
    json += '[';
    bool first = true;
    for (auto const& entry : fonts) {
        auto& font = entry.font;
        auto base = font.getKey("/BaseFont");
        auto subtype = font.getKey("/Subtype");
        auto encoding = font.getKey("/Encoding");
        auto descriptor = font.getKey("/FontDescriptor");
        auto descendants = font.getKey("/DescendantFonts");
        bool cid = descendants.isArray() && descendants.getArrayNItems() > 0 &&
                   descendants.getArrayItem(0).isDictionary();
        auto target = cid ? descendants.getArrayItem(0) : font;
        auto targetDescriptor = target.getKey("/FontDescriptor");
        auto readableProgram = [](QPDFObjectHandle const& desc) {
            if (!desc.isDictionary()) return false;
            for (char const* key : {"/FontFile", "/FontFile2", "/FontFile3"}) {
                auto value = desc.getKey(key);
                if (!value.isStream()) continue;
                try {
                    auto data = value.getRawStreamData();
                    if (data && data->getSize() > 0) return true;
                } catch (...) {
                    // A descriptor pointing at an undecodable stream is not embedded.
                }
            }
            return false;
        };
        bool hasProgram = readableProgram(descriptor) || readableProgram(targetDescriptor);
        auto toUnicode = font.getKey("/ToUnicode");
        bool hasToUnicode = false;
        if (toUnicode.isStream()) {
            try {
                auto data = toUnicode.getStreamData(qpdf_dl_generalized);
                hasToUnicode = data && data->getSize() > 0;
            } catch (...) {
            }
        }
        std::string encodingName;
        if (encoding.isName()) {
            encodingName = encoding.getName();
        } else if (encoding.isDictionary()) {
            auto baseEncoding = encoding.getKey("/BaseEncoding");
            encodingName = baseEncoding.isName() ? baseEncoding.getName() : "custom";
        }
        std::string cidToGid;
        auto gidMap = target.getKey("/CIDToGIDMap");
        if (gidMap.isName()) {
            cidToGid = gidMap.getName();
        } else if (!gidMap.isNull()) {
            cidToGid = "stream";
        }
        if (!first) json += ',';
        first = false;
        json += "{\"object\":\"";
        if (entry.objgen.getObj() != 0) {
            json +=
                std::to_string(entry.objgen.getObj()) + " " + std::to_string(entry.objgen.getGen());
        }
        json += "\",\"baseFont\":\"";
        json += jsonEscape(latin1ToUtf8(base.isName() ? stripPdfNamePrefix(base.getName()) : ""));
        json += "\",\"subtype\":\"";
        json += jsonEscape(subtype.isName() ? stripPdfNamePrefix(subtype.getName()) : "");
        json += "\",\"encoding\":\"";
        json += jsonEscape(latin1ToUtf8(encodingName.empty() || encodingName.front() != '/'
                                            ? encodingName
                                            : stripPdfNamePrefix(encodingName)));
        json += "\",\"descriptor\":";
        json += boolJson(descriptor.isDictionary() || targetDescriptor.isDictionary());
        json += ",\"program\":";
        json += boolJson(hasProgram);
        json += ",\"cid\":";
        json += boolJson(cid);
        json += ",\"toUnicode\":";
        json += boolJson(hasToUnicode);
        json += ",\"cidToGid\":\"";
        json += jsonEscape(
            cidToGid.empty() || cidToGid.front() != '/' ? cidToGid : stripPdfNamePrefix(cidToGid));
        json += "\",\"pages\":\"";
        bool firstPage = true;
        for (auto it = entry.pages.begin(); it != entry.pages.end();) {
            int start = *it;
            int end = start;
            auto next = std::next(it);
            while (next != entry.pages.end() && *next == end + 1) {
                end = *next;
                ++next;
            }
            if (!firstPage) json += ',';
            firstPage = false;
            json += std::to_string(start);
            if (end != start) json += "-" + std::to_string(end);
            it = next;
        }
        json += "\"}";
    }
    json += ']';
    return json;
}

}  // namespace

extern "C" {

JPDFIUM_EXPORT int32_t jpdfium_qpdf_inspect_fonts(const uint8_t* input, int64_t inputLen,
                                                  char** json) {
    if (!input || inputLen <= 0 || !json) return -1;
    *json = nullptr;
    try {
        auto qpdf = QPDF::create();
        qpdf->processMemoryFile("font-in", reinterpret_cast<const char*>(input),
                                static_cast<size_t>(inputLen));
        auto result = inspectFonts(*qpdf);
        *json = strdup(result.c_str());
        return *json ? 0 : -1;
    } catch (...) {
        return -1;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_inspect_fonts_file(const char* in_path, char** json) {
    if (!in_path || !*in_path || !json) return -1;
    *json = nullptr;
    try {
        auto qpdf = QPDF::create();
        qpdf->processFile(in_path);
        auto result = inspectFonts(*qpdf);
        *json = strdup(result.c_str());
        return *json ? 0 : -1;
    } catch (...) {
        return -1;
    }
}

namespace {

// Substring presence for ASCII markers inside decoded XMP bytes.
bool xmpContains(std::string_view hay, char const* needle) {
    return std::search(hay.begin(), hay.end(), needle, needle + std::strlen(needle)) != hay.end();
}

}  // namespace

JPDFIUM_EXPORT int32_t jpdfium_qpdf_pdfa_part(const uint8_t* input, int64_t inputLen,
                                              int32_t* outPart) {
    if (!input || inputLen <= 0 || !outPart) return -1;
    *outPart = -1;
    try {
        auto qpdf = QPDF::create();
        qpdf->processMemoryFile("pdfa-part-in", reinterpret_cast<const char*>(input),
                                static_cast<size_t>(inputLen));
        auto metadata = qpdf->getRoot().getKey("/Metadata");
        if (!metadata.isStream()) return 0;
        auto data = metadata.getStreamData(qpdf_dl_generalized);
        if (!data || !data->getSize()) return 0;
        std::string_view xmp(reinterpret_cast<char const*>(data->getBuffer()), data->getSize());
        // Claim markers mirror the JVM-side PDFA_MARKERS: an actual
        // pdfaid:part/conformance claim, not the generic XMP schema
        // description every Adobe XMP block embeds.
        bool claim = xmpContains(xmp, "pdfaid:part>") || xmpContains(xmp, "pdfaid:part=\"") ||
                     xmpContains(xmp, "pdfaid:conformance>") ||
                     xmpContains(xmp, "pdfaid:conformance=\"") || xmpContains(xmp, "GTS_PDFA1");
        if (!claim) return 0;
        bool part1 = xmpContains(xmp, "pdfaid:part>1<") || xmpContains(xmp, "pdfaid:part=\"1\"") ||
                     xmpContains(xmp, "GTS_PDFA1");
        *outPart = part1 ? 1 : 2;
        return 0;
    } catch (...) {
        // Unparseable input: the claim is unknown, not absent.
        return -1;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_optimize_ex(const uint8_t* input, int64_t inputLen,
                                                uint8_t** output, int64_t* outputLen, int32_t flags,
                                                int32_t compressionLevel, int32_t objectStreamMode,
                                                int32_t streamDataMode, int32_t decodeLevel,
                                                int32_t jpegQuality) {
    try {
        if (!input || inputLen <= 0 || !output || !outputLen) return -1;
        *output = nullptr;
        *outputLen = 0;

        OptimizeOptions options;
        options.flags = flags;
        options.compressionLevel = compressionLevel;
        options.objectStreamMode = objectStreamMode;
        options.streamDataMode = streamDataMode;
        options.decodeLevel = decodeLevel;
        options.jpegQuality = jpegQuality;

        auto result = optimize({input, static_cast<size_t>(inputLen)}, options);
        if (!result.ok()) {
            std::fprintf(stderr, "jpdfium qpdf optimize: %s\n", result.error.c_str());
            return -1;
        }

        auto& buf = result.buffer;
        *outputLen = static_cast<int64_t>(buf->getSize());
        *output = static_cast<uint8_t*>(malloc(static_cast<size_t>(*outputLen)));
        if (!*output) {
            *outputLen = 0;
            return -1;
        }
        std::memcpy(*output, buf->getBuffer(), static_cast<size_t>(*outputLen));
        return 0;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

// Negative flags select existingOnly (-1); non-negative bit 0 selects onlyMissing (1) vs all (0).
static int32_t embedMode(int32_t flags) {
    if (flags < 0) return -1;
    return (flags & 1) != 0 ? 1 : 0;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_embed_fonts(const uint8_t* input, int64_t inputLen,
                                                int32_t count, const char* const* names,
                                                const uint8_t* const* fonts,
                                                const int64_t* fontLens, int32_t flags,
                                                uint8_t** output, int64_t* outputLen) {
    try {
        if (!input || inputLen <= 0 || count <= 0 || !names || !fonts || !fontLens || !output ||
            !outputLen) {
            return -1;
        }
        *output = nullptr;
        *outputLen = 0;
        std::vector<FontSource> sources;
        for (int32_t i = 0; i < count; ++i) {
            if (!names[i] || !*names[i] || !fonts[i] || fontLens[i] <= 0) return -1;
            sources.push_back({names[i], {fonts[i], static_cast<size_t>(fontLens[i])}});
        }
        const bool stripSignatures = flags >= 0 && (flags & 2) != 0;
        auto result = embedFonts(
            [&](QPDF& qpdf) {
                qpdf.processMemoryFile("font-in", reinterpret_cast<const char*>(input),
                                       static_cast<size_t>(inputLen));
            },
            sources, embedMode(flags), nullptr, stripSignatures);
        if (result.rc != 0) {
            std::fprintf(stderr, "jpdfium qpdf embed fonts: %s\n", result.error.c_str());
            return result.rc;
        }
        *outputLen = static_cast<int64_t>(result.buffer->getSize());
        *output = static_cast<uint8_t*>(malloc(static_cast<size_t>(*outputLen)));
        if (!*output) {
            *outputLen = 0;
            return -1;
        }
        std::memcpy(*output, result.buffer->getBuffer(), static_cast<size_t>(*outputLen));
        return 0;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_embed_fonts_file(const char* in_path, const char* out_path,
                                                     int32_t count, const char* const* names,
                                                     const uint8_t* const* fonts,
                                                     const int64_t* fontLens, int32_t flags) {
    try {
        if (!in_path || !out_path || count <= 0 || !names || !fonts || !fontLens) return -1;
        std::vector<FontSource> sources;
        for (int32_t i = 0; i < count; ++i) {
            if (!names[i] || !*names[i] || !fonts[i] || fontLens[i] <= 0) return -1;
            sources.push_back({names[i], {fonts[i], static_cast<size_t>(fontLens[i])}});
        }
        FILE* out = createOutputFile(out_path);
        if (!out) return -1;
        const bool stripSignatures = flags >= 0 && (flags & 2) != 0;
        auto result = embedFonts([&](QPDF& qpdf) { qpdf.processFile(in_path); }, sources,
                                 embedMode(flags), out, stripSignatures);
        const bool closed = std::fclose(out) == 0;
        if (result.rc != 0) {
            std::fprintf(stderr, "jpdfium qpdf embed fonts file: %s\n", result.error.c_str());
            return result.rc;
        }
        return closed ? 0 : -1;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_subset_fonts(const uint8_t* input, int64_t inputLen,
                                                 int32_t subsetTagged, uint8_t** output,
                                                 int64_t* outputLen, int32_t* fontsSubset) {
    if (!input || inputLen <= 0 || !output || !outputLen || !fontsSubset) return -1;
    *output = nullptr;
    *outputLen = 0;
    *fontsSubset = 0;
    try {
        auto qpdf = QPDF::create();
        qpdf->processMemoryFile("subset-in", reinterpret_cast<const char*>(input),
                                static_cast<size_t>(inputLen));
        int count = subsetEmbeddedFonts(*qpdf, subsetTagged != 0);
        *fontsSubset = count;
        if (count <= 0) return count == 0 ? 1 : -1;

        QPDFWriter writer{*qpdf};
        writer.setCompressStreams(true);
        writer.setDecodeLevel(qpdf_dl_none);
        writer.setNewlineBeforeEndstream(true);
        writer.setOutputMemory();
        WriterLock lock{9};
        writer.write();
        auto buf = writer.getBufferSharedPointer();
        if (!buf || buf->getSize() == 0) return -1;
        *outputLen = static_cast<int64_t>(buf->getSize());
        *output = static_cast<uint8_t*>(malloc(static_cast<size_t>(*outputLen)));
        if (!*output) {
            *outputLen = 0;
            return -1;
        }
        std::memcpy(*output, buf->getBuffer(), static_cast<size_t>(*outputLen));
        return 0;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_replace_font_stream(const uint8_t* input, int64_t inputLen,
                                                        const char* baseFont,
                                                        const uint8_t* fontData, int64_t fontLen,
                                                        uint8_t** output, int64_t* outputLen) {
    if (!baseFont || !*baseFont) return -1;
    const char* names[1] = {baseFont};
    const uint8_t* fonts[1] = {fontData};
    const int64_t lens[1] = {fontLen};
    return jpdfium_qpdf_embed_fonts(input, inputLen, 1, names, fonts, lens, 0, output, outputLen);
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_optimize(const uint8_t* input, int64_t inputLen,
                                             uint8_t** output, int64_t* outputLen, int32_t flags,
                                             int32_t compressionLevel, int32_t objectStreamMode,
                                             int32_t streamDataMode, int32_t decodeLevel) {
    return jpdfium_qpdf_optimize_ex(input, inputLen, output, outputLen, flags, compressionLevel,
                                    objectStreamMode, streamDataMode, decodeLevel, -1);
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_force_version_file(const char* in_path, const char* out_path,
                                                       const char* version) {
    try {
        return forceVersionFile(in_path, out_path, version);
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_force_version(const uint8_t* input, int64_t inputLen,
                                                  const char* version, uint8_t** output,
                                                  int64_t* outputLen) {
    if (!input || inputLen <= 0 || !version || !*version || !output || !outputLen) return -1;
    *output = nullptr;
    *outputLen = 0;
    try {
        auto pdf = QPDF::create();
        pdf->processMemoryFile("jpdfium-mem", reinterpret_cast<const char*>(input),
                               static_cast<size_t>(inputLen));
        pdf->getRoot().removeKey("/Version");
        QPDFWriter writer{*pdf};
        writer.setOutputMemory();
        writer.forcePDFVersion(version);
        WriterLock lock{-1};
        writer.write();
        auto buf = writer.getBufferSharedPointer();
        if (!buf || buf->getSize() == 0) return -1;
        *outputLen = static_cast<int64_t>(buf->getSize());
        *output = static_cast<uint8_t*>(std::malloc(static_cast<size_t>(*outputLen)));
        if (!*output) {
            *outputLen = 0;
            return -1;
        }
        std::memcpy(*output, buf->getBuffer(), static_cast<size_t>(*outputLen));
        return 0;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_inspect(const uint8_t* input, int64_t inputLen,
                                            const char* password, char** json) {
    if (!input || inputLen <= 0 || !json) return -1;
    *json = nullptr;
    try {
        std::string result = inspectPdf(input, inputLen, password);
        *json = strdup(result.c_str());
        return *json ? 0 : -1;
    } catch (...) {
        return -1;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_inspect_file(const char* in_path, const char* password,
                                                 char** json) {
    if (!in_path || !*in_path || !json) return -1;
    *json = nullptr;
    try {
        std::string result = inspectPdfFile(in_path, password);
        *json = strdup(result.c_str());
        return *json ? 0 : -1;
    } catch (...) {
        return -1;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_set_docinfo(const uint8_t* input, int64_t inputLen,
                                                const char* const* keys, const char* const* values,
                                                int32_t count, const char* password,
                                                uint8_t** output, int64_t* outputLen) {
    if (!input || inputLen <= 0 || !output || !outputLen) return -1;
    *output = nullptr;
    *outputLen = 0;
    try {
        auto result =
            setDocInfo({input, static_cast<size_t>(inputLen)}, keys, values, count, password);
        if (!result.ok()) {
            std::fprintf(stderr, "jpdfium qpdf docinfo: %s\n", result.error.c_str());
            return -1;
        }
        auto& buffer = result.buffer;
        *outputLen = static_cast<int64_t>(buffer->getSize());
        *output = static_cast<uint8_t*>(malloc(static_cast<size_t>(*outputLen)));
        if (!*output) {
            *outputLen = 0;
            return -1;
        }
        std::memcpy(*output, buffer->getBuffer(), static_cast<size_t>(*outputLen));
        return 0;
    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_set_docinfo_file(const char* in_path, const char* out_path,
                                                     const char* const* keys,
                                                     const char* const* values, int32_t count,
                                                     const char* password) {
    return setDocInfoFile(in_path, out_path, keys, values, count, password);
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_merge(const uint8_t* const* inputs, const int64_t* inputLens,
                                          int32_t count, uint8_t** output, int64_t* outputLen) {
    try {
        if (!inputs || !inputLens || count <= 0 || !output || !outputLen) return -1;
        *output = nullptr;
        *outputLen = 0;

        auto result = mergePdfs(inputs, inputLens, count);
        if (!result.ok()) {
            std::fprintf(stderr, "jpdfium qpdf merge: %s\n", result.error.c_str());
            return -1;
        }

        auto& buf = result.buffer;
        *outputLen = static_cast<int64_t>(buf->getSize());
        *output = static_cast<uint8_t*>(malloc(static_cast<size_t>(*outputLen)));
        if (!*output) {
            *outputLen = 0;
            return -1;
        }
        std::memcpy(*output, buf->getBuffer(), static_cast<size_t>(*outputLen));
        return 0;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

// File-backed optimize: parses from disk and writes straight to disk. No
// document-sized buffer exists on either side, so peak Java heap is
// independent of document size - the byte[] variant necessarily holds both the
// input and the output simultaneously.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_optimize_ex_file(const char* in_path, const char* out_path,
                                                     int32_t flags, int32_t compressionLevel,
                                                     int32_t objectStreamMode,
                                                     int32_t streamDataMode, int32_t decodeLevel,
                                                     int32_t jpegQuality) {
    if (!in_path || !*in_path || !out_path || !*out_path) return -1;
    try {
        OptimizeOptions options;
        options.flags = flags;
        options.compressionLevel = compressionLevel;
        options.objectStreamMode = objectStreamMode;
        options.streamDataMode = streamDataMode;
        options.decodeLevel = decodeLevel;
        options.jpegQuality = jpegQuality;

        auto qpdf = QPDF::create();
        qpdf->processFile(in_path);
        return writeToFile(qpdf, out_path, options);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "jpdfium qpdf optimize file: %s\n", e.what());
        return -1;
    } catch (...) {
        std::fprintf(stderr, "jpdfium qpdf optimize file: unknown error\n");
        return -1;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_optimize_file(const char* in_path, const char* out_path,
                                                  int32_t flags, int32_t objectStreamMode,
                                                  int32_t streamDataMode, int32_t decodeLevel) {
    return jpdfium_qpdf_optimize_ex_file(in_path, out_path, flags, -1, objectStreamMode,
                                         streamDataMode, decodeLevel, -1);
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_merge_files(const char* const* paths, int32_t count,
                                                const char* out_path) {
    if (!paths || count <= 0 || !out_path) return -1;
    try {
        std::vector<std::shared_ptr<QPDF>> sources;
        sources.reserve(static_cast<size_t>(count));
        std::vector<PageSelection> selections;

        for (int32_t i = 0; i < count; ++i) {
            const char* path = paths[i];
            if (!path || !*path) continue;

            auto src = QPDF::create();
            src->processFile(path);
            sources.push_back(src);
            selections.push_back({src.get(), allPageIndices(*src)});
        }
        if (sources.empty()) {
            std::fprintf(stderr, "jpdfium qpdf merge files: no readable inputs\n");
            return -1;
        }
        auto& dest = sources.front();
        assemblePages(*dest, selections, true);

        FILE* out = createOutputFile(out_path);
        if (!out) {
            std::fprintf(stderr, "jpdfium qpdf file: cannot open output %s\n", out_path);
            return -1;
        }
        // QPDFWriter assumes ownership of the FILE* only once setOutputFile
        // returns; if the constructor or setOutputFile throws first, close it
        // here so a failed write does not leak the descriptor.
        bool writerOwnsFile = false;
        try {
            QPDFWriter w{*dest};
            w.setOutputFile("jpdfium-out", out, true);
            writerOwnsFile = true;
            configureAssembledWriter(w);
            WriterLock lock{-1};
            w.write();
            return 0;
        } catch (...) {
            if (!writerOwnsFile) std::fclose(out);
            throw;
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "jpdfium qpdf merge files: %s\n", e.what());
        return -1;
    } catch (...) {
        // Never let a non-std exception escape an extern "C" boundary.
        std::fprintf(stderr, "jpdfium qpdf merge files: unknown error\n");
        return -1;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_extract_pages_file(const char* in_path,
                                                       const int32_t* pageIndices,
                                                       int32_t pageCount, const char* out_path) {
    if (!in_path || !pageIndices || pageCount <= 0 || !out_path) return -1;
    try {
        auto dest = QPDF::create();
        dest->processFile(in_path);
        assemblePages(*dest,
                      {{dest.get(), std::vector<int32_t>(pageIndices, pageIndices + pageCount)}});

        FILE* out = createOutputFile(out_path);
        if (!out) {
            std::fprintf(stderr, "jpdfium qpdf file: cannot open output %s\n", out_path);
            return -1;
        }
        // QPDFWriter assumes ownership of the FILE* only once setOutputFile
        // returns; if the constructor or setOutputFile throws first, close it
        // here so a failed write does not leak the descriptor.
        bool writerOwnsFile = false;
        try {
            QPDFWriter w{*dest};
            w.setOutputFile("jpdfium-out", out, true);
            writerOwnsFile = true;
            configureAssembledWriter(w);
            WriterLock lock{-1};
            w.write();
            return 0;
        } catch (...) {
            if (!writerOwnsFile) std::fclose(out);
            throw;
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "jpdfium qpdf extract file: %s\n", e.what());
        return -1;
    } catch (...) {
        // Never let a non-std exception escape an extern "C" boundary.
        std::fprintf(stderr, "jpdfium qpdf extract file: unknown error\n");
        return -1;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_extract_ranges_files(const char* in_path,
                                                         const int32_t* firstPages,
                                                         const int32_t* lastPages,
                                                         int32_t rangeCount,
                                                         const char* const* out_paths) {
    if (!in_path || !firstPages || !lastPages || rangeCount <= 0 || !out_paths) return -1;
    std::shared_ptr<QPDF> src;
    try {
        src = QPDF::create();
        src->processFile(in_path);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "jpdfium qpdf extract ranges: %s\n", e.what());
        return -1;
    } catch (...) {
        std::fprintf(stderr, "jpdfium qpdf extract ranges: unknown error\n");
        return -1;
    }
    int32_t written = 0;
    try {
        std::vector<QPDFObjectHandle> srcPages = src->getAllPages();
        RangeSource source{*src, srcPages, QPDFAcroFormDocumentHelper{*src},
                           QPDFPageLabelDocumentHelper{*src}};
        for (; written < rangeCount; ++written) {
            if (!out_paths[written] || writeRange(source, firstPages[written], lastPages[written],
                                                  out_paths[written]) != 0) {
                break;
            }
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "jpdfium qpdf extract ranges: %s\n", e.what());
    } catch (...) {
        std::fprintf(stderr, "jpdfium qpdf extract ranges: unknown error\n");
    }
    return written;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_extract_pages(const uint8_t* input, int64_t inputLen,
                                                  const int32_t* pageIndices, int32_t pageCount,
                                                  uint8_t** output, int64_t* outputLen) {
    try {
        if (!input || inputLen <= 0 || !pageIndices || pageCount <= 0 || !output || !outputLen)
            return -1;
        *output = nullptr;
        *outputLen = 0;

        auto result = extractPages({input, static_cast<size_t>(inputLen)}, pageIndices, pageCount);
        if (!result.ok()) {
            std::fprintf(stderr, "jpdfium qpdf extract: %s\n", result.error.c_str());
            return -1;
        }

        auto& buf = result.buffer;
        *outputLen = static_cast<int64_t>(buf->getSize());
        *output = static_cast<uint8_t*>(malloc(static_cast<size_t>(*outputLen)));
        if (!*output) {
            *outputLen = 0;
            return -1;
        }
        std::memcpy(*output, buf->getBuffer(), static_cast<size_t>(*outputLen));
        return 0;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_encrypt(const uint8_t* input, int64_t inputLen,
                                            const char* userPassword, const char* ownerPassword,
                                            int32_t permissions, int32_t keyLength,
                                            uint8_t** output, int64_t* outputLen) {
    try {
        if (!input || inputLen <= 0 || !output || !outputLen) return -1;
        *output = nullptr;
        *outputLen = 0;

        auto result = encryptPdf({input, static_cast<size_t>(inputLen)}, userPassword,
                                 ownerPassword, permissions, keyLength);
        if (!result.ok()) {
            std::fprintf(stderr, "jpdfium qpdf encrypt: %s\n", result.error.c_str());
            return -1;
        }

        auto& buf = result.buffer;
        *outputLen = static_cast<int64_t>(buf->getSize());
        *output = static_cast<uint8_t*>(malloc(static_cast<size_t>(*outputLen)));
        if (!*output) {
            *outputLen = 0;
            return -1;
        }
        std::memcpy(*output, buf->getBuffer(), static_cast<size_t>(*outputLen));
        return 0;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_decrypt(const uint8_t* input, int64_t inputLen,
                                            const char* password, uint8_t** output,
                                            int64_t* outputLen) {
    try {
        if (!input || inputLen <= 0 || !output || !outputLen) return -1;
        *output = nullptr;
        *outputLen = 0;

        auto result = decryptPdf({input, static_cast<size_t>(inputLen)}, password);
        if (!result.ok()) {
            std::fprintf(stderr, "jpdfium qpdf decrypt: %s\n", result.error.c_str());
            return -1;
        }

        auto& buf = result.buffer;
        *outputLen = static_cast<int64_t>(buf->getSize());
        *output = static_cast<uint8_t*>(malloc(static_cast<size_t>(*outputLen)));
        if (!*output) {
            *outputLen = 0;
            return -1;
        }
        std::memcpy(*output, buf->getBuffer(), static_cast<size_t>(*outputLen));
        return 0;

    } catch (...) {
        return JPDFIUM_ERR_NATIVE;
    }
}

static void applyEncryption(QPDFWriter& w, const char* userPassword, const char* ownerPassword,
                            int32_t permissions, int32_t keyLength) {
    std::string userPass = userPassword ? userPassword : "";
    std::string ownerPass = ownerPassword ? ownerPassword : userPass;
    bool allowPrint =
        (permissions & JPDFIUM_PERM_PRINT_HIGH) || (permissions & JPDFIUM_PERM_PRINT_LOW);
    bool allowExtract = (permissions & JPDFIUM_PERM_EXTRACT) != 0;
    bool allowModify = (permissions & JPDFIUM_PERM_MODIFY) != 0;
    bool allowAccessibility = (permissions & JPDFIUM_PERM_ACCESSIBILITY) != 0;
    bool allowAssemble = (permissions & JPDFIUM_PERM_ASSEMBLE) != 0;
    bool allowAnnotate = (permissions & JPDFIUM_PERM_ANNOTATE) != 0;
    bool allowFillForms = (permissions & JPDFIUM_PERM_FILL_FORMS) != 0;
    qpdf_r3_print_e printMode = allowPrint ? qpdf_r3p_full : qpdf_r3p_none;
    if (keyLength == 256) {
        w.setR6EncryptionParameters(userPass.c_str(), ownerPass.c_str(), allowAccessibility,
                                    allowExtract, allowAssemble, allowAnnotate, allowFillForms,
                                    allowModify, printMode, true);
    } else {
        w.setR5EncryptionParameters(userPass.c_str(), ownerPass.c_str(), allowAccessibility,
                                    allowExtract, allowAssemble, allowAnnotate, allowFillForms,
                                    allowModify, printMode, true);
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_encrypt_file(const char* in_path, const char* out_path,
                                                 const char* userPassword,
                                                 const char* ownerPassword, int32_t permissions,
                                                 int32_t keyLength) {
    if (!in_path || !*in_path || !out_path || !*out_path) return -1;
    try {
        auto qpdf = QPDF::create();
        qpdf->processFile(in_path);
        FILE* out = createOutputFile(out_path);
        if (!out) return -1;
        bool writerOwnsFile = false;
        try {
            QPDFWriter w{*qpdf};
            w.setOutputFile("jpdfium-out", out, true);
            writerOwnsFile = true;
            applyEncryption(w, userPassword, ownerPassword, permissions, keyLength);
            WriterLock lock{-1};
            w.write();
            return 0;
        } catch (const std::exception& e) {
            std::fprintf(stderr, "jpdfium qpdf encrypt file: %s\n", e.what());
            if (!writerOwnsFile) std::fclose(out);
            return -1;
        } catch (...) {
            std::fprintf(stderr, "jpdfium qpdf encrypt file: unknown error\n");
            if (!writerOwnsFile) std::fclose(out);
            return -1;
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "jpdfium qpdf encrypt file: %s\n", e.what());
        return -1;
    } catch (...) {
        std::fprintf(stderr, "jpdfium qpdf encrypt file: unknown error\n");
        return -1;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_decrypt_file(const char* in_path, const char* out_path,
                                                 const char* password) {
    if (!in_path || !*in_path || !out_path || !*out_path) return -1;
    try {
        auto qpdf = QPDF::create();
        if (password && *password) {
            qpdf->processFile(in_path, password);
        } else {
            qpdf->processFile(in_path);
        }
        FILE* out = createOutputFile(out_path);
        if (!out) return -1;
        bool writerOwnsFile = false;
        try {
            QPDFWriter w{*qpdf};
            // See decryptPdf: QPDFWriter preserves the source encryption unless
            // it is told not to, so without this the output would still carry
            // /Encrypt and the caller would be told the decryption succeeded.
            w.setPreserveEncryption(false);
            w.setOutputFile("jpdfium-out", out, true);
            writerOwnsFile = true;
            WriterLock lock{-1};
            w.write();
            return 0;
        } catch (const std::exception& e) {
            std::fprintf(stderr, "jpdfium qpdf decrypt file: %s\n", e.what());
            if (!writerOwnsFile) std::fclose(out);
            return -1;
        } catch (...) {
            std::fprintf(stderr, "jpdfium qpdf decrypt file: unknown error\n");
            if (!writerOwnsFile) std::fclose(out);
            return -1;
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "jpdfium qpdf decrypt file: %s\n", e.what());
        return -1;
    } catch (...) {
        std::fprintf(stderr, "jpdfium qpdf decrypt file: unknown error\n");
        return -1;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_copy_encryption_file(const char* in_path, const char* out_path,
                                                         const char* source_path,
                                                         const char* password) {
    if (!in_path || !*in_path || !out_path || !*out_path || !source_path || !*source_path ||
        !password) {
        return -1;
    }
    try {
        // Open the encrypted source with whichever password the caller knows.
        // The source document is only read for its encryption dictionary, so it
        // never has to be written back out.
        //
        // Pre-256-bit encryption imposes single-byte PDFDocEncoding passwords
        // while the caller supplies UTF-8, and QPDF::processFile performs no
        // conversion, so walk the same alternative encodings that QPDFJob tries
        // for the command line. Without this an AES-128 source protected with a
        // password that needs a second encoding would refuse a password that
        // the equivalent qpdf command line accepts.
        std::vector<std::string> candidates = QUtil::possible_repaired_encodings(password);
        if (candidates.size() > 1) {
            // Report the supplied password's own failure if every form fails.
            candidates.push_back(password);
        }
        std::shared_ptr<QPDF> source;
        for (auto iter = candidates.begin(); iter != candidates.end(); ++iter) {
            auto attempt = QPDF::create();
            try {
                attempt->processFile(source_path, iter->c_str());
                source = std::move(attempt);
                break;
            } catch (const QPDFExc&) {
                if (iter + 1 == candidates.end()) throw;
            }
        }
        if (!source) return -1;
        // A plaintext source carries no protection to copy. Refusing here keeps
        // a caller from publishing an unprotected file and believing it is
        // protected.
        if (!source->isEncrypted()) return -1;

        auto dest = QPDF::create();
        dest->processFile(in_path);
        // The working input must already be unencrypted: copying protection onto
        // an encrypted input would silently replace its existing protection.
        if (dest->isEncrypted()) return -1;

        FILE* out = createOutputFile(out_path);
        if (!out) return -1;
        bool writerOwnsFile = false;
        try {
            QPDFWriter w{*dest};
            w.setOutputFile("jpdfium-out", out, true);
            writerOwnsFile = true;
            // Verbatim copy of the source's O/U keys, permissions and revision:
            // the second password is retained without ever being known here, and
            // no fresh key is generated (callers wanting a new key use
            // jpdfium_qpdf_encrypt_file instead).
            w.copyEncryptionParameters(*source);
            w.setCompressStreams(false);
            w.setDecodeLevel(qpdf_dl_none);
            WriterLock lock{-1};
            w.write();
            return 0;
        } catch (const std::exception& e) {
            std::fprintf(stderr, "jpdfium qpdf copy encryption file: %s\n", e.what());
            if (!writerOwnsFile) std::fclose(out);
            return -1;
        } catch (...) {
            std::fprintf(stderr, "jpdfium qpdf copy encryption file: unknown error\n");
            if (!writerOwnsFile) std::fclose(out);
            return -1;
        }
    } catch (const std::exception& e) {
        // Wrong password, unreadable source or a malformed input all land here.
        std::fprintf(stderr, "jpdfium qpdf copy encryption file: %s\n", e.what());
        return -1;
    } catch (...) {
        std::fprintf(stderr, "jpdfium qpdf copy encryption file: unknown error\n");
        return -1;
    }
}

}  // extern "C"

#else  // !JPDFIUM_HAS_QPDF

// Stub when qpdf is not linked: pass the bytes through unchanged or return error.
extern "C" {

JPDFIUM_EXPORT int32_t jpdfium_qpdf_optimize_ex(const uint8_t* input, int64_t inputLen,
                                                uint8_t** output, int64_t* outputLen, int32_t,
                                                int32_t, int32_t, int32_t, int32_t, int32_t) {
    if (!input || inputLen <= 0 || !output || !outputLen) return -1;
    *outputLen = inputLen;
    *output = static_cast<uint8_t*>(malloc(static_cast<size_t>(inputLen)));
    if (!*output) {
        *outputLen = 0;
        return -1;
    }
    memcpy(*output, input, static_cast<size_t>(inputLen));
    return 0;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_optimize(const uint8_t* input, int64_t inputLen,
                                             uint8_t** output, int64_t* outputLen, int32_t flags,
                                             int32_t compressionLevel, int32_t objectStreamMode,
                                             int32_t streamDataMode, int32_t decodeLevel) {
    return jpdfium_qpdf_optimize_ex(input, inputLen, output, outputLen, flags, compressionLevel,
                                    objectStreamMode, streamDataMode, decodeLevel, -1);
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_inspect(const uint8_t*, int64_t, const char*, char** json) {
    if (!json) return -1;
    *json = strdup("{\"status\":\"unavailable\",\"message\":\"qpdf not linked\",\"warnings\":[]}");
    return *json ? 0 : -1;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_set_docinfo(const uint8_t* input, int64_t inputLen,
                                                const char* const*, const char* const*, int32_t,
                                                const char*, uint8_t** output, int64_t* outputLen) {
    if (!input || inputLen <= 0 || !output || !outputLen) return -1;
    *outputLen = inputLen;
    *output = static_cast<uint8_t*>(malloc(static_cast<size_t>(inputLen)));
    if (!*output) {
        *outputLen = 0;
        return -1;
    }
    memcpy(*output, input, static_cast<size_t>(inputLen));
    return 0;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_set_docinfo_file(const char*, const char*, const char* const*,
                                                     const char* const*, int32_t, const char*) {
    return -1;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_merge(const uint8_t* const*, const int64_t*, int32_t,
                                          uint8_t** output, int64_t* outputLen) {
    if (output) *output = nullptr;
    if (outputLen) *outputLen = 0;
    return -1;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_extract_pages(const uint8_t*, int64_t, const int32_t*, int32_t,
                                                  uint8_t** output, int64_t* outputLen) {
    if (output) *output = nullptr;
    if (outputLen) *outputLen = 0;
    return -1;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_merge_files(const char* const*, int32_t, const char*) {
    return -1;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_optimize_ex_file(const char*, const char*, int32_t, int32_t,
                                                     int32_t, int32_t, int32_t, int32_t) {
    return -1;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_optimize_file(const char* in_path, const char* out_path,
                                                  int32_t flags, int32_t objectStreamMode,
                                                  int32_t streamDataMode, int32_t decodeLevel) {
    return jpdfium_qpdf_optimize_ex_file(in_path, out_path, flags, -1, objectStreamMode,
                                         streamDataMode, decodeLevel, -1);
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_extract_pages_file(const char*, const int32_t*, int32_t,
                                                       const char*) {
    return -1;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_extract_ranges_files(const char*, const int32_t*,
                                                         const int32_t*, int32_t,
                                                         const char* const*) {
    return -1;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_encrypt(const uint8_t*, int64_t, const char*, const char*,
                                            int32_t, int32_t, uint8_t** output,
                                            int64_t* outputLen) {
    if (output) *output = nullptr;
    if (outputLen) *outputLen = 0;
    return -1;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_decrypt(const uint8_t*, int64_t, const char*, uint8_t** output,
                                            int64_t* outputLen) {
    if (output) *output = nullptr;
    if (outputLen) *outputLen = 0;
    return -1;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_sanitize_file(const char*, const char*, int32_t) {
    return -1;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_encrypt_file(const char*, const char*, const char*, const char*,
                                                 int32_t, int32_t) {
    return -1;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_decrypt_file(const char*, const char*, const char*) {
    return -1;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_copy_encryption_file(const char*, const char*, const char*,
                                                         const char*) {
    return -1;
}

}  // extern "C"

#endif  // JPDFIUM_HAS_QPDF
