#pragma once

#include <stdint.h>

#include "jpdfium.h"

// Rust-powered PDF processing functions.
//
// When compiled with -DJPDFIUM_USE_RUST, these symbols are provided by the
// linked libjpdfium_rust.a static library (built from native/rust/).
// When Rust is NOT available, jpdfium_rust.cpp provides stub implementations
// that return JPDFIUM_ERR_NATIVE (-99).

#ifdef __cplusplus
extern "C" {
#endif

// Whether the Rust-powered functions are present in this build (1) or the
// C++ stub bridge answered (0). Lets callers probe resvg/lopdf support.
JPDFIUM_EXPORT int32_t jpdfium_has_rust(void);

// Compress a PDF using lopdf + zopfli for superior FlateDecode streams.
//
// Loads the PDF with lopdf, decompresses all streams, then recompresses each
// stream with zopfli (ZLib format) for 10-25% better compression than standard
// DEFLATE. Also runs PNG image streams through oxipng.
//
// @param input          PDF bytes
// @param input_len      Length of input
// @param out_ptr        [out] Pointer to allocated output buffer (caller must free
//                       with jpdfium_rust_free)
// @param out_len        [out] Length of output buffer
// @param zopfli_iters   Number of zopfli iterations (5=fast, 15=default, 100=max)
// @return 0 on success, -1 on error, JPDFIUM_ERR_NATIVE(-99) if unavailable
JPDFIUM_EXPORT int32_t jpdfium_rust_compress_pdf(const uint8_t* input, int64_t input_len,
                                                 uint8_t** out_ptr, int64_t* out_len,
                                                 int32_t zopfli_iters);

// Repair a PDF using lopdf's tolerant XRef parser.
//
// Loads the PDF with lopdf (which tolerantly parses broken XRef tables), then
// immediately saves it back - this rebuilds the cross-reference table correctly.
// Returns JPDFIUM_REPAIR_FIXED(1) on success.
//
// @param input          PDF bytes (may be damaged)
// @param input_len      Length of input
// @param out_ptr        [out] Pointer to allocated output buffer (caller must free
//                       with jpdfium_rust_free)
// @param out_len        [out] Length of output buffer
// @return JPDFIUM_REPAIR_FIXED(1) on success, JPDFIUM_REPAIR_FAILED(-1) on failure,
//         JPDFIUM_ERR_NATIVE(-99) if unavailable
JPDFIUM_EXPORT int32_t jpdfium_rust_repair_lopdf(const uint8_t* input, int64_t input_len,
                                                 uint8_t** out_ptr, int64_t* out_len);

// Resize raw pixel data using SIMD-accelerated fast_image_resize.
//
// @param src_pixels     Source pixel buffer (interleaved)
// @param src_len        Length of source buffer
// @param src_width      Source image width in pixels
// @param src_height     Source image height in pixels
// @param components     Number of channels: 1=gray, 3=rgb, 4=rgba
// @param dst_width      Target width in pixels
// @param dst_height     Target height in pixels
// @param out_ptr        [out] Allocated output buffer (caller must free with
//                       jpdfium_rust_free)
// @param out_len        [out] Length of output buffer
// @return 0 on success, -1 on error, JPDFIUM_ERR_NATIVE(-99) if unavailable
JPDFIUM_EXPORT int32_t jpdfium_rust_resize_pixels(const uint8_t* src_pixels, int64_t src_len,
                                                  int32_t src_width, int32_t src_height,
                                                  int32_t components, int32_t dst_width,
                                                  int32_t dst_height, uint8_t** out_ptr,
                                                  int64_t* out_len);

// Unpack decoded samples into opaque ARGB u32s. format: 1=gray8 2=rgb24 3=cmyk32
// 4=bgr24 5=bgrx32/bgra32; rows advance by src_stride. Returns 0 or -1.
JPDFIUM_EXPORT int32_t jpdfium_rust_unpack_pixels(const uint8_t* src, int32_t width, int32_t height,
                                                  int64_t src_stride, int32_t format, uint32_t* dst,
                                                  int64_t dst_len);

// Optimise a standalone PNG byte stream using oxipng (lossless).
//
// Useful for PNG images extracted from a PDF before re-embedding. oxipng
// removes superfluous metadata, optimises filter selection, and re-deflates
// with zopfli for the smallest possible lossless PNG.
//
// @param input      Raw PNG file bytes
// @param input_len  Length of input
// @param out_ptr    [out] Optimised PNG bytes (caller must free with jpdfium_rust_free)
// @param out_len    [out] Length of output
// @param level      oxipng preset 0-6 (2=fast, 6=maximum)
// @return 0 if smaller output produced, -1 if no improvement or not a valid PNG,
//         JPDFIUM_ERR_NATIVE(-99) if unavailable
JPDFIUM_EXPORT int32_t jpdfium_rust_compress_png(const uint8_t* input, int64_t input_len,
                                                 uint8_t** out_ptr, int64_t* out_len,
                                                 int32_t level);

// Rasterize an SVG document to straight (unpremultiplied) RGBA with resvg.
//
// width/height <= 0 keep the SVG's natural size; otherwise the document is
// scaled, preserving aspect ratio, to fit the requested box.
//
// @param svg        SVG document bytes
// @param svg_len    Length of svg
// @param width      Target box width in pixels (0 = natural)
// @param height     Target box height in pixels (0 = natural)
// @param out_ptr    [out] RGBA buffer (caller must free with jpdfium_rust_free)
// @param out_len    [out] Length of the RGBA buffer
// @param out_w      [out] Rendered width in pixels (may be NULL)
// @param out_h      [out] Rendered height in pixels (may be NULL)
// @return 0 on success, -1 on error
JPDFIUM_EXPORT int32_t jpdfium_rust_svg_to_rgba(const uint8_t* svg, int64_t svg_len, int32_t width,
                                                int32_t height, uint8_t** out_ptr, int64_t* out_len,
                                                int32_t* out_w, int32_t* out_h);

// Encode interleaved CMYK samples (4 bytes/px) into a 4-component JPEG; the
// encoder inverts samples and PDFium's /Decode inverts them back, so pass ink values.
JPDFIUM_EXPORT int32_t jpdfium_rust_encode_cmyk_jpeg(const uint8_t* cmyk, int64_t cmyk_len,
                                                     int32_t width, int32_t height, int32_t quality,
                                                     uint8_t** out_ptr, int64_t* out_len);

// Encode interleaved 8-bit gray (components=1) or RGB (components=3) pixels as
// a baseline JPEG with optimized Huffman tables and, for RGB, 4:2:0 chroma.
// Optimized tables shrink the stream 5-10% without changing DCT coefficients.
JPDFIUM_EXPORT int32_t jpdfium_rust_encode_jpeg(const uint8_t* pixels, int64_t pixels_len,
                                                int32_t width, int32_t height, int32_t components,
                                                int32_t quality, uint8_t** out_ptr,
                                                int64_t* out_len);

// As jpdfium_rust_encode_jpeg, with progressive=1 for progressive JPEG.
JPDFIUM_EXPORT int32_t jpdfium_rust_encode_jpeg_ex(const uint8_t* pixels, int64_t pixels_len,
                                                   int32_t width, int32_t height,
                                                   int32_t components, int32_t quality,
                                                   int32_t progressive, uint8_t** out_ptr,
                                                   int64_t* out_len);

// Encode packed 1-bit pixels (MSB first) as CCITT Group 4 for /CCITTFaxDecode.
JPDFIUM_EXPORT int32_t jpdfium_rust_encode_ccitt_g4(const uint8_t* pixels, int64_t pixels_len,
                                                    int32_t width, int32_t height, int32_t invert,
                                                    uint8_t** out_ptr, int64_t* out_len);

// Encode packed 1-bit pixels (MSB first) as a PDF JBIG2 page/global pair.
JPDFIUM_EXPORT int32_t jpdfium_rust_encode_jbig2(const uint8_t* pixels, int64_t pixels_len,
                                                 int32_t width, int32_t height, int32_t invert,
                                                 uint8_t** page_out, int64_t* page_len,
                                                 uint8_t** globals_out, int64_t* globals_len);

// Free a buffer allocated by any jpdfium_rust_* function.
//
// Must be called to release memory returned in out_ptr by the Rust functions.
// Safe to call with a nullptr pointer.
JPDFIUM_EXPORT void jpdfium_rust_free(uint8_t* ptr);

// Shape a UTF-8 run with harfrust and return the same JSON array
// [{"g":..,"ax":..,"ay":..,"dx":..,"dy":..,"cluster":..}] as the HarfBuzz path.
JPDFIUM_EXPORT char* jpdfium_rust_text_shape(const uint8_t* font_data, int64_t font_len,
                                             const char* utf8_text, float font_size);

// Packed shaped-glyph ABI: 24 bytes per glyph (glyph, cluster, ax, ay, dx,
// dy as int32; advances/offsets in 26.6). `*out` is freed with
// jpdfium_free_buffer. Avoids JSON encoding/parsing on the hot path.
typedef struct jpdfium_shaped_glyph {
    int32_t glyph;
    int32_t cluster;
    int32_t ax;
    int32_t ay;
    int32_t dx;
    int32_t dy;
} jpdfium_shaped_glyph;

JPDFIUM_EXPORT int32_t jpdfium_rust_text_shape_packed(const uint8_t* font_data, int64_t font_len,
                                                      const char* utf8_text, float font_size,
                                                      jpdfium_shaped_glyph** out, int32_t* count);

// Shape UTF-32 codepoints with LTR direction and fill `out[p]` with the first
// codepoint index of the cluster containing position `p`. Returns the number
// of positions on success, or a negative error code.
JPDFIUM_EXPORT int32_t jpdfium_rust_shape_clusters(const uint8_t* font_data, int64_t font_len,
                                                   const uint32_t* codepoints, int32_t count,
                                                   int32_t* out, int32_t cap);

// Reusable per-font shaping session for repeated cluster runs. Create once per
// font, call `..._clusters` for each run, then destroy. The session borrows
// font_data (keep it alive until destroy) and caches the parsed Font,
// ShaperFont, LTR plan and Buffer.
JPDFIUM_EXPORT void* jpdfium_rust_shape_session_create(const uint8_t* font_data, int64_t font_len);
JPDFIUM_EXPORT int32_t jpdfium_rust_shape_session_clusters(void* session,
                                                           const uint32_t* codepoints,
                                                           int32_t count, int32_t* out,
                                                           int32_t cap);
JPDFIUM_EXPORT void jpdfium_rust_shape_session_destroy(void* session);

// Subset a font to the given Unicode codepoints with skera. When retain_gids
// is non-zero, original glyph IDs are preserved.
JPDFIUM_EXPORT int32_t jpdfium_rust_font_subset(const uint8_t* font_data, int64_t font_len,
                                                const uint32_t* codepoints, int32_t count,
                                                int32_t retain_gids, uint8_t** out_ptr,
                                                int64_t* out_len);

// Subset a font to explicit glyphs + Unicode mappings, keeping GIDs, glyph
// names and the .notdef outline (the qpdf font-stripping contract).
JPDFIUM_EXPORT int32_t jpdfium_rust_font_subset_glyphs(const uint8_t* font_data, int64_t font_len,
                                                       const uint32_t* glyphs, int32_t glyph_count,
                                                       const uint32_t* unicodes,
                                                       int32_t unicode_count, uint8_t** out_ptr,
                                                       int64_t* out_len);

#ifdef __cplusplus
}
#endif
