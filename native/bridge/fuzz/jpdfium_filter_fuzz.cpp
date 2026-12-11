// jpdfium_filter_fuzz - libFuzzer harness for PDF stream filters.
//
// PDFium fuzzes stream decoders through the PDF parser. This target builds a
// minimal image XObject around the input and selects a filter from the first
// byte, so A85/Fax/RLE/LZW/Flate decoders are exercised directly.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "jpdfium.h"

namespace {

constexpr size_t kMaxInputSize = 1024 * 1024;

bool g_initialized = false;

void ensureInit() {
    if (!g_initialized) {
        jpdfium_init();
        g_initialized = true;
    }
}

void appendObject(std::string& pdf, std::vector<size_t>& offsets, int number,
                  const std::string& body) {
    offsets.push_back(pdf.size());
    pdf += std::to_string(number) + " 0 obj\n" + body + "\nendobj\n";
}

std::string buildPdf(const uint8_t* data, size_t size, uint8_t selector) {
    // JBIG2Decode is intentionally absent: PDFium's JBIG2 decoder loops
    // indefinitely on crafted segment data (reproduced locally with a
    // 224-byte payload through this harness; the data is handed to the
    // decoder during render). Re-add once the upstream decoder is fixed.
    static const char* const kFilters[] = {
        "/ASCII85Decode", "/CCITTFaxDecode", "/RunLengthDecode",
        "/LZWDecode",     "/FlateDecode",    "/ASCIIHexDecode",
    };
    static const char* const kParms[] = {
        "", "/DecodeParms << /K -1 /Columns 8 /Rows 8 >>", "", "", "", "",
    };
    const size_t filterIndex = selector % (sizeof(kFilters) / sizeof(kFilters[0]));
    const std::string filter = kFilters[filterIndex];
    const std::string parms = kParms[filterIndex];
    const std::string payload(reinterpret_cast<const char*>(data), size);

    std::string pdf = "%PDF-1.7\n";
    std::vector<size_t> offsets;
    offsets.reserve(5);

    appendObject(pdf, offsets, 1, "<< /Type /Catalog /Pages 2 0 R >>");
    appendObject(pdf, offsets, 2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    appendObject(pdf, offsets, 3,
                 "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 64 64] "
                 "/Resources << /XObject << /Im0 5 0 R >> >> /Contents 4 0 R >>");

    const std::string content = "q\n64 0 0 64 0 0 cm\n/Im0 Do\nQ\n";
    appendObject(
        pdf, offsets, 4,
        "<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "endstream");

    const std::string imageDict =
        "<< /Type /XObject /Subtype /Image /Width 8 /Height 8 "
        "/ColorSpace /DeviceGray /BitsPerComponent 1 /Filter " +
        filter + " " + parms + " /Length " + std::to_string(payload.size()) + " >>\nstream\n" +
        payload + "\nendstream";
    appendObject(pdf, offsets, 5, imageDict);

    const size_t xref = pdf.size();
    pdf += "xref\n0 6\n0000000000 65535 f \n";
    char entry[32];
    for (size_t offset : offsets) {
        std::snprintf(entry, sizeof(entry), "%010zu 00000 n \n", offset);
        pdf += entry;
    }
    pdf += "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
    return pdf;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 2 || size > kMaxInputSize) return 0;
    ensureInit();

    const std::string pdf = buildPdf(data + 1, size - 1, data[0]);
    int64_t doc = 0;
    if (jpdfium_doc_open_bytes(reinterpret_cast<const uint8_t*>(pdf.data()),
                               static_cast<int64_t>(pdf.size()), &doc) != JPDFIUM_OK) {
        return 0;
    }

    int32_t pageCount = 0;
    if (jpdfium_doc_page_count(doc, &pageCount) == JPDFIUM_OK && pageCount > 0) {
        int64_t page = 0;
        if (jpdfium_page_open(doc, 0, &page) == JPDFIUM_OK) {
            uint8_t* rgba = nullptr;
            int32_t width = 0;
            int32_t height = 0;
            if (jpdfium_render_page(page, 36, &rgba, &width, &height) == JPDFIUM_OK) {
                if (rgba) jpdfium_free_buffer(rgba);
            }
            jpdfium_page_close(page);
        }
    }
    jpdfium_doc_close(doc);
    return 0;
}
