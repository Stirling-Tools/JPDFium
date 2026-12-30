// jpdfium_qpdf.cpp - In-process qpdf structural optimization (FFM, no CLI).
//
// jpdfium_qpdf_optimize drives the bundled qpdf library entirely in memory via
// its QPDF/QPDFWriter C++ API.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

#include "jpdfium.h"
#include "jpdfium_hash.h"

#ifdef JPDFIUM_HAS_QPDF

#include <ft2build.h>
#include <qpdf/Constants.h>
#include <qpdf/DLL.h>

#include <qpdf/Buffer.hh>
#include <qpdf/Pipeline.hh>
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

#ifdef JPDFIUM_HAS_LIBDEFLATE
#include <libdeflate.h>
#endif

#include "jpdfium_qpdf_writer_lock.h"
#include "jpdfium_rust.h"
#include "jpdfium_staging.h"
#include FT_FREETYPE_H
#include FT_ADVANCES_H
#include FT_FONT_FORMATS_H
#include FT_TRUETYPE_TABLES_H

namespace {

#include "adobe_glyph_names.inc"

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

// Build a canonical key for an image dictionary: resolve indirect scalar
// entries (such as PDFBox's indirect /Length N 0 R) so identical images copied
// from separate inputs hash identically, while preserving indirect object
// identities for streams and compound objects (such as /SMask or ICC profiles)
// and never recursing into cyclic structures.
std::string canonicalImageDict(QPDFObjectHandle const& dict) {
    std::string out;
    for (const std::string& key : dict.getKeys()) {
        // Skip /Length: QPDF strips /Length on streams copied from foreign
        // merge sources (regenerating it on write), and sameImage() compares
        // exact raw byte length and content.
        if (key == "/Length") continue;
        QPDFObjectHandle val = dict.getKey(key);
        std::string valStr;
        if (!val.isStream() && val.isIndirect() &&
            (val.isInteger() || val.isReal() || val.isName() || val.isBool() || val.isNull() ||
             val.isString())) {
            valStr = val.unparseResolved();
        } else {
            valStr = val.unparse();
        }
        // Length-prefix both decoded key names and serialized values so keys
        // containing '=' or ';' cannot collide across entry boundaries.
        out += std::to_string(key.size());
        out += ':';
        out += key;
        out += '=';
        out += std::to_string(valStr.size());
        out += ':';
        out += valStr;
        out += ';';
    }
    return out;
}

// Retains raw stream bytes only up to a fixed limit so a lying or absent
// /Length cannot force an oversized stream into memory before the check runs.
class BoundedRawStreamPipeline final : public Pipeline {
   public:
    explicit BoundedRawStreamPipeline(size_t limit)
        : Pipeline("jpdfium-bounded-raw", nullptr), limit_(limit) {}

    void write(unsigned char const* data, size_t len) override {
        if (overflow_) return;
        if (len > limit_ - buffer_.size()) {
            overflow_ = true;
            buffer_.clear();
            return;
        }
        buffer_.insert(buffer_.end(), data, data + len);
    }

    void finish() override {}

    bool overflow() const noexcept {
        return overflow_;
    }
    const std::vector<uint8_t>& data() const noexcept {
        return buffer_;
    }
    std::vector<uint8_t>& mutableData() noexcept {
        return buffer_;
    }

   private:
    size_t limit_;
    bool overflow_ = false;
    std::vector<uint8_t> buffer_;
};

// Hash a stream's dictionary and raw bytes so only bit-identical image
// XObjects are candidates for deduplication. The dictionary check catches
// images with identical pixels but different color spaces or decode arrays.
size_t imageFingerprint(QPDFObjectHandle& image, std::vector<uint8_t> const& rawBytes,
                        std::string& dict) {
    dict = canonicalImageDict(image.getDict());
    size_t hash = std::hash<std::string>{}(dict);
    if (!rawBytes.empty()) {
        uint64_t contentHash = jpdfium_hash::hash64(rawBytes.data(), rawBytes.size());
        hash ^=
            std::hash<uint64_t>{}(contentHash) + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
    }
    return hash;
}

bool sameImage(std::vector<uint8_t> const& leftBytes, QPDFObjectHandle& right,
               std::string const& dict) {
    if (canonicalImageDict(right.getDict()) != dict) return false;
    BoundedRawStreamPipeline rightPipe(leftBytes.size());
    bool filteringAttempted = false;
    if (!right.pipeStreamData(&rightPipe, &filteringAttempted, 0, qpdf_dl_none) ||
        rightPipe.overflow() || rightPipe.data().size() != leftBytes.size()) {
        return false;
    }
    return leftBytes.empty() ||
           std::memcmp(leftBytes.data(), rightPipe.data().data(), leftBytes.size()) == 0;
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
        page.forEachImage(
            true, [&seen, &canonical](QPDFObjectHandle& image, QPDFObjectHandle& xobjDict,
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
                auto imgDict = image.getDict();
                if (imgDict.hasKey("/Length")) {
                    auto declaredLength = imgDict.getKey("/Length");
                    if (!declaredLength.isInteger() ||
                        declaredLength.getIntValue() > kDedupeMaxStreamBytes) {
                        return;
                    }
                }
                BoundedRawStreamPipeline rawPipe(static_cast<size_t>(kDedupeMaxStreamBytes));
                bool filteringAttempted = false;
                if (!image.pipeStreamData(&rawPipe, &filteringAttempted, 0, qpdf_dl_none) ||
                    rawPipe.overflow()) {
                    return;
                }
                std::string dict;
                size_t fingerprint = imageFingerprint(image, rawPipe.data(), dict);
                auto& bucket = seen[fingerprint];
                QPDFObjectHandle replacement = image;
                for (auto& candidate : bucket) {
                    if (!sameImage(rawPipe.data(), candidate, dict)) continue;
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

int32_t applyDocumentOptions(QPDF& pdf, const OptimizeOptions& options) {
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
    if ((options.flags & JPDFIUM_QPDF_RECOMPRESS_FLATE) &&
        options.decodeLevel != static_cast<int32_t>(qpdf_dl_none)) {
        w.setRecompressFlate(true);
    }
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

#ifdef JPDFIUM_HAS_LIBDEFLATE
constexpr size_t kLibdeflateMaxRawStreamBytes = 16u * 1024u * 1024u;
constexpr size_t kLibdeflateMaxDecodedBytes = 64u * 1024u * 1024u;
constexpr size_t kLibdeflateMaxTotalInputBytes = 64u * 1024u * 1024u;
constexpr size_t kLibdeflateMaxTotalReplacedBytes = 64u * 1024u * 1024u;
constexpr size_t kLibdeflateMinUncompressedBytes = 128u;
constexpr size_t kLibdeflateParallelMinJobs = 8u;
constexpr size_t kLibdeflateParallelMinInputBytes = 128u * 1024u;
constexpr size_t kLibdeflateMaxThreads = 8u;

struct LibdeflateCompressorDeleter {
    void operator()(libdeflate_compressor* p) const noexcept {
        libdeflate_free_compressor(p);
    }
};

struct LibdeflateDecompressorDeleter {
    void operator()(libdeflate_decompressor* p) const noexcept {
        libdeflate_free_decompressor(p);
    }
};

// Recompress standalone /FlateDecode streams with statically linked
// libdeflate. /DecodeParms are preserved exactly and a replacement is only
// installed when strictly smaller than the original raw stream. The codec
// state is allocated for this call only (no thread_local retention), so idle
// memory is unaffected. Returns true only if every standalone Flate stream
// was handled, allowing QPDFWriter's zlib recompression to be disabled;
// otherwise any skipped stream falls back to zlib recompression. Cumulative
// replacement bytes are bounded to keep peak memory predictable.
// Collect indirect objects reachable from the trailer so unreferenced
// objects (which QPDFWriter drops unless preserve-unreferenced is requested)
// cannot consume the replacement budget or disable libdeflate for live streams.
std::vector<QPDFObjectHandle> collectReachableObjects(QPDF& pdf) {
    std::vector<QPDFObjectHandle> reachable;
    std::set<QPDFObjGen> visited;
    std::vector<QPDFObjectHandle> stack;
    stack.push_back(pdf.getTrailer());
    while (!stack.empty()) {
        QPDFObjectHandle cur = std::move(stack.back());
        stack.pop_back();
        if (cur.isIndirect()) {
            if (!visited.insert(cur.getObjGen()).second) continue;
            reachable.push_back(cur);
        }
        if (cur.isStream()) {
            stack.push_back(cur.getDict());
        } else if (cur.isDictionary()) {
            for (const auto& key : cur.getKeys()) {
                stack.push_back(cur.getKey(key));
            }
        } else if (cur.isArray()) {
            const int n = cur.getArrayNItems();
            for (int i = 0; i < n; ++i) {
                stack.push_back(cur.getArrayItem(i));
            }
        }
    }
    return reachable;
}

// Recompress standalone /FlateDecode streams (when |recompressFlate| is true)
// and compress eligible uncompressed streams (when |compressUncompressed| is
// true) using statically linked libdeflate. Eligible stream payloads are
// extracted on the caller thread, compressed in parallel across a bounded
// worker pool when the workload justifies threading, and committed
// deterministically on the caller thread. /DecodeParms are preserved intact
// and a replacement is installed only when strictly smaller than the input.
// Returns true only when |recompressFlate| is true and every standalone Flate
// stream was handled, allowing QPDFWriter's zlib recompression to be disabled.
bool processFlateStreamsLibdeflate(QPDF& pdf, int32_t level, bool preserveUnreferenced,
                                   bool recompressFlate, bool compressUncompressed) {
    if (pdf.isEncrypted()) return false;
    if (!recompressFlate && !compressUncompressed) return false;
    const int32_t clamped = level <= 0 ? 6 : (level > 9 ? 9 : level);
    const int deflateLevel = static_cast<int>(clamped);
    using CompressorPtr = std::unique_ptr<libdeflate_compressor, LibdeflateCompressorDeleter>;
    using DecompressorPtr = std::unique_ptr<libdeflate_decompressor, LibdeflateDecompressorDeleter>;

    struct StreamJob {
        QPDFObjectHandle stream;
        QPDFObjectHandle decodeParms;
        std::vector<uint8_t> raw;
        std::string compressed;
        size_t origSize = 0;
        bool isFlate = false;
        bool replace = false;
        bool needsRetry = false;
    };

    std::vector<StreamJob> jobs;
    size_t totalInputBytes = 0;
    bool flateAllHandled = recompressFlate;

    std::vector<QPDFObjectHandle> objects =
        preserveUnreferenced ? pdf.getAllObjects() : collectReachableObjects(pdf);
    for (auto& stream : objects) {
        if (!stream.isStream()) continue;
        auto dict = stream.getDict();
        QPDFObjectHandle filter = dict.getKey("/Filter");

        bool isFlate = false;
        if (filter.isNull()) {
            if (!compressUncompressed) continue;
            // Never compress external file streams, metadata streams (PDF/A
            // and PDF/X require uncompressed /Metadata), or structural XRef/
            // ObjStm streams.
            if (dict.hasKey("/F") || dict.hasKey("/DecodeParms")) continue;
            QPDFObjectHandle type = dict.getKey("/Type");
            if (type.isName()) {
                const std::string& typeName = type.getName();
                if (typeName == "/Metadata" || typeName == "/XRef" || typeName == "/ObjStm") {
                    continue;
                }
            }
            QPDFObjectHandle length = dict.getKey("/Length");
            if (!length.isInteger()) continue;
            const long long declaredLength = length.getIntValue();
            if (declaredLength < static_cast<long long>(kLibdeflateMinUncompressedBytes) ||
                declaredLength > static_cast<long long>(kLibdeflateMaxRawStreamBytes)) {
                continue;
            }
        } else if (filter.isArray()) {
            if (!recompressFlate) continue;
            for (const auto& item : filter.getArrayAsVector()) {
                if (item.isName()) {
                    const std::string& name = item.getName();
                    if (name == "/FlateDecode" || name == "/Fl") {
                        return false;
                    }
                }
            }
            continue;
        } else if (filter.isName()) {
            if (!recompressFlate) continue;
            const std::string& filterName = filter.getName();
            if (filterName == "/Fl") return false;
            if (filterName != "/FlateDecode") continue;
            QPDFObjectHandle length = dict.getKey("/Length");
            if (!length.isInteger()) return false;
            const long long declaredLength = length.getIntValue();
            if (declaredLength <= 0 ||
                declaredLength > static_cast<long long>(kLibdeflateMaxRawStreamBytes)) {
                return false;
            }
            isFlate = true;
        } else {
            continue;
        }

        BoundedRawStreamPipeline rawPipe(kLibdeflateMaxRawStreamBytes);
        bool filteringAttempted = false;
        if (!stream.pipeStreamData(&rawPipe, &filteringAttempted, 0, qpdf_dl_none) ||
            rawPipe.overflow()) {
            if (isFlate) return false;
            continue;
        }
        std::vector<uint8_t> raw = std::move(rawPipe.mutableData());
        const size_t rawSize = raw.size();
        if (rawSize == 0) {
            if (isFlate) return false;
            continue;
        }
        if (!isFlate && rawSize < kLibdeflateMinUncompressedBytes) continue;
        if (rawSize > kLibdeflateMaxTotalInputBytes - totalInputBytes) {
            if (isFlate) return false;
            continue;
        }

        StreamJob job;
        job.stream = stream;
        job.decodeParms = isFlate ? dict.getKey("/DecodeParms") : QPDFObjectHandle::newNull();
        job.origSize = rawSize;
        job.isFlate = isFlate;
        job.raw = std::move(raw);
        totalInputBytes += rawSize;
        jobs.push_back(std::move(job));
    }

    if (jobs.empty()) return flateAllHandled;

    auto processJob = [](StreamJob& job, libdeflate_compressor* compressor,
                         libdeflate_decompressor* decompressor, std::vector<uint8_t>& decoded,
                         std::vector<uint8_t>& compressed, size_t maxDecodedBytes,
                         bool allowRetry) -> bool {
        const uint8_t* plainPtr = job.raw.data();
        size_t plainLen = job.raw.size();
        if (job.isFlate) {
            const size_t initCap = std::min(plainLen * 4 + 1024, maxDecodedBytes);
            if (decoded.size() < initCap) decoded.resize(initCap);
            bool decodedOk = false;
            size_t actualOut = 0;
            for (;;) {
                const auto result =
                    libdeflate_zlib_decompress(decompressor, job.raw.data(), job.raw.size(),
                                               decoded.data(), decoded.size(), &actualOut);
                if (result == LIBDEFLATE_SUCCESS) {
                    decodedOk = true;
                    break;
                }
                if (result != LIBDEFLATE_INSUFFICIENT_SPACE || decoded.size() >= maxDecodedBytes) {
                    if (result == LIBDEFLATE_INSUFFICIENT_SPACE && allowRetry &&
                        maxDecodedBytes < kLibdeflateMaxDecodedBytes) {
                        job.needsRetry = true;
                        return true;
                    }
                    break;
                }
                const size_t nextCap = std::min(maxDecodedBytes, decoded.size() * 2);
                if (nextCap <= decoded.size()) break;
                decoded.resize(nextCap);
            }
            if (!decodedOk) return false;
            if (actualOut == 0) {
                std::vector<uint8_t>().swap(job.raw);
                return true;
            }
            plainPtr = decoded.data();
            plainLen = actualOut;
        }

        const size_t bound = libdeflate_zlib_compress_bound(compressor, plainLen);
        if (compressed.size() < bound) compressed.resize(bound);
        const size_t compressedLen = libdeflate_zlib_compress(compressor, plainPtr, plainLen,
                                                              compressed.data(), compressed.size());
        if (compressedLen == 0) return false;
        if (compressedLen < job.origSize) {
            job.compressed.assign(reinterpret_cast<const char*>(compressed.data()), compressedLen);
            job.replace = true;
        }
        std::vector<uint8_t>().swap(job.raw);
        return true;
    };

    const size_t hw = std::max<size_t>(1, std::thread::hardware_concurrency());
    const size_t numThreads = (jobs.size() >= kLibdeflateParallelMinJobs &&
                               totalInputBytes >= kLibdeflateParallelMinInputBytes && hw > 1)
                                  ? std::min<size_t>({kLibdeflateMaxThreads, hw, jobs.size() / 2})
                                  : 1;

    bool anyFlateFailed = false;
    if (numThreads == 1) {
        CompressorPtr compressor(libdeflate_alloc_compressor(deflateLevel));
        DecompressorPtr decompressor(libdeflate_alloc_decompressor());
        if (!compressor || !decompressor) return false;
        std::vector<uint8_t> decoded;
        std::vector<uint8_t> compressed;
        for (auto& job : jobs) {
            if (!processJob(job, compressor.get(), decompressor.get(), decoded, compressed,
                            kLibdeflateMaxDecodedBytes, false)) {
                if (job.isFlate) return false;
            }
        }
    } else {
        const size_t perThreadDecodedCap =
            std::max<size_t>(4u * 1024u * 1024u, kLibdeflateMaxDecodedBytes / numThreads);
        std::atomic<size_t> nextIndex{0};
        std::atomic<bool> failed{false};
        std::vector<std::thread> workers;
        workers.reserve(numThreads);
        try {
            for (size_t t = 0; t < numThreads; ++t) {
                workers.emplace_back([&]() {
                    try {
                        CompressorPtr compressor(libdeflate_alloc_compressor(deflateLevel));
                        DecompressorPtr decompressor(libdeflate_alloc_decompressor());
                        if (!compressor || !decompressor) {
                            failed.store(true, std::memory_order_relaxed);
                            return;
                        }
                        std::vector<uint8_t> decoded;
                        std::vector<uint8_t> compressed;
                        for (;;) {
                            if (failed.load(std::memory_order_relaxed)) return;
                            const size_t idx = nextIndex.fetch_add(1, std::memory_order_relaxed);
                            if (idx >= jobs.size()) return;
                            StreamJob& job = jobs[idx];
                            if (!processJob(job, compressor.get(), decompressor.get(), decoded,
                                            compressed, perThreadDecodedCap, true)) {
                                if (job.isFlate) {
                                    failed.store(true, std::memory_order_relaxed);
                                    return;
                                }
                            }
                        }
                    } catch (...) {
                        failed.store(true, std::memory_order_relaxed);
                    }
                });
            }
        } catch (...) {
            failed.store(true, std::memory_order_relaxed);
        }
        for (auto& worker : workers) worker.join();
        anyFlateFailed = failed.load(std::memory_order_relaxed);
        if (anyFlateFailed) return false;

        // Retry any high-ratio stream that exceeded the per-thread decoded cap
        // on the main thread with the full kLibdeflateMaxDecodedBytes ceiling.
        CompressorPtr retryComp;
        DecompressorPtr retryDecomp;
        std::vector<uint8_t> decoded;
        std::vector<uint8_t> compressed;
        for (auto& job : jobs) {
            if (!job.needsRetry) continue;
            if (!retryComp) {
                retryComp.reset(libdeflate_alloc_compressor(deflateLevel));
                retryDecomp.reset(libdeflate_alloc_decompressor());
                if (!retryComp || !retryDecomp) return false;
            }
            if (!processJob(job, retryComp.get(), retryDecomp.get(), decoded, compressed,
                            kLibdeflateMaxDecodedBytes, false)) {
                if (job.isFlate) return false;
            }
        }
    }

    size_t totalReplacedBytes = 0;
    for (const auto& job : jobs) {
        if (!job.replace) continue;
        if (job.compressed.size() > kLibdeflateMaxTotalReplacedBytes - totalReplacedBytes) {
            if (recompressFlate) return false;
            break;
        }
        totalReplacedBytes += job.compressed.size();
    }

    size_t installedBytes = 0;
    for (auto& job : jobs) {
        if (!job.replace) continue;
        if (job.compressed.size() > kLibdeflateMaxTotalReplacedBytes - installedBytes) break;
        installedBytes += job.compressed.size();
        job.stream.replaceStreamData(std::move(job.compressed),
                                     QPDFObjectHandle::newName("/FlateDecode"), job.decodeParms);
    }
    return flateAllHandled;
}
#endif

bool recompressFlateWithLibdeflate(QPDF& pdf, const OptimizeOptions& options) {
#ifdef JPDFIUM_HAS_LIBDEFLATE
    if (options.flags & JPDFIUM_QPDF_QDF) return false;
    const int32_t uncompressMode = static_cast<int32_t>(qpdf_s_uncompress);
    const int32_t preserveMode = static_cast<int32_t>(qpdf_s_preserve);
    if (options.streamDataMode == uncompressMode || options.streamDataMode == preserveMode) {
        return false;
    }
    const bool recompressFlate = (options.flags & JPDFIUM_QPDF_RECOMPRESS_FLATE) != 0 &&
                                 options.decodeLevel != static_cast<int32_t>(qpdf_dl_none);
    const bool compressUncompressed =
        ((options.flags & JPDFIUM_QPDF_COMPRESS_STREAMS) != 0 ||
         options.streamDataMode == static_cast<int32_t>(qpdf_s_compress)) &&
        !(options.flags & JPDFIUM_QPDF_NORMALIZE_CONTENT);
    if (!recompressFlate && !compressUncompressed) return false;
    const bool preserveUnreferenced = (options.flags & JPDFIUM_QPDF_PRESERVE_UNREFERENCED) != 0;
    return processFlateStreamsLibdeflate(pdf, options.compressionLevel, preserveUnreferenced,
                                         recompressFlate, compressUncompressed);
#else
    (void)pdf;
    (void)options;
    return false;
#endif
}

bool validCompressionLevel(int32_t level) {
    // -1 is qpdf's default. 0 is accepted for compatibility with callers that
    // passed it while the parameter was ignored.
    return level == -1 || level == 0 || (level >= 1 && level <= 9);
}

// Write an already-parsed document straight to a file through the shared
// staged QPDF writer. WriteQpdfToPath creates, verifies and publishes the
// output atomically and reports final flush/close failures.
int writeToFile(const std::shared_ptr<QPDF>& qpdf, const char* out_path,
                const OptimizeOptions& options) {
    if (!validCompressionLevel(options.compressionLevel)) {
        std::fprintf(stderr, "jpdfium qpdf file: invalid compression level %d\n",
                     options.compressionLevel);
        return -1;
    }
    try {
        const int32_t jbig2Replaced = applyDocumentOptions(*qpdf, options);
        const bool libdeflateRecompressed = recompressFlateWithLibdeflate(*qpdf, options);
        // Encryption is deliberately preserved here: optimize, merge, and
        // extract are round-trip operations, and silently dropping the
        // source encryption would change the document's protection. QDF mode
        // opts out explicitly because readable output cannot stay encrypted.
        // Both linearized and non-linearized writes coalesce tokens through the
        // buffered output pipeline (direct fd on POSIX, FILE* on Windows).
        const bool linearized = (options.flags & JPDFIUM_QPDF_LINEARIZE) != 0;
        std::string error;
        const bool written = jpdfium_qpdf_io::WriteQpdfToPath(
            *qpdf, out_path, options.compressionLevel, linearized,
            [&](QPDFWriter& w) {
                configureWriter(w, options, jbig2Replaced);
                if (libdeflateRecompressed) w.setRecompressFlate(false);
            },
            &error);
        if (!written) {
            std::fprintf(stderr, "jpdfium qpdf file: %s\n",
                         error.empty() ? "failed writing output" : error.c_str());
            return -1;
        }
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "jpdfium qpdf file: %s\n", e.what());
        return -1;
    } catch (...) {
        // Non-std throws (e.g. QPDF internal) must never cross the C ABI.
        std::fprintf(stderr, "jpdfium qpdf file: unknown error\n");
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
        const bool libdeflateRecompressed = recompressFlateWithLibdeflate(*qpdf, options);

        QPDFWriter w{*qpdf};
        w.setOutputMemory();
        configureWriter(w, options, jbig2Replaced);
        if (libdeflateRecompressed) w.setRecompressFlate(false);
        WriterLock lock{options.compressionLevel};
        w.write();
        return {w.getBufferSharedPointer(), ""};
    } catch (const std::exception& e) {
        return {nullptr, e.what()};
    }
}

// Pages taken from one input, in output order. Out-of-range indices are skipped.
struct PageSelection {
    QPDF* source = nullptr;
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
                 const QPDFObjectHandle& label) {
    if (nums.size() >= 2) {
        const QPDFObjectHandle& previousIndex = nums[nums.size() - 2];
        const QPDFObjectHandle& previous = nums.back();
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
    if (primaryForms.hasAcroForm()) {
        for (size_t i = 0; i < primaryPages.size(); ++i) {
            if (!primaryKept[i]) continue;
            for (auto& field :
                 primaryForms.getFormFieldsForPage(QPDFPageObjectHelper{primaryPages[i]})) {
                keptFields.insert(field.getObjectHandle().getObjGen());
            }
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
    if (selections.size() > 1) {
        deduplicateImages(primary);
    }
}

// Fast structural settings, not an optimization pass: optimize_file owns size tuning. The
// primary's encryption is not carried over, matching the unencrypted output merge and extract
// have always produced.
void configureAssembledWriter(QPDFWriter& w) {
    w.setPreserveEncryption(false);
    w.setObjectStreamMode(qpdf_o_preserve);
    w.setCompressStreams(false);
    w.setDecodeLevel(qpdf_dl_none);
}

struct ThreadJoinGuard {
    std::vector<std::thread>& workers;
    ~ThreadJoinGuard() {
        for (auto& worker : workers) {
            if (worker.joinable()) worker.join();
        }
    }
};

// Parses independent merge sources, in parallel when there are at least three
// valid inputs. Results land in their original slots so caller-visible order is
// unchanged, and any worker exception is rethrown on the calling thread.
template <typename ParseOne>
void parseMergeSources(size_t validCount, ParseOne&& parseOne) {
    unsigned hwThreads = std::max(1u, std::thread::hardware_concurrency());
    size_t numThreads = std::min<size_t>({validCount, hwThreads, size_t{4}});
    if (validCount < 3 || numThreads <= 1) {
        for (size_t i = 0; i < validCount; ++i) parseOne(i);
        return;
    }
    std::atomic<size_t> next{0};
    std::mutex errorMutex;
    std::string firstError;
    std::atomic<bool> hasError{false};
    std::vector<std::thread> workers;
    workers.reserve(numThreads);
    {
        ThreadJoinGuard joinGuard{workers};
        try {
            for (size_t t = 0; t < numThreads; ++t) {
                workers.emplace_back([&]() {
                    for (;;) {
                        if (hasError.load(std::memory_order_relaxed)) break;
                        size_t index = next.fetch_add(1);
                        if (index >= validCount) break;
                        try {
                            parseOne(index);
                        } catch (const std::exception& e) {
                            std::lock_guard<std::mutex> lock(errorMutex);
                            if (!hasError.load(std::memory_order_relaxed)) {
                                firstError = e.what();
                                hasError.store(true, std::memory_order_release);
                            }
                        } catch (...) {
                            std::lock_guard<std::mutex> lock(errorMutex);
                            if (!hasError.load(std::memory_order_relaxed)) {
                                firstError = "unknown error parsing merge input";
                                hasError.store(true, std::memory_order_release);
                            }
                        }
                    }
                });
            }
        } catch (...) {
            hasError.store(true, std::memory_order_release);
            throw;
        }
    }
    if (hasError.load(std::memory_order_acquire)) throw std::runtime_error(firstError);
}

QpdfResult mergePdfs(const uint8_t* const* inputs, const int64_t* inputLens, int32_t count) {
    try {
        if (!inputs || !inputLens || count <= 0) {
            return {nullptr, "invalid merge inputs"};
        }
        std::vector<const uint8_t*> validInputs;
        std::vector<size_t> validLens;
        validInputs.reserve(static_cast<size_t>(count));
        validLens.reserve(static_cast<size_t>(count));
        for (int32_t i = 0; i < count; ++i) {
            const uint8_t* in = inputs[i];
            int64_t len = inputLens[i];
            if (!in || len <= 0) continue;
            validInputs.push_back(in);
            validLens.push_back(static_cast<size_t>(len));
        }
        size_t validCount = validInputs.size();
        std::vector<std::shared_ptr<QPDF>> sources(validCount);
        std::vector<PageSelection> selections(validCount);
        parseMergeSources(validCount, [&](size_t index) {
            auto src = QPDF::create();
            src->processMemoryFile("merge-src", reinterpret_cast<const char*>(validInputs[index]),
                                   validLens[index]);
            sources[index] = src;
            selections[index] = {src.get(), allPageIndices(*src)};
        });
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
    bool hasAcroForm;
    bool hasPageLabels;
    std::vector<std::string> catalogKeys;
    bool hasCrossPageCatalogRefs = false;

    RangeSource(QPDF& p, std::vector<QPDFObjectHandle> const& pg)
        : pdf(p),
          pages(pg),
          forms(p),
          labels(p),
          hasAcroForm(forms.hasAcroForm()),
          hasPageLabels(labels.hasPageLabels()) {
        static char const* const whitelist[] = {
            "/Metadata",          "/Lang",       "/Version",       "/PageLayout",  "/PageMode",
            "/ViewerPreferences", "/Extensions", "/OutputIntents", "/OCProperties"};
        for (auto const& key : pdf.getRoot().getKeys()) {
            if (key == "/Type" || key == "/Pages" || key == "/AcroForm" || key == "/PageLabels" ||
                key == "/Outlines" || key == "/StructTreeRoot" || key == "/MarkInfo" ||
                key == "/NeedsRendering" || key == "/Perms") {
                continue;
            }
            catalogKeys.push_back(key);
            bool selfContained = false;
            for (char const* allowed : whitelist) {
                if (key == allowed) {
                    selfContained = true;
                    break;
                }
            }
            if (!selfContained) hasCrossPageCatalogRefs = true;
        }
    }
};

QPDFObjectHandle copyInto(QPDF& dest, QPDF& source, const QPDFObjectHandle& value) {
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

QPDFObjectHandle ownedLabel(QPDF& dest, const QPDFObjectHandle& label) {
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
    for (auto const& key : source.catalogKeys) {
        destRoot.replaceKey(key, copyInto(*dest, source.pdf, srcRoot.getKey(key)));
    }
    QPDFObjectHandle info = source.pdf.getTrailer().getKey("/Info");
    if (info.isDictionary()) {
        dest->getTrailer().replaceKey("/Info", copyInto(*dest, source.pdf, info));
    }

    bool needsPageCleanup = source.hasCrossPageCatalogRefs;
    std::set<QPDFObjGen> pageFields;
    std::vector<QPDFObjectHandle> labelNums;
    for (int32_t index = first; index <= last; ++index) {
        QPDFObjectHandle page = source.pages[static_cast<size_t>(index)];
        dest->addPage(page, false);
        if (source.hasAcroForm) {
            for (auto& field : source.forms.getFormFieldsForPage(QPDFPageObjectHelper{page})) {
                pageFields.insert(field.getObjectHandle().getObjGen());
            }
        }
        if (source.hasPageLabels) {
            long long outputIndex = index - first;
            appendLabel(labelNums, outputIndex,
                        ownedLabel(*dest, labelFor(source.labels, index, outputIndex)));
        }
        if (!needsPageCleanup && page.hasKey("/Annots")) {
            QPDFObjectHandle annots = page.getKey("/Annots");
            needsPageCleanup =
                !annots.isNull() && (!annots.isArray() || annots.getArrayNItems() > 0);
        }
    }
    if (source.hasPageLabels) {
        destRoot.replaceKey("/PageLabels", QPDFObjectHandle::newDictionary(
                                               {{"/Nums", QPDFObjectHandle::newArray(labelNums)}}));
    }
    if (!pageFields.empty()) {
        copyFieldsForPages(*dest, source.pdf, pageFields);
        needsPageCleanup = true;
    }
    if (needsPageCleanup) nullPagesOutsideTree(*dest);

    std::string error;
    const bool written = jpdfium_qpdf_io::WriteQpdfToPath(
        *dest, out_path, -1, false,
        [&](QPDFWriter& w) {
            configureAssembledWriter(w);
            w.setMinimumPDFVersion(source.pdf.getPDFVersion(), source.pdf.getExtensionLevel());
        },
        &error);
    if (!written) {
        std::fprintf(stderr, "jpdfium qpdf file: %s\n",
                     error.empty() ? "failed writing output" : error.c_str());
        return -1;
    }
    return 0;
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
        const size_t totalPages = src->getAllPages().size();
        for (int32_t i = 0; i < pageCount; ++i) {
            if (pageIndices[i] < 0 || static_cast<size_t>(pageIndices[i]) >= totalPages) {
                return {nullptr, "page index out of range"};
            }
        }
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
        // NOLINTNEXTLINE(bugprone-empty-catch)
    } catch (...) {
        // A damaged form tree should not hide the rest of the inspection.
    }

    int attachments = -1;
    try {
        attachments =
            static_cast<int>(QPDFEmbeddedFileDocumentHelper{pdf}.getEmbeddedFiles().size());
        // NOLINTNEXTLINE(bugprone-empty-catch)
    } catch (...) {
        // Ignore malformed embedded-file trees.
    }

    bool pageLabels = false;
    try {
        pageLabels = QPDFPageLabelDocumentHelper::get(pdf).hasPageLabels();
        // NOLINTNEXTLINE(bugprone-empty-catch)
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
        // NOLINTNEXTLINE(bugprone-empty-catch)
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
        jpdfium_qpdf_io::ProcessFileBuffered(pdf, path,
                                             (password && *password) ? password : nullptr);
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
        jpdfium_qpdf_io::ProcessFileBuffered(*pdf, in_path,
                                             (password && *password) ? password : nullptr);
        std::string error;
        if (!applyDocInfo(*pdf, keys, values, count, error)) {
            std::fprintf(stderr, "jpdfium qpdf docinfo file: %s\n", error.c_str());
            return -1;
        }
        std::string writeError;
        const bool written = jpdfium_qpdf_io::WriteQpdfToPath(
            *pdf, out_path, -1, false, [](QPDFWriter&) {}, &writeError);
        if (!written) {
            std::fprintf(stderr, "jpdfium qpdf docinfo file: %s\n",
                         writeError.empty() ? "failed writing output" : writeError.c_str());
            return -1;
        }
        return 0;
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
        jpdfium_qpdf_io::ProcessFileBuffered(*pdf, in_path);
        pdf->getRoot().removeKey("/Version");
        std::string error;
        const bool written = jpdfium_qpdf_io::WriteQpdfToPath(
            *pdf, out_path, -1, false, [&](QPDFWriter& writer) { writer.forcePDFVersion(version); },
            &error);
        if (!written) {
            std::fprintf(stderr, "jpdfium qpdf force version file: %s\n",
                         error.empty() ? "failed writing output" : error.c_str());
            return -1;
        }
        return 0;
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

constexpr uint16_t kStandardHigh[96] = {
    0,      0xA1,   0xA2,   0xA3,   0x2044, 0xA5,   0x192,  0xA7,   0xA4, 0x27,  0x201C, 0xAB,
    0x2039, 0x203A, 0xFB01, 0xFB02, 0,      0x2013, 0x2020, 0x2021, 0xB7, 0,     0xB6,   0x2022,
    0x201A, 0x201E, 0x201D, 0xBB,   0x2026, 0x2030, 0,      0xBF,   0,    0x60,  0xB4,   0x2C6,
    0x2DC,  0xAF,   0x2D8,  0x2D9,  0xA8,   0,      0x2DA,  0xB8,   0,    0x2DD, 0x2DB,  0x2C7,
    0x2014, 0,      0,      0,      0,      0,      0,      0,      0,    0,     0,      0,
    0,      0,      0,      0,      0,      0xC6,   0,      0xAA,   0,    0,     0,      0,
    0x141,  0xD8,   0x152,  0xBA,   0,      0,      0,      0,      0,    0xE6,  0,      0,
    0,      0x131,  0,      0,      0x142,  0xF8,   0x153,  0xDF,   0,    0,     0,      0};
constexpr uint16_t kMacRomanHigh[128] = {
    0xC4,   0xC5,   0xC7,   0xC9,   0xD1,   0xD6,  0xDC,   0xE1,   0xE0,   0xE2,   0xE4,   0xE3,
    0xE5,   0xE7,   0xE9,   0xE8,   0xEA,   0xEB,  0xED,   0xEC,   0xEE,   0xEF,   0xF1,   0xF3,
    0xF2,   0xF4,   0xF6,   0xF5,   0xFA,   0xF9,  0xFB,   0xFC,   0x2020, 0xB0,   0xA2,   0xA3,
    0xA7,   0x2022, 0xB6,   0xDF,   0xAE,   0xA9,  0x2122, 0xB4,   0xA8,   0x2260, 0xC6,   0xD8,
    0x221E, 0xB1,   0x2264, 0x2265, 0xA5,   0xB5,  0x2202, 0x2211, 0x220F, 0x3C0,  0x222B, 0xAA,
    0xBA,   0x3A9,  0xE6,   0xF8,   0xBF,   0xA1,  0xAC,   0x221A, 0x192,  0x2248, 0x2206, 0xAB,
    0xBB,   0x2026, 0x20,   0xC0,   0xC3,   0xD5,  0x152,  0x153,  0x2013, 0x2014, 0x201C, 0x201D,
    0x2018, 0x2019, 0xF7,   0x25CA, 0xFF,   0x178, 0x2044, 0xA4,   0x2039, 0x203A, 0xFB01, 0xFB02,
    0x2021, 0xB7,   0x201A, 0x201E, 0x2030, 0xC2,  0xCA,   0xC1,   0xCB,   0xC8,   0xCD,   0xCE,
    0xCF,   0xCC,   0xD3,   0xD4,   0xF8FF, 0xD2,  0xDA,   0xDB,   0xD9,   0x131,  0x2C6,  0x2DC,
    0xAF,   0x2D8,  0x2D9,  0x2DA,  0xB8,   0x2DD, 0x2DB,  0x2C7};
constexpr uint16_t kWinAnsiHigh[32] = {
    0x20AC, 0x2022, 0x201A, 0x192,  0x201E, 0x2026, 0x2020, 0x2021, 0x2C6,  0x2030, 0x160,
    0x2039, 0x152,  0x2022, 0x17D,  0x2022, 0x2022, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
    0x2013, 0x2014, 0x2DC,  0x2122, 0x161,  0x203A, 0x153,  0x2022, 0x17E,  0x178};

enum class BaseEncoding : std::uint8_t { Standard, WinAnsi, MacRoman };

uint32_t baseEncodingUnicode(BaseEncoding enc, int code) {
    if (code < 0x20) return 0;
    if (code < 0x7F) {
        if (enc == BaseEncoding::Standard && code == 0x27) return 0x2019;
        if (enc == BaseEncoding::Standard && code == 0x60) return 0x2018;
        return code;
    }
    if (enc == BaseEncoding::MacRoman) return code >= 0x80 ? kMacRomanHigh[code - 0x80] : 0;
    if (enc == BaseEncoding::WinAnsi) {
        if (code == 0xA0 || code == 0xAD) return code - 0x80;
        return code >= 0xA0 ? code : (code >= 0x80 ? kWinAnsiHigh[code - 0x80] : 0x2022);
    }
    return code >= 0xA0 ? kStandardHigh[code - 0xA0] : 0;
}

enum class ProgramKind : std::uint8_t { TrueType, OpenType, BareCff, Type1 };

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
    out.length1 = static_cast<long long>(clear.size());
    out.length2 = static_cast<long long>(binary.size());
    out.length3 = static_cast<long long>(tail.size());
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

std::string subsetProgram(FontProgram const& p, std::set<FT_UInt> const& glyphs) {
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
    int rc = jpdfium_rust_font_subset_glyphs(
        reinterpret_cast<const uint8_t*>(p.bytes.data()), static_cast<int64_t>(p.bytes.size()),
        gids.data(), static_cast<int32_t>(gids.size()), unicodes.data(),
        static_cast<int32_t>(unicodes.size()), &subset.ptr, &outLen);
    std::string out;
    if (rc == JPDFIUM_OK && subset.ptr && outLen > 0) {
        out.assign(reinterpret_cast<const char*>(subset.ptr), static_cast<size_t>(outLen));
    }
    // An empty result makes the caller keep the original program, which is
    // the required fallback for bare CFF/Type1 fonts skera cannot parse.
    return out;
}

QPDFObjectHandle makeProgramStream(QPDF& qpdf, FontProgram const& p, ProgramKind kind, bool cid,
                                   std::string const& subset) {
    auto const& bytes = subset.empty() ? p.bytes : subset;
    auto stream = QPDFObjectHandle::newStream(&qpdf, bytes);
    auto dict = stream.getDict();
    if (kind == ProgramKind::TrueType)
        dict.replaceKey("/Length1",
                        QPDFObjectHandle::newInteger(static_cast<long long>(bytes.size())));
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
        if (item.isInteger())
            code = item.getIntValueAsInt();
        else if (item.isName()) {
            if (code >= 0 && code <= 255) enc.differences[code] = item.getName().substr(1);
            if (code <= 255) ++code;
        }
    }
    return enc;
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
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < face->num_charmaps; ++i) {
            if ((face->charmaps[i]->encoding == FT_ENCODING_UNICODE) != (pass == 1)) continue;
            FT_Set_Charmap(face, face->charmaps[i]);
            if (FT_UInt gid = FT_Get_Char_Index(face, code)) return gid;
            if (FT_UInt gid = FT_Get_Char_Index(face, 0xF000 | code)) return gid;
        }
    }
    return 0;
}

void addWidths(QPDFObjectHandle font, FT_Face face, bool symbolic) {
    auto enc = parseEncoding(font);
    auto widths = QPDFObjectHandle::newArray();
    for (int code = 0; code < 256; ++code) {
        FT_Fixed advance = 0;
        FT_Get_Advance(face, glyphForCode(face, code, symbolic, enc), FT_LOAD_NO_SCALE, &advance);
        widths.appendItem(QPDFObjectHandle::newInteger(
            advance * 1000 / (face->units_per_EM ? face->units_per_EM : 1000)));
    }
    font.replaceKey("/FirstChar", QPDFObjectHandle::newInteger(0));
    font.replaceKey("/LastChar", QPDFObjectHandle::newInteger(255));
    font.replaceKey("/Widths", widths);
}

bool reachesSameGlyphs(FT_Library lib, std::string const& subset, FT_Face original,
                       SimpleEncoding const& enc) {
    FT_Face face = nullptr;
    if (subset.empty() || FT_New_Memory_Face(lib, reinterpret_cast<const FT_Byte*>(subset.data()),
                                             FT_Long(subset.size()), 0, &face))
        return false;
    bool same = true;
    for (int code = 0; same && code < 256; ++code)
        same = glyphForCode(face, code, false, enc) == glyphForCode(original, code, false, enc);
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

void setToUnicode(QPDF& qpdf, QPDFObjectHandle font, std::map<uint32_t, FT_ULong> const& codes,
                  bool twoByte) {
    if (codes.empty() || font.hasKey("/ToUnicode")) return;
    std::string cmap = std::string(
                           "/CIDInit /ProcSet findresource begin 12 dict begin begincmap\n"
                           "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> "
                           "def\n/CMapName /Adobe-Identity-UCS def /CMapType 2 def\n") +
                       (twoByte ? "1 begincodespacerange <0000> <FFFF> endcodespacerange\n"
                                : "1 begincodespacerange <00> <FF> endcodespacerange\n");
    std::string entries;
    size_t count = 0;
    for (auto [code, u] : codes) {
        char entry[40];
        int n = std::snprintf(entry, sizeof entry, twoByte ? "<%04X> " : "<%02X> ", code);
        if (u > 0xFFFF)
            std::snprintf(entry + n, sizeof entry - n, "<%04lX%04lX>\n",
                          0xD800 + ((u - 0x10000) >> 10), 0xDC00 + ((u - 0x10000) & 0x3FF));
        else
            std::snprintf(entry + n, sizeof entry - n, "<%04lX>\n", u);
        entries += entry;
        ++count;
        if (count % 100 == 0 || count == codes.size()) {
            cmap +=
                std::to_string((count - 1) % 100 + 1) + " beginbfchar\n" + entries + "endbfchar\n";
            entries.clear();
        }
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

// CIDs are two-byte codes for the Identity encodings this rewrite supports, so a
// ToUnicode mapping outside that range cannot describe the document and is rejected
// instead of being allowed to size the generated CIDToGIDMap.
constexpr uint32_t kMaxCid = 0xFFFF;
// Overlapping full-width ranges would otherwise cost 65536 inserts per line.
constexpr uint64_t kMaxToUnicodeEntries = 1 << 20;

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
        for (;;) {
            while (pos < text.size() && std::isspace(uint8_t(text[pos]))) ++pos;
            if (pos >= text.size() || text[pos] != '%') return;
            while (pos < text.size() && text[pos] != '\n' && text[pos] != '\r') ++pos;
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
                entries += expected;
                if (entries > kMaxToUnicodeEntries) return false;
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
                if (!hexAt(pos, unicode, destinationBytes) ||
                    !validDestination(unicode, destinationBytes))
                    return false;
                entries += uint64_t(high) - low + 1;
                if (entries > kMaxToUnicodeEntries) return false;
                // A surrogate pair increments its last byte, which must not carry.
                if (destinationBytes == 4 && (unicode & 0xFF) + (high - low) > 0xFF) return false;
                uint64_t base = UnicodeScalar::decode(unicode);
                for (uint32_t code = low; code <= high; ++code) {
                    uint64_t value = base + (code - low);
                    if (value > 0x10FFFF) return false;
                    map[code] = uint32_t(value);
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

bool cidGlyphOrderMatches(FT_Face face, std::map<uint32_t, uint32_t> const& unicodeByCid) {
    if (unicodeByCid.empty() || FT_Select_Charmap(face, FT_ENCODING_UNICODE)) return false;
    for (auto const& [cid, unicode] : unicodeByCid) {
        if (FT_Get_Char_Index(face, unicode) != cid) return false;
    }
    return true;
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

// Two-byte codes shown per font resource name; text drawn before any Tf is kept
// under "" because it may use a font inherited from the invoking stream.
class DrawnCodes : public QPDFObjectHandle::ParserCallbacks {
   public:
    explicit DrawnCodes(std::map<std::string, std::set<uint32_t>>& codes) : codes_(codes) {}

    void handleObject(QPDFObjectHandle object) override {
        if (!object.isOperator()) {
            operands_.push_back(object);
            return;
        }
        std::string op = object.getOperatorValue();
        if (op == "Tf" && operands_.size() >= 2 && operands_[operands_.size() - 2].isName()) {
            font_ = operands_[operands_.size() - 2].getName();
        } else if ((op == "Tj" || op == "'" || op == "\"") && !operands_.empty()) {
            add(operands_.back());
        } else if (op == "TJ" && !operands_.empty() && operands_.back().isArray()) {
            for (auto const& item : operands_.back().getArrayAsVector()) add(item);
        }
        operands_.clear();
    }

    void handleEOF() override {
        font_.clear();
        operands_.clear();
    }

   private:
    void add(QPDFObjectHandle const& text) {
        if (!text.isString()) return;
        std::string bytes = text.getStringValue();
        auto& codes = codes_[font_];
        for (size_t i = 0; i + 1 < bytes.size(); i += 2)
            codes.insert(uint32_t(uint8_t(bytes[i])) << 8 | uint8_t(bytes[i + 1]));
    }

    std::map<std::string, std::set<uint32_t>>& codes_;
    std::vector<QPDFObjectHandle> operands_;
    std::string font_;
};

// Drawn CIDs need a ToUnicode entry and a donor glyph, or the remap shows .notdef.
bool donorCoversDrawnCids(FT_Face face, std::map<uint32_t, uint32_t> const& unicodeByCid,
                          std::set<uint32_t> const& drawn) {
    if (FT_Select_Charmap(face, FT_ENCODING_UNICODE)) return false;
    return std::ranges::all_of(drawn, [&](uint32_t cid) {
        auto entry = unicodeByCid.find(cid);
        return entry != unicodeByCid.end() && FT_Get_Char_Index(face, entry->second) != 0;
    });
}

void pinTrueTypeMapping(QPDF& qpdf, QPDFObjectHandle font, FT_Face face, bool symbolic) {
    auto enc = parseEncoding(font);
    auto unicodeOf = unicodeByGlyph(face, symbolic);
    std::map<uint32_t, FT_ULong> codes;
    auto differences = QPDFObjectHandle::newArray();
    for (int code = 0; code < 256; ++code) {
        FT_UInt gid = glyphForCode(face, code, symbolic, enc);
        bool differs = enc.differences.contains(code);
        FT_ULong u = symbolic || differs ? 0 : baseEncodingUnicode(enc.base, code);
        if (auto it = unicodeOf.find(gid); !u && gid && it != unicodeOf.end()) u = it->second;
        if (!symbolic && !enc.namedBase &&
            (differs || u != baseEncodingUnicode(BaseEncoding::WinAnsi, code))) {
            char name[64] = ".notdef";
            if (differs)
                std::snprintf(name, sizeof name, "%s", enc.differences.at(code).c_str());
            else if (!gid || !FT_HAS_GLYPH_NAMES(face) ||
                     FT_Get_Glyph_Name(face, gid, name, sizeof name))
                std::snprintf(name, sizeof name, u ? "uni%04lX" : ".notdef", u);
            differences.appendItem(QPDFObjectHandle::newInteger(code));
            differences.appendItem(QPDFObjectHandle::newName(std::string("/") + name));
        }
        if (gid && u) codes[code] = u;
    }
    if (!symbolic && !enc.namedBase) {
        auto encoding = QPDFObjectHandle::newDictionary();
        encoding.replaceKey("/Type", QPDFObjectHandle::newName("/Encoding"));
        encoding.replaceKey("/BaseEncoding", QPDFObjectHandle::newName("/WinAnsiEncoding"));
        encoding.replaceKey("/Differences", differences);
        font.replaceKey("/Encoding", encoding);
    }
    setToUnicode(qpdf, font, codes, false);
}

QPDFObjectHandle newDescriptor(QPDF& qpdf, const QPDFObjectHandle& font, FT_Face face,
                               bool symbolic) {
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
                            FILE* out = nullptr) {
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
        // Index every font resource and the streams that can draw it.
        std::vector<QPDFObjectHandle> fonts;
        std::vector<std::pair<QPDFObjectHandle, std::string>> fontNames;
        std::vector<QPDFObjectHandle> contents;
        auto collectFromResources = [&](QPDFObjectHandle const& res) {
            auto fontDict = res.isDictionary() ? res.getKey("/Font") : QPDFObjectHandle();
            if (!fontDict.isDictionary()) return;
            for (auto const& [name, font] : fontDict.getDictAsMap()) {
                if (!font.isDictionary()) continue;
                fonts.push_back(font);
                fontNames.emplace_back(font, name);
            }
        };
        for (auto& object : qpdf->getAllObjects()) {
            auto dict = object.isStream() ? object.getDict() : object;
            if (!dict.isDictionary()) continue;
            if (hasSignatureValue(dict)) {
                return {nullptr, "document is signed; refusing to rewrite", -3};
            }
            auto type = dict.getKey("/Type");
            auto subtypeName = dict.getKey("/Subtype");
            if (type.isNameAndEquals("/Page")) contents.push_back(dict.getKey("/Contents"));
            if (object.isStream() && (subtypeName.isNameAndEquals("/Form") ||
                                      dict.hasKey("/BBox") || dict.hasKey("/PatternType")))
                contents.push_back(object);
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
            if (signedForm) {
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
        // Lazily scan content streams for the CIDs actually drawn. A failed
        // scan means unknown coverage, so glyph-order remapping is refused.
        std::optional<std::map<std::string, std::set<uint32_t>>> drawnByName;
        bool drawnScanFailed = false;
        auto drawnCids = [&](QPDFObjectHandle const& font) -> std::optional<std::set<uint32_t>> {
            if (!drawnByName && !drawnScanFailed) {
                drawnByName.emplace();
                DrawnCodes callbacks(*drawnByName);
                try {
                    for (auto& content : contents)
                        if (content.isStream() || content.isArray())
                            QPDFObjectHandle::parseContentStream(content, &callbacks);
                } catch (std::exception const&) {
                    drawnScanFailed = true;
                }
            }
            if (drawnScanFailed) return std::nullopt;
            std::set<uint32_t> drawn = (*drawnByName)[""];
            for (auto const& [candidate, name] : fontNames) {
                if (!candidate.isSameObjectAs(font)) continue;
                auto& codes = (*drawnByName)[name];
                drawn.insert(codes.begin(), codes.end());
            }
            return drawn;
        };
        // Rewrite matching fonts in place. Only the mode 1 path skips CID
        // descendants shared by several fonts; other modes mutate a shared
        // descendant directly, so every font that uses it sees the change.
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
            std::map<uint32_t, uint32_t> cidUnicode;
            bool cidRemap = false;
            bool explicitCidMapping = false;
            if (cid && !hasProgram && mode == 1) {
                if (sharedCidDescendant(fonts, target)) continue;
                if (!identityCidMap) continue;
                cidUnicode = parseToUnicode(font);
                if (cidUnicode.empty()) continue;
                bool sameOrder = cidGlyphOrderMatches(program.face, cidUnicode);
                if (!sameOrder && program.kind != ProgramKind::TrueType) continue;
                cidRemap = !sameOrder;
                if (cidRemap) {
                    auto drawn = drawnCids(font);
                    if (!drawn || !donorCoversDrawnCids(program.face, cidUnicode, *drawn)) continue;
                }
            } else if (cid && !hasProgram && mode != 1 && !font.hasKey("/ToUnicode")) {
                // Explicit embedding has no source CMap to preserve. The donor's
                // glyph order is recovered after the symbolic flag is known.
                explicitCidMapping = true;
            }
            if (descriptor.isIndirect()) {
                // A descriptor can be shared by a font that is not being
                // replaced. Always isolate it before installing a program so
                // the other font keeps its original glyphs.
                descriptor = qpdf->makeIndirectObject(
                    QPDFObjectHandle::newDictionary(descriptor.getDictAsMap()));
                for (char const* key : {"/FontFile", "/FontFile2", "/FontFile3"})
                    descriptor.removeKey(key);
                descriptor.replaceKey("/FontName", target.getKey("/BaseFont"));
                target.replaceKey("/FontDescriptor", descriptor);
            }
            auto flags =
                descriptor.isDictionary() ? descriptor.getKey("/Flags") : QPDFObjectHandle();
            bool symbolic = flags.isInteger()
                                ? (flags.getIntValue() & 4) != 0
                                : targetName == "Symbol" || targetName == "ZapfDingbats";
            if (explicitCidMapping) {
                for (auto const& [gid, unicode] : unicodeByGlyph(program.face, symbolic))
                    cidUnicode[gid] = unicode;
            }
            if (!descriptor.isDictionary()) {
                descriptor = newDescriptor(*qpdf, target, program.face, symbolic);
                target.replaceKey("/FontDescriptor", descriptor);
            }
            if (!cid && !target.getKey("/Widths").isArray())
                addWidths(target, program.face, symbolic);
            std::set<FT_UInt> glyphs;
            std::string subset;
            if (!hasProgram && !cid && !symbolic && !program.noSubsetting &&
                program.kind != ProgramKind::BareCff && program.kind != ProgramKind::Type1) {
                auto enc = parseEncoding(target);
                bool resolvable = std::ranges::all_of(enc.differences, [&](auto const& entry) {
                    return entry.second == ".notdef" || glyphForName(program.face, entry.second);
                });
                for (int code = 0; resolvable && code < 256; ++code) {
                    glyphs.insert(glyphForCode(program.face, code, false, enc));
                    glyphs.insert(glyphForCode(program.face, code, true, enc));
                    if (FT_Select_Charmap(program.face, FT_ENCODING_UNICODE)) continue;
                    for (auto base :
                         {BaseEncoding::Standard, BaseEncoding::WinAnsi, BaseEncoding::MacRoman})
                        glyphs.insert(
                            FT_Get_Char_Index(program.face, baseEncodingUnicode(base, code)));
                }
                if (resolvable) subset = subsetProgram(program, glyphs);
                if (!reachesSameGlyphs(lib, subset, program.face, enc)) subset.clear();
                if (subset.empty()) glyphs.clear();
            }
            std::string current = subtype.isName() ? subtype.getName() : "";
            auto wrapper = descriptor.getKey("/FontFile3");
            bool wrapped = wrapper.isStream() &&
                           wrapper.getDict().getKey("/Subtype").isNameAndEquals("/OpenType");
            auto kind = program.kind == ProgramKind::TrueType && wrapped ? ProgramKind::OpenType
                                                                         : program.kind;
            bool glyf = program.kind == ProgramKind::TrueType;
            bool trueTypeFont = current == "/TrueType" || current == "/CIDFontType2";
            if (glyf != trueTypeFont) {
                target.replaceKey("/Subtype", QPDFObjectHandle::newName(
                                                  cid ? (glyf ? "/CIDFontType2" : "/CIDFontType0")
                                                      : (glyf ? "/TrueType" : "/Type1")));
                if (cid && glyf && !target.hasKey("/CIDToGIDMap"))
                    target.replaceKey("/CIDToGIDMap", QPDFObjectHandle::newName("/Identity"));
                if (!cid && glyf) pinTrueTypeMapping(*qpdf, target, program.face, symbolic);
            }
            // Identity CID fonts need a CIDToGIDMap that follows the donor's
            // glyph order plus a ToUnicode CMap that keeps extraction stable.
            if (cid && glyf && !hasProgram &&
                (font.getKey("/Encoding").isNameAndEquals("/Identity-H") ||
                 font.getKey("/Encoding").isNameAndEquals("/Identity-V")) &&
                identityCidMap) {
                std::map<uint32_t, FT_ULong> codes;
                std::map<uint32_t, FT_UInt> gidByCid;
                uint32_t maxCid = 0;
                for (auto [code, u] : cidUnicode) {
                    if (FT_UInt gid = FT_Get_Char_Index(program.face, u)) {
                        codes[code] = u;
                        gidByCid[code] = gid;
                        maxCid = std::max(maxCid, code);
                    }
                }
                if (cidRemap && !gidByCid.empty()) {
                    std::vector<uint8_t> map(
                        static_cast<size_t>(2) * (static_cast<size_t>(maxCid) + 1), 0);
                    for (auto [code, gid] : gidByCid) {
                        map[static_cast<size_t>(2) * static_cast<size_t>(code)] = uint8_t(gid >> 8);
                        map[static_cast<size_t>(2) * static_cast<size_t>(code) + 1] =
                            uint8_t(gid & 0xFF);
                    }
                    target.replaceKey("/CIDToGIDMap",
                                      QPDFObjectHandle::newStream(
                                          qpdf.get(), std::string(map.begin(), map.end())));
                }
                setToUnicode(*qpdf, font, codes, true);
            }
            // Reuse the generated program stream for fonts with identical kind,
            // CID mode and glyph subset.
            auto& stream = program.streams[{kind, cid, glyphs}];
            if (!stream.isInitialized())
                stream = makeProgramStream(*qpdf, program, kind, cid, subset);
            if (!glyphs.empty() && !(targetName.size() > 7 && targetName[6] == '+')) {
                size_t hash = std::hash<std::string>{}(targetName);
                for (FT_UInt g : glyphs) hash = hash * 31 + g;
                std::string tag;
                for (int i = 0; i < 6; ++i, hash /= 26) tag += char('A' + hash % 26);
                std::string taggedName = "/";
                taggedName += tag;
                taggedName += '+';
                taggedName += targetName;
                auto tagged = QPDFObjectHandle::newName(taggedName);
                target.replaceKey("/BaseFont", tagged);
                descriptor.replaceKey("/FontName", tagged);
            }
            for (char const* key : {"/FontFile", "/FontFile2", "/FontFile3"})
                descriptor.removeKey(key);
            descriptor.replaceKey(kind == ProgramKind::TrueType ? "/FontFile2"
                                  : kind == ProgramKind::Type1  ? "/FontFile"
                                                                : "/FontFile3",
                                  stream);
            openType |= kind == ProgramKind::OpenType;
            ++embedded;
        }
        if (embedded == 0) return {nullptr, "no matching font", 1};

        // Write once, after every matching font has been updated.
        QPDFWriter writer{*qpdf};
        jpdfium_qpdf_io::BufferedFileWriter buffered{"font-out", out};
        writer.setCompressStreams(true);
        writer.setDecodeLevel(qpdf_dl_none);
        // PDF/A 6.1.7.1-2 requires an EOL before endstream. qpdf's default
        // omits it on some generated streams, which made a valid PDF/A-2u
        // input fail after font embedding.
        writer.setNewlineBeforeEndstream(true);
        if (openType) writer.setMinimumPDFVersion("1.6");
        if (out) {
            buffered.attach(writer);
        } else {
            writer.setOutputMemory();
        }
        WriterLock lock{-1};
        writer.write();
        if (out) buffered.finish();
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
                // NOLINTNEXTLINE(bugprone-empty-catch)
            } catch (...) {
            }
        }
    };
    try {
        auto fonts = resources.getKey("/Font");
        if (fonts.isDictionary())
            for (auto const& [name, font] : fonts.getDictAsMap()) note(font);
        // NOLINTNEXTLINE(bugprone-empty-catch)
    } catch (...) {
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
            // NOLINTNEXTLINE(bugprone-empty-catch)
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
        // NOLINTNEXTLINE(bugprone-empty-catch)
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
            // NOLINTNEXTLINE(bugprone-empty-catch)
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
        // NOLINTNEXTLINE(bugprone-empty-catch)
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
            auto directFont = directFonts[directIndex];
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
                    // NOLINTNEXTLINE(bugprone-empty-catch)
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
                // NOLINTNEXTLINE(bugprone-empty-catch)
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
        jpdfium_qpdf_io::ProcessFileBuffered(*qpdf, in_path);
        auto result = inspectFonts(*qpdf);
        *json = strdup(result.c_str());
        return *json ? 0 : -1;
    } catch (...) {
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

// Callers may pass any non-zero value for onlyMissing; only the sign selects a mode.
static int32_t embedMode(int32_t onlyMissing) {
    if (onlyMissing > 0) return 1;
    return onlyMissing < 0 ? -1 : 0;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_embed_fonts(const uint8_t* input, int64_t inputLen,
                                                int32_t count, const char* const* names,
                                                const uint8_t* const* fonts,
                                                const int64_t* fontLens, int32_t onlyMissing,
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
        auto result = embedFonts(
            [&](QPDF& qpdf) {
                qpdf.processMemoryFile("font-in", reinterpret_cast<const char*>(input),
                                       static_cast<size_t>(inputLen));
            },
            sources, embedMode(onlyMissing));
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
                                                     const int64_t* fontLens, int32_t onlyMissing) {
    try {
        if (!in_path || !out_path || count <= 0 || !names || !fonts || !fontLens) return -1;
        std::vector<FontSource> sources;
        for (int32_t i = 0; i < count; ++i) {
            if (!names[i] || !*names[i] || !fonts[i] || fontLens[i] <= 0) return -1;
            sources.push_back({names[i], {fonts[i], static_cast<size_t>(fontLens[i])}});
        }
        int32_t embedRc = 0;
        std::string embedError;
        std::string publishError;
        bool published = false;
        try {
            published = jpdfium_staging::WriteAndPublish(
                out_path,
                [&](jpdfium_staging::StagedFile& staged) {
                    auto result = embedFonts(
                        [&](QPDF& qpdf) { jpdfium_qpdf_io::ProcessFileBuffered(qpdf, in_path); },
                        sources, embedMode(onlyMissing), staged.file);
                    embedRc = result.rc;
                    embedError = result.error;
                    if (embedRc != 0) throw std::runtime_error("embed fonts failed");
                },
                &publishError);
        } catch (const std::exception& e) {
            if (embedRc != 0) {
                std::fprintf(stderr, "jpdfium qpdf embed fonts file: %s\n", embedError.c_str());
                return embedRc;
            }
            std::fprintf(stderr, "jpdfium qpdf embed fonts file: %s\n", e.what());
            return -1;
        } catch (...) {
            return embedRc != 0 ? embedRc : JPDFIUM_ERR_NATIVE;
        }
        if (embedRc != 0) {
            std::fprintf(stderr, "jpdfium qpdf embed fonts file: %s\n", embedError.c_str());
            return embedRc;
        }
        if (!published) {
            if (!publishError.empty()) {
                std::fprintf(stderr, "jpdfium qpdf embed fonts file: %s\n", publishError.c_str());
            }
            return -1;
        }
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
    // NOLINTEND(clang-analyzer-unix.Stream)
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
        jpdfium_qpdf_io::ProcessFileBuffered(*qpdf, in_path);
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
        std::vector<const char*> validPaths;
        validPaths.reserve(static_cast<size_t>(count));
        for (int32_t i = 0; i < count; ++i) {
            const char* path = paths[i];
            if (!path || !*path) continue;
            validPaths.push_back(path);
        }
        size_t validCount = validPaths.size();
        std::vector<std::shared_ptr<QPDF>> sources(validCount);
        std::vector<PageSelection> selections(validCount);
        parseMergeSources(validCount, [&](size_t index) {
            auto src = QPDF::create();
            jpdfium_qpdf_io::ProcessFileBuffered(*src, validPaths[index]);
            sources[index] = src;
            selections[index] = {src.get(), allPageIndices(*src)};
        });
        if (sources.empty()) {
            std::fprintf(stderr, "jpdfium qpdf merge files: no readable inputs\n");
            return -1;
        }
        auto& dest = sources.front();
        assemblePages(*dest, selections, true);

        std::string error;
        const bool written = jpdfium_qpdf_io::WriteQpdfToPath(
            *dest, out_path, -1, false, [](QPDFWriter& w) { configureAssembledWriter(w); }, &error);
        if (!written) {
            std::fprintf(stderr, "jpdfium qpdf merge files: %s\n",
                         error.empty() ? "failed writing output" : error.c_str());
            return -1;
        }
        return 0;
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
        jpdfium_qpdf_io::ProcessFileBuffered(*dest, in_path);
        const size_t totalPages = dest->getAllPages().size();
        for (int32_t i = 0; i < pageCount; ++i) {
            if (pageIndices[i] < 0 || static_cast<size_t>(pageIndices[i]) >= totalPages) {
                return -1;
            }
        }
        assemblePages(*dest,
                      {{dest.get(), std::vector<int32_t>(pageIndices, pageIndices + pageCount)}});

        std::string error;
        const bool written = jpdfium_qpdf_io::WriteQpdfToPath(
            *dest, out_path, -1, false, [](QPDFWriter& w) { configureAssembledWriter(w); }, &error);
        if (!written) {
            std::fprintf(stderr, "jpdfium qpdf extract file: %s\n",
                         error.empty() ? "failed writing output" : error.c_str());
            return -1;
        }
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "jpdfium qpdf extract file: %s\n", e.what());
        return -1;
    } catch (...) {
        // Never let a non-std exception escape an extern "C" boundary.
        std::fprintf(stderr, "jpdfium qpdf extract file: unknown error\n");
        return -1;
    }
}

namespace {

// Full-document in-place page permutation: removes and re-adds the existing
// indirect page objects in the requested order so /Outlines, /StructTreeRoot,
// /MarkInfo, /AcroForm, /Dests, and encryption remain intact.
bool applyFullDocumentReorder(QPDF& pdf, const int32_t* pageIndices, int32_t pageCount) {
    std::vector<QPDFObjectHandle> pages = pdf.getAllPages();
    if (pageCount <= 0 || static_cast<size_t>(pageCount) != pages.size()) return false;
    std::vector<bool> seen(pages.size(), false);
    for (int32_t i = 0; i < pageCount; ++i) {
        const int32_t idx = pageIndices[i];
        if (idx < 0 || static_cast<size_t>(idx) >= pages.size() || seen[static_cast<size_t>(idx)]) {
            return false;
        }
        seen[static_cast<size_t>(idx)] = true;
    }
    for (const auto& page : pages) pdf.removePage(page);
    for (int32_t i = 0; i < pageCount; ++i) {
        pdf.addPage(pages[static_cast<size_t>(pageIndices[i])], false);
    }
    return true;
}

void configureReorderWriter(QPDFWriter& w) {
    w.setPreserveEncryption(true);
    w.setObjectStreamMode(qpdf_o_preserve);
    w.setCompressStreams(false);
    w.setDecodeLevel(qpdf_dl_none);
}

}  // namespace

JPDFIUM_EXPORT int32_t jpdfium_qpdf_reorder_pages_file(const char* in_path,
                                                       const int32_t* pageIndices,
                                                       int32_t pageCount, const char* out_path) {
    if (!in_path || !pageIndices || pageCount <= 0 || !out_path) return -1;
    try {
        auto pdf = QPDF::create();
        jpdfium_qpdf_io::ProcessFileBuffered(*pdf, in_path);
        if (!applyFullDocumentReorder(*pdf, pageIndices, pageCount)) return -1;

        std::string error;
        const bool written = jpdfium_qpdf_io::WriteQpdfToPath(
            *pdf, out_path, -1, false, [](QPDFWriter& w) { configureReorderWriter(w); }, &error);
        if (!written) {
            std::fprintf(stderr, "jpdfium qpdf reorder file: %s\n",
                         error.empty() ? "failed writing output" : error.c_str());
            return -1;
        }
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "jpdfium qpdf reorder file: %s\n", e.what());
        return -1;
    } catch (...) {
        std::fprintf(stderr, "jpdfium qpdf reorder file: unknown error\n");
        return -1;
    }
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_reorder_pages(const uint8_t* input, int64_t inputLen,
                                                  const int32_t* pageIndices, int32_t pageCount,
                                                  uint8_t** output, int64_t* outputLen) {
    try {
        if (!input || inputLen <= 0 || !pageIndices || pageCount <= 0 || !output || !outputLen)
            return -1;
        *output = nullptr;
        *outputLen = 0;

        auto pdf = QPDF::create();
        pdf->processMemoryFile("jpdfium-reorder", reinterpret_cast<const char*>(input),
                               static_cast<size_t>(inputLen));
        if (!applyFullDocumentReorder(*pdf, pageIndices, pageCount)) return -1;

        QPDFWriter w{*pdf};
        w.setOutputMemory();
        configureReorderWriter(w);
        WriterLock lock{-1};
        w.write();
        auto buf = w.getBufferSharedPointer();
        if (!buf) return -1;
        const size_t sz = buf->getSize();
        auto* raw = static_cast<uint8_t*>(std::malloc(sz ? sz : 1));
        if (!raw) return -1;
        if (sz > 0) std::memcpy(raw, buf->getBuffer(), sz);
        *output = raw;
        *outputLen = static_cast<int64_t>(sz);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "jpdfium qpdf reorder: %s\n", e.what());
        return -1;
    } catch (...) {
        std::fprintf(stderr, "jpdfium qpdf reorder: unknown error\n");
        return -1;
    }
}

extern "C" JPDFIUM_EXPORT int32_t jpdfium_qpdf_extract_ranges_files_ex(
    const char* in_path, const int32_t* firstPages, const int32_t* lastPages, int32_t rangeCount,
    const char* const* out_paths, int32_t maxThreads) {
    if (!in_path || !firstPages || !lastPages || rangeCount <= 0 || !out_paths) return -1;
    const int32_t hwThreads =
        static_cast<int32_t>(std::max(1u, std::thread::hardware_concurrency()));
    const int32_t threadBudget = maxThreads > 0 ? maxThreads : hwThreads;
    if (rangeCount >= 8 && threadBudget > 1) {
        try {
            std::set<std::string> seen;
            bool distinctDisposableOutputs = true;
            std::vector<bool> createdByUs(static_cast<size_t>(rangeCount), false);
            for (int32_t i = 0; i < rangeCount; ++i) {
                if (!out_paths[i] || !*out_paths[i]) {
                    distinctDisposableOutputs = false;
                    break;
                }
                std::error_code ec;
                const std::filesystem::path p(out_paths[i]);
                auto canonical = std::filesystem::weakly_canonical(p, ec);
                std::string key = ec ? std::string(out_paths[i]) : canonical.string();
                if (!seen.insert(key).second) {
                    distinctDisposableOutputs = false;
                    break;
                }
                // Only enter parallel rollback mode when every destination is
                // either absent (created by us) or an empty private staging
                // file owned by OutputTransaction; pre-existing caller-owned
                // destinations stay on the serial path so partial failures
                // never delete caller files.
                const bool exists = std::filesystem::exists(p, ec);
                if (!ec && exists) {
                    const std::string fname = p.filename().string();
                    const bool isPrivateStage = fname.rfind(".jpdfium-save-", 0) == 0 &&
                                                std::filesystem::is_regular_file(p, ec) && !ec &&
                                                std::filesystem::file_size(p, ec) == 0 && !ec;
                    if (!isPrivateStage) {
                        distinctDisposableOutputs = false;
                        break;
                    }
                } else if (!ec) {
                    createdByUs[static_cast<size_t>(i)] = true;
                }
            }
            int32_t numThreads = std::min<int32_t>({rangeCount / 4, threadBudget, 4});
            if (distinctDisposableOutputs && numThreads > 1) {
                std::atomic<bool> failed{false};
                std::vector<std::atomic<bool>> succeeded(static_cast<size_t>(rangeCount));
                for (auto& slot : succeeded) slot.store(false, std::memory_order_relaxed);
                std::vector<std::thread> workers;
                workers.reserve(static_cast<size_t>(numThreads));
                {
                    ThreadJoinGuard joinGuard{workers};
                    try {
                        for (int32_t t = 0; t < numThreads; ++t) {
                            int32_t start = static_cast<int32_t>(static_cast<int64_t>(rangeCount) *
                                                                 t / numThreads);
                            int32_t end = static_cast<int32_t>(static_cast<int64_t>(rangeCount) *
                                                               (t + 1) / numThreads);
                            workers.emplace_back([&, start, end]() {
                                try {
                                    auto src = QPDF::create();
                                    jpdfium_qpdf_io::ProcessFileBuffered(*src, in_path);
                                    std::vector<QPDFObjectHandle> srcPages = src->getAllPages();
                                    RangeSource source{*src, srcPages};
                                    for (int32_t i = start; i < end; ++i) {
                                        if (failed.load(std::memory_order_relaxed)) return;
                                        if (out_paths[i] == nullptr ||
                                            writeRange(source, firstPages[i], lastPages[i],
                                                       out_paths[i]) != 0) {
                                            failed.store(true, std::memory_order_relaxed);
                                            return;
                                        }
                                        succeeded[static_cast<size_t>(i)].store(
                                            true, std::memory_order_relaxed);
                                    }
                                } catch (const std::exception& e) {
                                    std::fprintf(stderr, "jpdfium qpdf extract ranges: %s\n",
                                                 e.what());
                                    failed.store(true, std::memory_order_relaxed);
                                } catch (...) {
                                    std::fprintf(stderr,
                                                 "jpdfium qpdf extract ranges: unknown error\n");
                                    failed.store(true, std::memory_order_relaxed);
                                }
                            });
                        }
                    } catch (...) {
                        failed.store(true, std::memory_order_relaxed);
                    }
                }
                if (!failed.load(std::memory_order_relaxed)) return rangeCount;
                for (int32_t i = 0; i < rangeCount; ++i) {
                    if (succeeded[static_cast<size_t>(i)].load(std::memory_order_relaxed) &&
                        createdByUs[static_cast<size_t>(i)]) {
                        std::error_code ec;
                        std::filesystem::remove(out_paths[i], ec);
                    }
                }
                return -1;
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "jpdfium qpdf extract ranges: %s\n", e.what());
            return -1;
        } catch (...) {
            std::fprintf(stderr, "jpdfium qpdf extract ranges: unknown error\n");
            return -1;
        }
    }
    std::shared_ptr<QPDF> src;
    try {
        src = QPDF::create();
        jpdfium_qpdf_io::ProcessFileBuffered(*src, in_path);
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
        RangeSource source{*src, srcPages};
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

JPDFIUM_EXPORT int32_t jpdfium_qpdf_extract_ranges_files(const char* in_path,
                                                         const int32_t* firstPages,
                                                         const int32_t* lastPages,
                                                         int32_t rangeCount,
                                                         const char* const* out_paths) {
    return jpdfium_qpdf_extract_ranges_files_ex(in_path, firstPages, lastPages, rangeCount,
                                                out_paths, 0);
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
        jpdfium_qpdf_io::ProcessFileBuffered(*qpdf, in_path);
        std::string error;
        const bool written = jpdfium_qpdf_io::WriteQpdfToPath(
            *qpdf, out_path, -1, false,
            [&](QPDFWriter& w) {
                applyEncryption(w, userPassword, ownerPassword, permissions, keyLength);
            },
            &error);
        if (!written) {
            std::fprintf(stderr, "jpdfium qpdf encrypt file: %s\n",
                         error.empty() ? "failed writing output" : error.c_str());
            return -1;
        }
        return 0;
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
        jpdfium_qpdf_io::ProcessFileBuffered(*qpdf, in_path,
                                             (password && *password) ? password : nullptr);
        std::string error;
        const bool written = jpdfium_qpdf_io::WriteQpdfToPath(
            *qpdf, out_path, -1, false,
            [](QPDFWriter& w) {
                // See decryptPdf: QPDFWriter preserves the source encryption
                // unless told not to, so without this the output would still
                // carry /Encrypt and the caller would be told it decrypted.
                w.setPreserveEncryption(false);
            },
            &error);
        if (!written) {
            std::fprintf(stderr, "jpdfium qpdf decrypt file: %s\n",
                         error.empty() ? "failed writing output" : error.c_str());
            return -1;
        }
        return 0;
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
                jpdfium_qpdf_io::ProcessFileBuffered(*attempt, source_path, iter->c_str());
                source = std::move(attempt);
                break;
            } catch (const std::exception&) {
                // qpdf throws std::runtime_error from some parse paths too.
                // Retry the remaining password candidates on any failure.
                if (iter + 1 == candidates.end()) throw;
            }
        }
        if (!source) return -1;
        // A plaintext source carries no protection to copy. Refusing here keeps
        // a caller from publishing an unprotected file and believing it is
        // protected.
        if (!source->isEncrypted()) return -1;

        auto dest = QPDF::create();
        jpdfium_qpdf_io::ProcessFileBuffered(*dest, in_path);
        // The working input must already be unencrypted: copying protection onto
        // an encrypted input would silently replace its existing protection.
        if (dest->isEncrypted()) return -1;

        std::string error;
        const bool written = jpdfium_qpdf_io::WriteQpdfToPath(
            *dest, out_path, -1, false,
            [&](QPDFWriter& w) {
                // Verbatim copy of the source's O/U keys, permissions and
                // revision: the second password is retained without ever being
                // known here, and no fresh key is generated (callers wanting a
                // new key use jpdfium_qpdf_encrypt_file instead).
                w.copyEncryptionParameters(*source);
                w.setCompressStreams(false);
                w.setDecodeLevel(qpdf_dl_none);
            },
            &error);
        if (!written) {
            std::fprintf(stderr, "jpdfium qpdf copy encryption file: %s\n",
                         error.empty() ? "failed writing output" : error.c_str());
            return -1;
        }
        return 0;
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

JPDFIUM_EXPORT int32_t jpdfium_qpdf_reorder_pages_file(const char*, const int32_t*, int32_t,
                                                       const char*) {
    return -1;
}

JPDFIUM_EXPORT int32_t jpdfium_qpdf_reorder_pages(const uint8_t*, int64_t, const int32_t*, int32_t,
                                                  uint8_t** output, int64_t* outputLen) {
    if (output) *output = nullptr;
    if (outputLen) *outputLen = 0;
    return -1;
}

extern "C" JPDFIUM_EXPORT int32_t jpdfium_qpdf_extract_ranges_files_ex(const char*, const int32_t*,
                                                                       const int32_t*, int32_t,
                                                                       const char* const*,
                                                                       int32_t) {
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
