#pragma once
#include <stdint.h>

#ifdef _WIN32
#define JPDFIUM_EXPORT __declspec(dllexport)
#else
#define JPDFIUM_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

// The exported C ABI must never let a C++ exception unwind into the FFM
// downcall stub: that is undefined behaviour and, in practice, terminates the
// JVM. Two mechanisms enforce it, and every entry point relies on at least one:
//   1. Entry points declared JPDFIUM_NOEXCEPT below are noexcept, so any
//      escaping exception calls std::terminate at the throw site rather than
//      crossing the boundary.
//   2. Entry points that cannot be noexcept (they return through a callback the
//      compiler cannot see, or they are declared so jextract can parse them on
//      every platform) wrap their whole body in jpdfium_guarded
//      (jpdfium_internal.h) or an equivalent try/catch(...).
// Adding an entry point: prefer JPDFIUM_NOEXCEPT, and when that is impossible
// wrap the body. bugprone-exception-escape is enabled in .clang-tidy to keep
// new exceptions from escaping.
//
// JPDFIUM_NOEXCEPT also expands to nothing when jextract parses this header as
// C, where `noexcept` is not valid syntax. That mirrors the extern "C" guard.
#ifdef __cplusplus
#define JPDFIUM_NOEXCEPT noexcept
#else
#define JPDFIUM_NOEXCEPT
#endif

// Return codes. 0 = success; all negative values are errors.
#define JPDFIUM_OK (0)
#define JPDFIUM_ERR_INVALID (-1)
#define JPDFIUM_ERR_IO (-2)
#define JPDFIUM_ERR_PASSWORD (-3)
#define JPDFIUM_ERR_NOT_FOUND (-4)
#define JPDFIUM_ERR_REDACTED_SAVE (-5)        // incremental save refused after redaction
#define JPDFIUM_ERR_UNCOMMITTED_MARKS (-6)    // save refused: uncommitted REDACT annotations
#define JPDFIUM_ERR_REDACT_INCOMPLETE (-7)    // post-redaction audit found remaining text
#define JPDFIUM_ERR_REDACT_UNVERIFIABLE (-8)  // redaction could not run/verify (no silent degrade)
#define JPDFIUM_ERR_TOO_LARGE (-9)            // save aborted: output exceeded the byte budget
#define JPDFIUM_ERR_CONTENT_MUTATED (-10)     // operation modified content, then failed
#define JPDFIUM_ERR_PDFX_NONCONFORMANT (-11)  // PDF/X preparation failed
#define JPDFIUM_ERR_ALLOC (-12)               // native output allocation failed
#define JPDFIUM_ERR_NATIVE (-99)

// Bridge ABI version and layout probe surface. Packaged Java/native
// combinations handshake on JPDFIUM_ABI_VERSION and verify platform-sensitive
// layout facts (pointer width, PDFium struct geometry) instead of trusting
// handwritten FFM patches. Bump the version on any ABI-breaking change.
#define JPDFIUM_ABI_VERSION (3)

// Query ids for jpdfium_abi_query. Unknown ids return -1.
#define JPDFIUM_ABI_QUERY_PTR_SIZE (0)
#define JPDFIUM_ABI_QUERY_RECTF_SIZE (1)
#define JPDFIUM_ABI_QUERY_RECTF_RIGHT_OFFSET (2)
// Platform-sensitive and feature-identity probes. Java verifies the full set
// at startup and refuses to process documents on any mismatch: upstream
// PDFium uses platform-dependent `unsigned long` in FPDF_FILEACCESS /
// FPDF_FILEWRITE, struct geometry differs by platform, and feature selection
// (Skia/QPDF) changes runtime behavior. See fpdfview.h / fpdf_save.h.
#define JPDFIUM_ABI_QUERY_ULONG_SIZE (3)
#define JPDFIUM_ABI_QUERY_RECTF_LEFT_OFFSET (4)
#define JPDFIUM_ABI_QUERY_RECTF_BOTTOM_OFFSET (5)
#define JPDFIUM_ABI_QUERY_RECTF_TOP_OFFSET (6)
#define JPDFIUM_ABI_QUERY_MATRIX_SIZE (7)
#define JPDFIUM_ABI_QUERY_FILEWRITE_SIZE (8)
#define JPDFIUM_ABI_QUERY_FILEWRITE_VERSION (9)
#define JPDFIUM_ABI_QUERY_HAS_SKIA (10)
#define JPDFIUM_ABI_QUERY_HAS_QPDF (11)
JPDFIUM_EXPORT uint32_t jpdfium_abi_version(void) JPDFIUM_NOEXCEPT;
JPDFIUM_EXPORT int64_t jpdfium_abi_query(int32_t query) JPDFIUM_NOEXCEPT;

// PDF Repair pipeline status codes
#define JPDFIUM_REPAIR_CLEAN 0      // No repairs needed; document was valid
#define JPDFIUM_REPAIR_FIXED 1      // Document was repaired successfully
#define JPDFIUM_REPAIR_PARTIAL 2    // Partially repaired; some issues remain
#define JPDFIUM_REPAIR_FAILED (-1)  // Repair failed; document unrecoverable

// PDF Repair operation flags (combinable via bitwise OR)
#define JPDFIUM_REPAIR_NORMALIZE_XREF 0x01  // Normalize cross-reference table
#define JPDFIUM_REPAIR_FIX_STARTXREF 0x02   // Brute-force startxref offset
#define JPDFIUM_REPAIR_FORCE_V14 0x04       // Force PDF 1.4 output

// Image placement position constants (match Java Position enum ordinals)
#define JPDFIUM_POSITION_TOP_LEFT 0
#define JPDFIUM_POSITION_TOP_CENTER 1
#define JPDFIUM_POSITION_TOP_RIGHT 2
#define JPDFIUM_POSITION_MIDDLE_LEFT 3
#define JPDFIUM_POSITION_CENTER 4
#define JPDFIUM_POSITION_MIDDLE_RIGHT 5
#define JPDFIUM_POSITION_BOTTOM_LEFT 6
#define JPDFIUM_POSITION_BOTTOM_CENTER 7
#define JPDFIUM_POSITION_BOTTOM_RIGHT 8

JPDFIUM_EXPORT int32_t jpdfium_init(void) JPDFIUM_NOEXCEPT;

// Renderer selection for jpdfium_init_ex().
// AUTO prefers Skia when the build includes it, else AGG.
#define JPDFIUM_RENDERER_AUTO (-1)
#define JPDFIUM_RENDERER_AGG 0
#define JPDFIUM_RENDERER_SKIA 1

// Initialize PDFium with an explicit renderer (JPDFIUM_RENDERER_*). Skia is
// the default when present; pass AGG to force the legacy backend. Returns
// JPDFIUM_ERR_INVALID when SKIA is requested from a build without it.
// Must be called before any other bridge function.
JPDFIUM_EXPORT int32_t jpdfium_init_ex(int32_t renderer) JPDFIUM_NOEXCEPT;

// Active renderer after init: JPDFIUM_RENDERER_AGG or JPDFIUM_RENDERER_SKIA.
JPDFIUM_EXPORT int32_t jpdfium_active_renderer(void) JPDFIUM_NOEXCEPT;
JPDFIUM_EXPORT void jpdfium_destroy(void) JPDFIUM_NOEXCEPT;

// Raw handle extraction - allows direct FFM calls to PDFium functions.
// These return the raw FPDF_DOCUMENT / FPDF_PAGE pointers as int64_t values.
JPDFIUM_EXPORT int64_t jpdfium_doc_raw_handle(int64_t doc) JPDFIUM_NOEXCEPT;
JPDFIUM_EXPORT int64_t jpdfium_page_raw_handle(int64_t page) JPDFIUM_NOEXCEPT;
JPDFIUM_EXPORT int64_t jpdfium_page_doc_raw_handle(int64_t page) JPDFIUM_NOEXCEPT;

// Create a new, empty document. Caller owns the returned handle
// (jpdfium_doc_close). Unlike merging into a document opened from an
// existing file, page imports into a freshly created document are the
// only reliable base (PDFium's page exporter leaves stale object
// references behind when importing into a document that already has
// content, which can crash the save path).
JPDFIUM_EXPORT int32_t jpdfium_doc_create(int64_t* handle);
JPDFIUM_EXPORT int32_t jpdfium_doc_open(const char* path, int64_t* handle);
JPDFIUM_EXPORT int32_t jpdfium_doc_open_bytes(const uint8_t* data, int64_t len, int64_t* handle);
JPDFIUM_EXPORT int32_t jpdfium_doc_open_bytes_protected(const uint8_t* data, int64_t len,
                                                        const char* password, int64_t* handle);
JPDFIUM_EXPORT int32_t jpdfium_doc_open_protected(const char* path, const char* password,
                                                  int64_t* handle);
JPDFIUM_EXPORT int32_t jpdfium_doc_page_count(int64_t doc, int32_t* count);
JPDFIUM_EXPORT int32_t jpdfium_doc_save(int64_t doc, const char* path);
JPDFIUM_EXPORT int32_t jpdfium_doc_save_bytes(int64_t doc, uint8_t** data, int64_t* len);
// Streaming file save: PDFium serializes straight to a native FILE* via
// FPDF_FILEWRITE (no document-sized memory buffer). max_bytes bounds the
// output (0 = unlimited); the callback aborts mid-write once exceeded.
// out_bytes receives the byte count on success (may be NULL). A failed save
// removes the partial file and never reports success.
JPDFIUM_EXPORT int32_t jpdfium_doc_save_to_file(int64_t doc, const char* path, int64_t max_bytes,
                                                int64_t* out_bytes);
JPDFIUM_EXPORT int32_t jpdfium_doc_set_sanitize_on_save(int64_t doc,
                                                        int32_t enable) JPDFIUM_NOEXCEPT;
JPDFIUM_EXPORT void jpdfium_doc_close(int64_t doc) JPDFIUM_NOEXCEPT;

JPDFIUM_EXPORT int32_t jpdfium_page_open(int64_t doc, int32_t idx, int64_t* handle);
JPDFIUM_EXPORT int32_t jpdfium_page_width(int64_t page, float* width);
JPDFIUM_EXPORT int32_t jpdfium_page_height(int64_t page, float* height);
// Coarse geometry: single handle validation + both dimensions in one call.
// Prefer this over width+height pairs on hot paths: it pays one registry
// probe and one domain admission instead of two.
JPDFIUM_EXPORT int32_t jpdfium_page_info(int64_t page, float* width, float* height);
JPDFIUM_EXPORT void jpdfium_page_close(int64_t page) JPDFIUM_NOEXCEPT;

// Negative dpi renders with transparent background (alpha = 0) at resolution abs(dpi).
// Positive dpi renders over opaque white (0xFFFFFFFF) at resolution dpi.
JPDFIUM_EXPORT int32_t jpdfium_render_page(int64_t page, int32_t dpi, uint8_t** rgba,
                                           int32_t* width, int32_t* height);
JPDFIUM_EXPORT int32_t jpdfium_render_page_flags(int64_t page, int32_t dpi, int32_t flags,
                                                 uint8_t** rgba, int32_t* width,
                                                 int32_t* height) JPDFIUM_NOEXCEPT;
// Render a raw FPDF_PAGE into a caller-provided pixel buffer (stride bytes per
// row, >= width*4). Renderer-aware: with Skia the page is rendered through
// FPDF_RenderPageBitmapWithMatrix into FPDFBitmap_BGRA_Premul and the result
// is unpremultiplied, so callers always receive straight pixels (AGG renders
// straight directly). FPDF_REVERSE_BYTE_ORDER is honored on both renderers.
JPDFIUM_EXPORT int32_t jpdfium_render_page_into(void* fpdf_page, uint8_t* target,
                                                uint64_t target_capacity, int32_t width,
                                                int32_t height, int32_t stride, int32_t flags);
// Same as jpdfium_render_page_into plus FPDF_FFLDraw for the given form
// environment (widget appearances). form may be NULL.
JPDFIUM_EXPORT int32_t jpdfium_render_page_form_into(void* fpdf_page, void* form, uint8_t* target,
                                                     uint64_t target_capacity, int32_t width,
                                                     int32_t height, int32_t stride, int32_t flags);

// Progressive rendering status (matches FPDF_RENDER_* values)
#define JPDFIUM_RENDER_READY 0
#define JPDFIUM_RENDER_TOBECONTINUED 1
#define JPDFIUM_RENDER_DONE 2
#define JPDFIUM_RENDER_FAILED 3

JPDFIUM_EXPORT int32_t jpdfium_render_page_progressive_start(void* fpdf_page, uint8_t* target,
                                                             uint64_t target_capacity,
                                                             int32_t width, int32_t height,
                                                             int32_t stride, int32_t flags,
                                                             void* cancel_flag) JPDFIUM_NOEXCEPT;

JPDFIUM_EXPORT int32_t jpdfium_render_page_progressive_continue(void* fpdf_page,
                                                                void* cancel_flag) JPDFIUM_NOEXCEPT;

JPDFIUM_EXPORT void jpdfium_render_page_progressive_close(void* fpdf_page) JPDFIUM_NOEXCEPT;

JPDFIUM_EXPORT void jpdfium_free_buffer(uint8_t* buffer) JPDFIUM_NOEXCEPT;

// Returns per-character data as a compact JSON array: [{i,u,x,y,w,h,font,size}, ...]
// The caller owns the returned string and must free it with jpdfium_free_string.
JPDFIUM_EXPORT int32_t jpdfium_text_get_chars(int64_t page, char** json);
// Same characters as jpdfium_text_get_chars, packed little-endian instead of JSON:
// int32 char_count, int32 font_count; char_count records of
// {int32 index, int32 unicode, float x, float y, float w, float h, float font_size, int32 font_id};
// then font_count entries of {int32 byte_length, UTF-8 bytes}. font_id indexes that table.
// The caller owns *data and must free it with jpdfium_free_buffer. Returns JPDFIUM_ERR_TOO_LARGE
// when the result would exceed INT32_MAX bytes, the largest a Java byte[] can hold.
JPDFIUM_EXPORT int32_t jpdfium_text_get_chars_packed(int64_t page, uint8_t** data, int64_t* len);
JPDFIUM_EXPORT int32_t jpdfium_text_find(int64_t page, const char* query, char** json);
JPDFIUM_EXPORT void jpdfium_free_string(char* str) JPDFIUM_NOEXCEPT;

JPDFIUM_EXPORT int32_t jpdfium_redact_region(int64_t page, float x, float y, float w, float h,
                                             uint32_t argb,
                                             int32_t remove_content) JPDFIUM_NOEXCEPT;
// Hard crop: removes page objects lying outside the crop rectangle [x,y,x+w,y+h] (PDF coordinates).
// A text word or object that only partly falls outside the crop is preserved whole. An image that
// cannot be erased without changing another surviving placement is also preserved whole; the page
// boxes set by the caller clip the outside part.
JPDFIUM_EXPORT int32_t jpdfium_crop_remove_content(int64_t page, float x, float y, float w,
                                                   float h) JPDFIUM_NOEXCEPT;
// Hard crop with a content-removal margin in PDF points. A non-negative margin
// expands the region whose content is kept: content is removed only when it lies
// wholly outside [x-margin, y-margin, x+w+margin, y+h+margin]. A margin of zero
// preserves every word/object that touches the crop and removes wholly outside
// content (AUTO).
JPDFIUM_EXPORT int32_t jpdfium_crop_remove_content_ex(int64_t page, float x, float y, float w,
                                                      float h, float margin) JPDFIUM_NOEXCEPT;
JPDFIUM_EXPORT int32_t jpdfium_page_mark_redacted(int64_t page) JPDFIUM_NOEXCEPT;
JPDFIUM_EXPORT int32_t jpdfium_page_mark_redaction_incomplete(int64_t page) JPDFIUM_NOEXCEPT;
// Clear the strict-crop failure marker after a full strict-crop audit passes.
// Other unresolved redaction areas on the page are preserved.
JPDFIUM_EXPORT int32_t jpdfium_page_clear_strict_crop_incomplete(int64_t page) JPDFIUM_NOEXCEPT;
// Content redaction. These entry points mutate the page content stream, so a
// failure that already mutated (JPDFIUM_ERR_REDACT_INCOMPLETE) leaves part of the
// original content in place: while such an incomplete redaction is pending, every
// save (jpdfium_doc_save, jpdfium_doc_save_bytes, jpdfium_doc_save_incremental)
// is refused with JPDFIUM_ERR_REDACT_INCOMPLETE, before any other save-state
// error. The state is tracked per page: only a later jpdfium_redact_commit that
// actually applies redactions on the SAME page resolves it (a commit on another
// page does not). Reload the document to discard the state deliberately.
JPDFIUM_EXPORT int32_t jpdfium_redact_pattern(int64_t page, const char* pattern, uint32_t argb,
                                              int32_t remove_content) JPDFIUM_NOEXCEPT;
JPDFIUM_EXPORT int32_t jpdfium_redact_words(int64_t page, const char** words, int32_t wordCount,
                                            uint32_t argb, float padding, int32_t wholeWord,
                                            int32_t useRegex,
                                            int32_t remove_content) JPDFIUM_NOEXCEPT;
// Same as jpdfium_redact_words, with a case-sensitivity switch and an out-param.
// *matchCount receives the number of logical matches found and redacted: a match
// wrapped across lines or columns counts once, even though it is boxed - and
// removed - per line.
JPDFIUM_EXPORT int32_t jpdfium_redact_words_ex(int64_t page, const char** words, int32_t wordCount,
                                               uint32_t argb, float padding, int32_t wholeWord,
                                               int32_t useRegex, int32_t remove_content,
                                               int32_t caseSensitive,
                                               int32_t* matchCount) JPDFIUM_NOEXCEPT;
JPDFIUM_EXPORT int32_t jpdfium_page_flatten(int64_t page) JPDFIUM_NOEXCEPT;
// Same bake, but skips annotations with the no-view flag so the result matches
// what a viewer draws on screen. Used before rasterizing a page.
JPDFIUM_EXPORT int32_t jpdfium_page_flatten_display(int64_t page) JPDFIUM_NOEXCEPT;
JPDFIUM_EXPORT int32_t jpdfium_page_to_image(int64_t doc, int32_t pageIndex, int32_t dpi);
JPDFIUM_EXPORT int32_t jpdfium_doc_rebuild_clean(int64_t doc) JPDFIUM_NOEXCEPT;
JPDFIUM_EXPORT int32_t jpdfium_page_replace_with_jpeg(int64_t doc, int32_t pageIndex,
                                                      const uint8_t* jpegData, int64_t jpegLen,
                                                      float wPt, float hPt) JPDFIUM_NOEXCEPT;

// Document-wide flatten over a file-backed document handle.
//
// jpdfium_doc_flatten_annotations: bakes every drawable annotation/form field into page content
// on every page (FPDFPage_Flatten). Returns JPDFIUM_OK when every page flattened or had nothing to
// do. Flattening rewrites page content in place: the FPDF_PAGE handles stay valid, so this does
// not bump the structural generation.
//
// jpdfium_doc_flatten_annotations_display: same pass, but hides annotations with the no-view flag
// for the bake so the content matches the on-screen view. Used before rasterizing every page.
//
// jpdfium_doc_flatten_to_images: rasterizes every page at `dpi` and replaces its content with the
// resulting image, borrowing one scratch frame from the document. It returns
// JPDFIUM_ERR_CONTENT_MUTATED when a failure happens after an earlier page was already replaced
// (the document no longer matches the one that was opened); a failure before any page was replaced
// reports its own code.
JPDFIUM_EXPORT int32_t jpdfium_doc_flatten_annotations(int64_t doc) JPDFIUM_NOEXCEPT;
JPDFIUM_EXPORT int32_t jpdfium_doc_flatten_annotations_display(int64_t doc) JPDFIUM_NOEXCEPT;
JPDFIUM_EXPORT int32_t jpdfium_doc_flatten_to_images(int64_t doc, int32_t dpi) JPDFIUM_NOEXCEPT;

// Returns JSON: [{"i":0,"ox":10.1,"oy":20.2,"l":10.0,"r":18.0,"b":15.0,"t":27.0}, ...]
JPDFIUM_EXPORT int32_t jpdfium_text_get_char_positions(int64_t page, char** json);

// Annotation-Based Redaction (Mark / Commit pattern)

// Mark phase: create a single REDACT annotation at the given rectangle.
// The annotation is stored in the page's annotation dictionary; the content
// stream is NOT modified.  Returns the annotation index on success.
JPDFIUM_EXPORT int32_t jpdfium_annot_create_redact(int64_t page, float x, float y, float w, float h,
                                                   uint32_t argb,
                                                   int32_t* annot_index) JPDFIUM_NOEXCEPT;

// Mark phase: find all word matches and create REDACT annotations for each.
// Equivalent to jpdfium_redact_words_ex but ONLY creates annotations,
// without modifying the content stream.  Returns the number of annotations
// created in *matchCount: a match wrapped across lines or columns creates one
// annotation per box, so it counts once per box, not once per match.
JPDFIUM_EXPORT int32_t jpdfium_redact_mark_words(int64_t page, const char** words,
                                                 int32_t wordCount, float padding,
                                                 int32_t wholeWord, int32_t useRegex,
                                                 int32_t caseSensitive, uint32_t argb,
                                                 int32_t* matchCount) JPDFIUM_NOEXCEPT;

// Query: return the number of REDACT annotations on the page.
JPDFIUM_EXPORT int32_t jpdfium_annot_count_redacts(int64_t page, int32_t* count) JPDFIUM_NOEXCEPT;

// Query: return all REDACT annotation rects as JSON.
// [{"idx":0,"x":10.0,"y":20.0,"w":50.0,"h":12.0}, ...]
JPDFIUM_EXPORT int32_t jpdfium_annot_get_redacts_json(int64_t page, char** json) JPDFIUM_NOEXCEPT;

// Remove a specific REDACT annotation by its annotation index.
JPDFIUM_EXPORT int32_t jpdfium_annot_remove_redact(int64_t page,
                                                   int32_t annot_index) JPDFIUM_NOEXCEPT;

// Remove all REDACT annotations from the page (undo all marks).
JPDFIUM_EXPORT int32_t jpdfium_annot_clear_redacts(int64_t page) JPDFIUM_NOEXCEPT;

// Commit phase: burn all REDACT annotations on the page using Object Fission.
// This permanently removes content under each REDACT rect and regenerates the
// content stream.  Handles ALL page object types:
//   - Text:    character-level fission (splits text objects, removes only chars
//              inside redaction rects; 3 encoding strategies: Unicode, FreeType
//              GID, WinAnsi)
//   - Image:   overlap-based removal (>70% overlap threshold)
//   - Path:    subpath-level granularity (decomposes into subpaths at MoveTo
//              boundaries, removes redacted subpaths, rebuilds survivors with
//              visual properties preserved)
//   - Shading: bbox-based removal when fully contained in a redaction rect
//   - Form:    recursive descent into Form XObjects with matrix concatenation;
//              removes fully-overlapping forms or individually redacts children
// Paints filled rectangles, removes consumed annotations.  The document handle
// remains valid - no reload required.
// Returns the number of REDACT annotations that were committed in *commitCount.
JPDFIUM_EXPORT int32_t jpdfium_redact_commit(int64_t page, uint32_t argb, int32_t remove_content,
                                             int32_t* commitCount) JPDFIUM_NOEXCEPT;

// Decoder for image encodings PDFium has no codec for (JPEG XL, HEIF, AVIF).
// Redaction calls it to erase part of such an image instead of dropping the
// whole picture. It receives the image bytes and an |out| buffer of |out_len|
// bytes, and returns 1 after filling |out| completely with one frame: an
// 8-byte little-endian [width][height] header, then straight R,G,B,A. Any
// other result keeps the fail-closed fallback (the image is not kept). Only
// bytes that start with a JPEG XL, HEIF or AVIF signature are passed in, and
// only for images of at most 100 million pixels. NULL clears the decoder.
// Thread-safe, but clearing or replacing it does not wait for a decode that
// is already running: keep the old function valid until no redaction that
// could have picked it up is still in progress.
typedef int32_t (*jpdfium_image_decoder_fn)(const uint8_t* data, int64_t len, uint8_t* out,
                                            int64_t out_len);
JPDFIUM_EXPORT void jpdfium_set_image_decoder(jpdfium_image_decoder_fn decoder) JPDFIUM_NOEXCEPT;

// JSON report of the last mandatory sanitize stage (qpdf pass) on a
// redacted save. Caller frees with jpdfium_free_string. Returns "" (empty
// string) when no sanitize has run.
JPDFIUM_EXPORT int32_t jpdfium_doc_sanitize_report(int64_t doc, char** json) JPDFIUM_NOEXCEPT;

// Incremental save: writes only changed objects, document stays live.
JPDFIUM_EXPORT int32_t jpdfium_doc_save_incremental(int64_t doc, uint8_t** data,
                                                    int64_t* len) JPDFIUM_NOEXCEPT;

// Advanced Pattern Engine (PCRE2 JIT)
//
// Compiles redact patterns once to native machine code. Supports lookaheads,
// Unicode word boundaries (\b), and script-aware \w for multilingual PDFs.

// PCRE2 compile flags (combinable via bitwise OR)
#define JPDFIUM_PCRE2_CASELESS 0x00000001
#define JPDFIUM_PCRE2_MULTILINE 0x00000002
#define JPDFIUM_PCRE2_DOTALL 0x00000004
#define JPDFIUM_PCRE2_UTF 0x00000008
#define JPDFIUM_PCRE2_UCP 0x00000010  // Unicode character properties for \w, \d, \b

// Compile a PCRE2 pattern with optional JIT optimization.
// flags: combination of JPDFIUM_PCRE2_* flags (UTF|UCP recommended for multilingual).
// Returns compiled pattern handle via *handle.
JPDFIUM_EXPORT int32_t jpdfium_pcre2_compile(const char* pattern, uint32_t flags, int64_t* handle);

// Find all non-overlapping matches of a compiled pattern in text.
// Returns JSON: [{"start":0,"end":5,"match":"Hello"}, ...]
JPDFIUM_EXPORT int32_t jpdfium_pcre2_match_all(int64_t pattern_handle, const char* text,
                                               char** json_result);

// Free a compiled PCRE2 pattern.
JPDFIUM_EXPORT void jpdfium_pcre2_free(int64_t pattern_handle) JPDFIUM_NOEXCEPT;

// Validate a string as a credit card number using the Luhn algorithm.
// Strips spaces/dashes before validation. Returns 1 if valid, 0 if invalid.
JPDFIUM_EXPORT int32_t jpdfium_luhn_validate(const char* number);

// FlashText Dictionary NER - O(n) keyword matching
//
// Trie-based keyword processor for named-entity dictionary matching.
// Runs in O(n) time regardless of dictionary size (vs. O(n×m) for regex).

// Create a FlashText keyword processor.
JPDFIUM_EXPORT int32_t jpdfium_flashtext_create(int64_t* handle);

// Add a single keyword with its entity label (e.g., keyword="John Smith", label="PERSON").
JPDFIUM_EXPORT int32_t jpdfium_flashtext_add_keyword(int64_t handle, const char* keyword,
                                                     const char* label);

// Add multiple keywords from JSON: [{"keyword":"John Smith","label":"PERSON"}, ...]
JPDFIUM_EXPORT int32_t jpdfium_flashtext_add_keywords_json(int64_t handle, const char* json);

// Find all keyword matches in text. Returns JSON:
// [{"start":0,"end":10,"keyword":"John Smith","label":"PERSON"}, ...]
JPDFIUM_EXPORT int32_t jpdfium_flashtext_find(int64_t handle, const char* text, char** json_result);

// Free the keyword processor and all associated memory.
JPDFIUM_EXPORT void jpdfium_flashtext_free(int64_t handle) JPDFIUM_NOEXCEPT;

// Font Normalization Pipeline (FreeType + HarfBuzz hb-subset)
//
// Stages: Extract -> Classify -> Fix ToUnicode -> Repair /W -> Re-subset -> Re-embed
// All operations use MIT/Apache-2.0 libraries only.

// Font type classification constants
#define JPDFIUM_FONT_TYPE_UNKNOWN 0
#define JPDFIUM_FONT_TYPE_TRUETYPE 1
#define JPDFIUM_FONT_TYPE_CFF 2
#define JPDFIUM_FONT_TYPE_TYPE1 3
#define JPDFIUM_FONT_TYPE_CID 4
#define JPDFIUM_FONT_TYPE_OPENTYPE 5

// Extract raw font data from a text object on a page.
// font_index: zero-based index among distinct fonts on this page.
// Caller must free returned data with jpdfium_free_buffer.
JPDFIUM_EXPORT int32_t jpdfium_font_get_data(int64_t page, int32_t font_index, uint8_t** data,
                                             int64_t* len);

// Classify a font from its raw bytes using FreeType.
// Returns JSON: {"type":"TrueType","sfnt":true,"has_cmap":true,"num_glyphs":245,
//                "units_per_em":2048,"has_kerning":true,"is_subset":true}
JPDFIUM_EXPORT int32_t jpdfium_font_classify(const uint8_t* data, int64_t len, char** json);

// Per-codepoint glyph coverage using the font's charmap.
// out_covered[i] is 1 when the font has a glyph for codepoints[i], else 0.
// Used to decide rewrite-vs-regenerate before editing text with a font.
JPDFIUM_EXPORT int32_t jpdfium_font_covers_text(const uint8_t* data, int64_t len,
                                                const int32_t* codepoints, int32_t count,
                                                uint8_t* out_covered);

// Shape UTF-8 text with a font program via HarfBuzz.
// Returns a flat JSON array, one object per glyph:
// [{"g":gid,"ax":x_advance,"ay":y_advance,"dx":x_offset,"dy":y_offset,"cluster":byte_index,
//   "f":flags}]
// Advances and offsets are 26.6 fractional points at font_size. `flags` carries
// HarfBuzz glyph flags (bit 0: UNSAFE_TO_BREAK, bit 1: UNSAFE_TO_CONCAT when the
// HarfBuzz build supports it). Caller frees *json.
JPDFIUM_EXPORT int32_t jpdfium_text_shape(const uint8_t* font_data, int64_t font_len,
                                          const char* utf8_text, float font_size, char** json);

// Packed shaping output for the Rust HarfBuzz backend. Only defined when the
// bridge is built with JPDFIUM_HAS_RUST_HARFBUZZ.
JPDFIUM_EXPORT int32_t jpdfium_text_shape_packed(const uint8_t* font_data, int64_t font_len,
                                                 const char* utf8_text, float font_size, void** out,
                                                 int32_t* count);
// Verify that editing UTF-8 text at a shaping boundary is shape-safe, using
// the same re-shape-and-compare approach as `hb-shape --verify` (empirical, so
// it is authoritative where HarfBuzz's conservative UNSAFE_TO_BREAK /
// UNSAFE_TO_CONCAT glyph flags only predict):
//   mode 0: would splitting the text at byte offset `a` change the shaping?
//   mode 1: would removing the span [a, b) change the surviving glyphs?
// Offsets are byte indexes into utf8_text and must land on cluster starts.
// Returns JSON:
// {"safe":bool,"mode":n,"reason":"...","diff":n,"full_glyphs":n,"part_glyphs":n,
//  "hb_predicted":bool,"unsafe_break_glyphs":n,"unsafe_concat_glyphs":n}
// `diff` is the first differing glyph index (-1 when none). Caller frees *json.
JPDFIUM_EXPORT int32_t jpdfium_shape_verify(const uint8_t* font_data, int64_t font_len,
                                            const char* utf8_text, int32_t mode, int32_t a,
                                            int32_t b, char** json);

// Fix /ToUnicode CMap for all fonts on a page using the font's internal cmap table.
// This is the most critical step for reliable auto-redact: wrong ToUnicode -> wrong text
// extraction -> patterns miss -> redact silently fails.
// Returns the number of fonts repaired via *fonts_fixed.
JPDFIUM_EXPORT int32_t jpdfium_font_fix_tounicode(int64_t doc, int32_t page_index,
                                                  int32_t* fonts_fixed);

// Repair /W (glyph width) tables using FreeType's authoritative advance widths.
// Wrong widths cause text drift after editing and inaccurate redact box coordinates.
// Returns the number of fonts repaired via *fonts_fixed.
JPDFIUM_EXPORT int32_t jpdfium_font_repair_widths(int64_t doc, int32_t page_index,
                                                  int32_t* fonts_fixed);

// Run the full font normalization pipeline on all fonts on a page:
// 1. Fix /ToUnicode  2. Repair /W  3. Normalize Type1->OTF  4. Re-subset
// Returns JSON summary: {"fonts_processed":3,"tounicode_fixed":2,"widths_repaired":1,...}
JPDFIUM_EXPORT int32_t jpdfium_font_normalize_page(int64_t doc, int32_t page_index, char** json);

// Re-subset a font using HarfBuzz hb-subset.
// Retains only the given Unicode codepoints. If retain_gids is non-zero,
// uses HB_SUBSET_FLAGS_RETAIN_GIDS to keep original GIDs (critical for
// existing content streams to continue referencing correct glyphs).
// Caller must free out_data with jpdfium_free_buffer.
JPDFIUM_EXPORT int32_t jpdfium_font_subset(const uint8_t* font_data, int64_t font_len,
                                           const uint32_t* codepoints, int32_t num_codepoints,
                                           int32_t retain_gids, uint8_t** out_data,
                                           int64_t* out_len);

// Glyph-Level Redaction (HarfBuzz + ICU4C + libunibreak)
//
// Character-precise redaction that handles ligatures, RTL text, and
// combining characters correctly.
//
// Pipeline: FPDFText_GetCharBox -> hb_shape (ligature clusters) ->
//           ICU BiDi (visual order) -> libunibreak (grapheme clusters) ->
//           FPDFPageObj_CreateNewRect -> qpdf stream rebuild

// Glyph-aware redaction configuration flags (combinable via bitwise OR)
#define JPDFIUM_GLYPH_LIGATURE_AWARE 0x0001  // HarfBuzz cluster mapping for ligatures
#define JPDFIUM_GLYPH_BIDI_AWARE 0x0002      // ICU BiDi visual order resolution
#define JPDFIUM_GLYPH_GRAPHEME_SAFE 0x0004   // libunibreak grapheme cluster boundaries
#define JPDFIUM_GLYPH_REMOVE_STREAM 0x0008   // qpdf structural content removal
#define JPDFIUM_GLYPH_ALL 0x000F             // all features enabled

// Advanced glyph-aware redaction.
// flags: combination of JPDFIUM_GLYPH_* flags.
// Returns match count via *match_count and detailed JSON result via *result_json.
// JSON: [{"word":"secret","page_matches":[{"start":10,"end":16,
//         "glyphs":[{"gid":42,"cluster":0,"x":10.0,"y":20.0,"advance":8.5},...],
//         "rect":{"x":10.0,"y":15.0,"w":48.0,"h":14.0}},...]}]
JPDFIUM_EXPORT int32_t jpdfium_redact_glyph_aware(int64_t page, const char** words,
                                                  int32_t word_count, uint32_t argb, float padding,
                                                  uint32_t flags, int32_t* match_count,
                                                  char** result_json);

// XMP Metadata Redaction (pugixml + qpdf)
//
// Redacting visible text is not enough - PDF XMP metadata and /Info dictionary
// often echo the same PII (author, creator, producer, subject, keywords).

// Redact XMP metadata fields whose values match any of the given PCRE2 patterns.
// Scans <xmp:Author>, <dc:creator>, <pdf:Producer>, <dc:description>, etc.
// Returns the number of fields blanked via *fields_redacted.
JPDFIUM_EXPORT int32_t jpdfium_xmp_redact_patterns(int64_t doc, const char** patterns,
                                                   int32_t pattern_count, int32_t* fields_redacted);

// Three-phase metadata redaction for callers that must release PDFium
// admission while qpdf runs. Snapshot and commit touch PDFium and must run
// under the execution domain; file does not touch PDFium and may run outside.
// All returned paths are owned by the caller (free with jpdfium_free_string).
JPDFIUM_EXPORT int32_t jpdfium_xmp_redact_snapshot(int64_t doc, char** path,
                                                   int64_t* mutation_revision);
JPDFIUM_EXPORT int32_t jpdfium_xmp_redact_file(const char* input_path, const char** patterns,
                                               int32_t pattern_count, char** output_path,
                                               int32_t* fields_redacted);
JPDFIUM_EXPORT int32_t jpdfium_xmp_redact_commit(int64_t doc, const char* output_path,
                                                 int64_t mutation_revision,
                                                 int32_t* fields_redacted);

// Strip specific /Info dictionary entries by key (e.g., "Author", "Creator", "Producer").
// The document is serialized and reloaded in memory, so it must stay within
// INT32_MAX bytes; larger documents fail with JPDFIUM_ERR_TOO_LARGE.
// jpdfium_qpdf_set_docinfo_file edits /Info on a file without that limit.
JPDFIUM_EXPORT int32_t jpdfium_metadata_strip(int64_t doc, const char** keys, int32_t key_count);

// Strip ALL metadata from the document: /Info dictionary + XMP stream + /MarkInfo.
// The nuclear option for metadata-clean redaction.
// Serialized in memory: JPDFIUM_ERR_TOO_LARGE above INT32_MAX bytes.
JPDFIUM_EXPORT int32_t jpdfium_metadata_strip_all(int64_t doc);

// Strip embedded font resources from all pages using qpdf resource dictionary manipulation.
// Removes /Font from each page's /Resources dict and garbage-collects orphaned font streams.
// Returns the number of font entries removed via *fonts_removed.
// Serialized in memory: JPDFIUM_ERR_TOO_LARGE above INT32_MAX bytes.
JPDFIUM_EXPORT int32_t jpdfium_strip_fonts(int64_t doc, int32_t* fonts_removed);

// ICU4C Text Processing
//
// Unicode-aware text processing primitives needed for semantic redaction:
// normalization (NFC/NFD), sentence segmentation, and BiDi reordering.

// Unicode NFC normalization (canonical decomposition + canonical composition).
// Essential before CMap generation and before pattern matching on extracted text.
// Caller must free *result with jpdfium_free_string.
JPDFIUM_EXPORT int32_t jpdfium_icu_normalize_nfc(const char* text, char** result);

// Segment text into sentences using ICU BreakIterator.
// Returns JSON array of sentence boundaries: [{"start":0,"end":42,"text":"First sentence."},...]
// Caller must free *json_result with jpdfium_free_string.
JPDFIUM_EXPORT int32_t jpdfium_icu_break_sentences(const char* text, char** json_result);

// Resolve BiDi text to visual display order using ICU UBiDi.
// Needed to compute correct redact box coordinates for RTL/mixed-direction text.
// Caller must free *result with jpdfium_free_string.
JPDFIUM_EXPORT int32_t jpdfium_icu_bidi_reorder(const char* text, char** result);

// PDF Repair Pipeline
//
// Multi-stage structural repair: qpdf XRef rebuild -> startxref brute-force ->
// PDFio third-opinion fallback. Returns repaired bytes via *output.
// Caller must free *output with jpdfium_free_buffer.
JPDFIUM_EXPORT int32_t jpdfium_repair_pdf(const uint8_t* input, int64_t inputLen, uint8_t** output,
                                          int64_t* outputLen, int32_t flags);

// Inspect a PDF for structural damage without modifying it.
// Returns JSON diagnostic report via *diagnosticJson.
// Caller must free *diagnosticJson with jpdfium_free_string.
JPDFIUM_EXPORT int32_t jpdfium_repair_inspect(const uint8_t* input, int64_t inputLen,
                                              char** diagnosticJson);

// In-process qpdf structural optimization (FFM, no CLI).
// Returns optimized bytes via *output (caller frees with jpdfium_free_buffer).
// rc: 0 = ok, 3 = ok with warnings, negative = failure.
//
// Flag bits (OR together):
#define JPDFIUM_QPDF_LINEARIZE 0x01
#define JPDFIUM_QPDF_RECOMPRESS_FLATE 0x02
#define JPDFIUM_QPDF_COMPRESS_STREAMS 0x04
#define JPDFIUM_QPDF_PRESERVE_UNREFERENCED 0x08
#define JPDFIUM_QPDF_NORMALIZE_CONTENT 0x10
// QDF output, equivalent to qpdf --qdf.
#define JPDFIUM_QPDF_QDF 0x20
// Page-resource cleanup, equivalent to --remove-unreferenced-resources=yes.
#define JPDFIUM_QPDF_REMOVE_UNREFERENCED_RESOURCES 0x40
// Image pass, equivalent to --optimize-images; jpegQuality < 0 keeps DCT data.
#define JPDFIUM_QPDF_OPTIMIZE_IMAGES 0x80
// Replace image XObjects whose dictionary and raw stream bytes are identical.
#define JPDFIUM_QPDF_DEDUPLICATE_IMAGES 0x100
// Re-encode 1-bit DeviceGray images as CCITT Group 4 when smaller.
#define JPDFIUM_QPDF_CCITT_G4 0x200
// Re-encode 1-bit DeviceGray images as JBIG2 when smaller.
#define JPDFIUM_QPDF_JBIG2 0x400
// Subset already-embedded TrueType/OpenType fonts in-place.
#define JPDFIUM_QPDF_SUBSET_FONTS 0x800
// objectStreamMode: 0=disable,1=preserve,2=generate,-1=default
// streamDataMode:   0=uncompress,1=preserve,2=compress,-1=default
// decodeLevel:      0=none,1=generalized,2=specialized,3=all,-1=default
// compressionLevel: 1..9, -1 default (0 is a legacy alias). Levels are
// process-global, so level-setting writers serialize.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_optimize(const uint8_t* input, int64_t inputLen,
                                             uint8_t** output, int64_t* outputLen, int32_t flags,
                                             int32_t compressionLevel, int32_t objectStreamMode,
                                             int32_t streamDataMode, int32_t decodeLevel);

// File-backed optimize; no document-sized buffer.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_optimize_file(const char* in_path, const char* out_path,
                                                  int32_t flags, int32_t objectStreamMode,
                                                  int32_t streamDataMode, int32_t decodeLevel);

// Optimize with explicit JPEG quality; jpegQuality < 0 keeps DCT data.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_optimize_ex(const uint8_t* input, int64_t inputLen,
                                                uint8_t** output, int64_t* outputLen, int32_t flags,
                                                int32_t compressionLevel, int32_t objectStreamMode,
                                                int32_t streamDataMode, int32_t decodeLevel,
                                                int32_t jpegQuality);

// File-backed extended optimize; accepts a compression level.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_optimize_ex_file(const char* in_path, const char* out_path,
                                                     int32_t flags, int32_t compressionLevel,
                                                     int32_t objectStreamMode,
                                                     int32_t streamDataMode, int32_t decodeLevel,
                                                     int32_t jpegQuality);

// Inspect structure as JSON; caller frees *json with jpdfium_free_string.
// A missing password yields {"status":"password_required"}.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_inspect(const uint8_t* input, int64_t inputLen,
                                            const char* password, char** json);

// File-backed inspect; no document-sized buffer.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_inspect_file(const char* in_path, const char* password,
                                                 char** json);

// Report every font dictionary in the document, including fonts that only
// exist in unused resource dictionaries or AcroForm /DR. Returns a JSON array;
// caller frees *json with jpdfium_free_string.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_inspect_fonts(const uint8_t* input, int64_t inputLen,
                                                  char** json);

// File-backed font inventory; no document-sized buffer.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_inspect_fonts_file(const char* in_path, char** json);

// PDF/A conformance part from the parsed catalog: *outPart is -1 when no
// claim is present, 1 for PDF/A-1, 2 for PDF/A-2 or later. Unlike a raw byte
// sweep this is object-stream and Flate aware: a catalog (with its /Metadata
// reference) compressed into an object stream is still read. Returns 0 on
// success (including "no claim"), -1 when the input cannot be parsed; the
// claim is then unknown and callers must not treat the file as PDF/A.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_pdfa_part(const uint8_t* input, int64_t inputLen,
                                              int32_t* outPart);

// Update/remove /Info entries; NULL value removes a key. Caller frees *output.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_set_docinfo(const uint8_t* input, int64_t inputLen,
                                                const char* const* keys, const char* const* values,
                                                int32_t count, const char* password,
                                                uint8_t** output, int64_t* outputLen);

// File-backed /Info update; caller should pass a staging path.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_set_docinfo_file(const char* in_path, const char* out_path,
                                                     const char* const* keys,
                                                     const char* const* values, int32_t count,
                                                     const char* password);

// Rewrite a file with an exact PDF version and no catalog /Version override.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_force_version_file(const char* in_path, const char* out_path,
                                                       const char* version);

// Rewrite a PDF with an exact base version and no catalog /Version override in memory.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_force_version(const uint8_t* input, int64_t inputLen,
                                                  const char* version, uint8_t** output,
                                                  int64_t* outputLen);

// Replace the stream behind a matching /BaseFont font descriptor.
// Retained for ABI compatibility; new code should use jpdfium_qpdf_embed_fonts.
// Caller frees *output with jpdfium_free_buffer.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_replace_font_stream(const uint8_t* input, int64_t inputLen,
                                                        const char* baseFont,
                                                        const uint8_t* fontData, int64_t fontLen,
                                                        uint8_t** output, int64_t* outputLen);

// Embed font programs into fonts whose /BaseFont matches names[i] exactly, in one pass.
// flags: bit 0 (0x1) = onlyMissing, bit 1 (0x2) = stripSignatures; < 0 replaces only existing
// embedded programs. Caller frees *output with jpdfium_free_buffer.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_embed_fonts(const uint8_t* input, int64_t inputLen,
                                                int32_t count, const char* const* names,
                                                const uint8_t* const* fonts,
                                                const int64_t* fontLens, int32_t flags,
                                                uint8_t** output, int64_t* outputLen);

// File-backed form of jpdfium_qpdf_embed_fonts: reads in_path and writes out_path,
// so callers do not materialize the PDF bytes in the Java heap.
// flags: bit 0 (0x1) = onlyMissing, bit 1 (0x2) = stripSignatures.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_embed_fonts_file(const char* in_path, const char* out_path,
                                                     int32_t count, const char* const* names,
                                                     const uint8_t* const* fonts,
                                                     const int64_t* fontLens, int32_t flags);

// Subset already-embedded TrueType/OpenType fonts in-place using HarfBuzz
// RETAIN_GIDS. Returns 0 when at least one font was subsetted (*output populated),
// 1 when no font needed subsetting (*output is NULL), negative on error.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_subset_fonts(const uint8_t* input, int64_t inputLen,
                                                 int32_t subsetTagged, uint8_t** output,
                                                 int64_t* outputLen, int32_t* fontsSubset);

// In-process qpdf structural sanitization (FFM, no CLI).
// Scrubs metadata/info/structure, JavaScript actions, embedded files, AcroForm
// widgets, and flattens annotations. Does NOT do visual redaction (removing
// text from content streams) -- that is the pdfium side's job and should run
// first; this cleans up the secondary copies redaction leaves behind.
// Returns sanitized bytes via *output (caller frees with jpdfium_free_buffer).
//
// Flag bits (OR together):
#define JPDFIUM_SANITIZE_METADATA 0x01     // drop /Metadata from catalog
#define JPDFIUM_SANITIZE_INFO 0x02         // drop /Info trailer dict
#define JPDFIUM_SANITIZE_STRUCTURE 0x04    // drop /StructTreeRoot (tagged PDF)
#define JPDFIUM_SANITIZE_JAVASCRIPT 0x08   // drop /OpenAction, /AA, /Names/JavaScript
#define JPDFIUM_SANITIZE_ATTACHMENTS 0x10  // drop embedded files
#define JPDFIUM_SANITIZE_ACROFORM 0x20     // drop /AcroForm + widget annotations
#define JPDFIUM_SANITIZE_FLATTEN 0x40      // flatten annotations
JPDFIUM_EXPORT int32_t jpdfium_qpdf_sanitize(const uint8_t* input, int64_t inputLen,
                                             uint8_t** output, int64_t* outputLen, int32_t flags);

// File-backed sanitize: parses from disk, writes straight to disk. No
// document-sized buffer exists on either side. On failure a partial out_path
// may exist and should be removed by the caller.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_sanitize_file(const char* in_path, const char* out_path,
                                                  int32_t flags);

// QPDF In-Process Document Merging
// Losslessly merges multiple PDF files in memory into a single document with
// automatic object deduplication and shared resource management.
// Returns merged PDF bytes via *output. Caller frees with jpdfium_free_buffer.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_merge(const uint8_t* const* inputs, const int64_t* inputLens,
                                          int32_t count, uint8_t** output, int64_t* outputLen);

// QPDF File-Backed Document Merging
// Same as jpdfium_qpdf_merge but reads inputs from disk and writes the result
// straight to out_path. No document bytes cross the FFI boundary, so merging
// multi-gigabyte inputs needs only native-side memory. Returns 0 on success.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_merge_files(const char* const* paths, int32_t count,
                                                const char* out_path);

// QPDF In-Process Page Extraction
// Losslessly extracts the specified zero-based pages into a new document.
// Returns extracted PDF bytes via *output. Caller frees with jpdfium_free_buffer.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_extract_pages(const uint8_t* input, int64_t inputLen,
                                                  const int32_t* pageIndices, int32_t pageCount,
                                                  uint8_t** output, int64_t* outputLen);

// QPDF File-Backed Page Extraction
// Same as jpdfium_qpdf_extract_pages but reads from in_path and writes
// straight to out_path. Returns 0 on success.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_extract_pages_file(const char* in_path,
                                                       const int32_t* pageIndices,
                                                       int32_t pageCount, const char* out_path);

JPDFIUM_EXPORT int32_t jpdfium_qpdf_extract_ranges_files(const char* in_path,
                                                         const int32_t* firstPages,
                                                         const int32_t* lastPages,
                                                         int32_t rangeCount,
                                                         const char* const* out_paths);

// QPDF In-Process Encryption & Decryption
#define JPDFIUM_PERM_PRINT_LOW 0x0004
#define JPDFIUM_PERM_MODIFY 0x0008
#define JPDFIUM_PERM_EXTRACT 0x0010
#define JPDFIUM_PERM_ANNOTATE 0x0020
#define JPDFIUM_PERM_FILL_FORMS 0x0100
#define JPDFIUM_PERM_ACCESSIBILITY 0x0200
#define JPDFIUM_PERM_ASSEMBLE 0x0400
#define JPDFIUM_PERM_PRINT_HIGH 0x0800
#define JPDFIUM_PERM_ALL 0x0F3C

// Encrypt a PDF using AES-256 (keyLength=256 / R6) or AES-128 (keyLength=128 / R5).
// Returns encrypted PDF bytes via *output. Caller frees with jpdfium_free_buffer.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_encrypt(const uint8_t* input, int64_t inputLen,
                                            const char* userPassword, const char* ownerPassword,
                                            int32_t permissions, int32_t keyLength,
                                            uint8_t** output, int64_t* outputLen);

// Decrypt a PDF removing all password security.
// Returns decrypted PDF bytes via *output. Caller frees with jpdfium_free_buffer.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_decrypt(const uint8_t* input, int64_t inputLen,
                                            const char* password, uint8_t** output,
                                            int64_t* outputLen);

// File-backed encrypt/decrypt: parse from disk, write straight to disk. No
// document-sized buffer exists on either side. On failure a partial out_path
// may exist and should be removed by the caller.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_encrypt_file(const char* in_path, const char* out_path,
                                                 const char* userPassword,
                                                 const char* ownerPassword, int32_t permissions,
                                                 int32_t keyLength);
JPDFIUM_EXPORT int32_t jpdfium_qpdf_decrypt_file(const char* in_path, const char* out_path,
                                                 const char* password);

// Copy an encrypted source PDF's protection onto an unencrypted input PDF by
// reusing the source's encryption dictionary verbatim (both O/U keys, the
// permission flags and the security revision), so a second password that the
// caller does not know is still retained. Either source password is sufficient;
// an empty password is accepted when the source permits it. The input must be
// unencrypted and the source encrypted, otherwise this returns nonzero without
// publishing protection. Writes straight to out_path; on failure a partial
// out_path may exist and should be removed by the caller.
JPDFIUM_EXPORT int32_t jpdfium_qpdf_copy_encryption_file(const char* in_path, const char* out_path,
                                                         const char* source_path,
                                                         const char* password);

// Brotli Codec (PDF 2.0+ /BrotliDecode streams)
//
// Decompress /BrotliDecode streams and optionally transcode to /FlateDecode
// for backward compatibility with pre-PDF-2.0 viewers.

// Decompress a Brotli-compressed stream.
// Returns decompressed bytes via *output. Caller must free with jpdfium_free_buffer.
JPDFIUM_EXPORT int32_t jpdfium_brotli_decode(const uint8_t* compressed, int64_t compressedLen,
                                             uint8_t** output, int64_t* outputLen);

// Transcode Brotli -> FlateDecode (decompress + zlib recompress).
// Returns flate-compressed bytes via *flateOutput. Caller must free with jpdfium_free_buffer.
JPDFIUM_EXPORT int32_t jpdfium_brotli_to_flate(const uint8_t* compressed, int64_t compressedLen,
                                               uint8_t** flateOutput, int64_t* flateLen);

// PDFio Structural Repair
//
// Third-opinion XRef repair using PDFio's independent parser.

// Attempt to repair a PDF using PDFio's XRef recovery.
// Returns repaired bytes via *output and recovered page count via *pagesRecovered.
// Caller must free *output with jpdfium_free_buffer.
JPDFIUM_EXPORT int32_t jpdfium_pdfio_try_repair(const uint8_t* input, int64_t inputLen,
                                                uint8_t** output, int64_t* outputLen,
                                                int32_t* pagesRecovered);

// lcms2 ICC Color Profile Validation
//
// Validates /ICCBased profile streams and generates standard replacements
// for corrupted profiles.

// Validate an ICC color profile byte stream.
// Returns JSON validation result via *json. Caller must free with jpdfium_free_string.
JPDFIUM_EXPORT int32_t jpdfium_validate_icc_profile(const uint8_t* data, int64_t len,
                                                    int32_t expectedComponents, char** json);

// Generate a standard replacement ICC profile for the given component count.
// numComponents: 1=Gray, 3=sRGB, 4=CMYK.
// Returns profile bytes via *output. Caller must free with jpdfium_free_buffer.
JPDFIUM_EXPORT int32_t jpdfium_generate_replacement_icc(int32_t numComponents, uint8_t** output,
                                                        int64_t* outputLen);

// OpenJPEG JPEG2000 Stream Validation
//
// Validates /JPXDecode (JPEG2000) streams with non-strict parsing for
// partial bitstream recovery.

// Validate a JPEG2000 stream.
// Returns JSON validation result via *json. Caller must free with jpdfium_free_string.
JPDFIUM_EXPORT int32_t jpdfium_validate_jpx_stream(const uint8_t* data, int64_t len, char** json);

// Decode a JPEG2000 stream to raw interleaved pixels.
// Returns raw pixel bytes via *output, plus dimensions and component count.
// Caller must free *output with jpdfium_free_buffer.
JPDFIUM_EXPORT int32_t jpdfium_jpx_to_raw(const uint8_t* data, int64_t len, uint8_t** output,
                                          int64_t* outputLen, int32_t* width, int32_t* height,
                                          int32_t* components);

// Image to PDF Conversion
//
// Create PDF documents from image data. Supports raw RGBA (format=3, with
// 8-byte [width][height] header), auto-detect (format=0), PNG (format=1),
// and JPEG (format=2).

// Create a new PDF document with a single image page.
// Returns bridge document handle via *doc_handle.
JPDFIUM_EXPORT int32_t jpdfium_image_to_pdf(const uint8_t* image_data, int64_t image_len,
                                            float page_width, float page_height, float margin,
                                            int32_t position, int32_t image_format,
                                            int64_t* doc_handle);

// Append an image page to an existing document at insert_at_index (-1 = append).
JPDFIUM_EXPORT int32_t jpdfium_doc_add_image_page(int64_t doc_handle, const uint8_t* image_data,
                                                  int64_t image_len, float page_width,
                                                  float page_height, float margin, int32_t position,
                                                  int32_t image_format, int32_t insert_at_index);

// DeviceCMYK Colour Conversion
//
// Vector CMYK needs the JPDFium PDFium patch, images a CMYK JPEG encoder, and
// output intents are injected with qpdf. Without an ICC profile the pixel math
// is plain GCR; callers that pass an ICC profile share one RGB->CMYK LUT
// between the Java vector path and the native image path.

// Capability bits reported by jpdfium_color_capabilities.
#define JPDFIUM_COLOR_CAP_CMYK_VECTOR (0x01)    // PDFium CMYK setters available
#define JPDFIUM_COLOR_CAP_CMYK_IMAGE (0x02)     // Rust CMYK JPEG encoder available
#define JPDFIUM_COLOR_CAP_OUTPUT_INTENT (0x04)  // qpdf OutputIntents injection available

// Flags for jpdfium_color_page_images_to_cmyk.
#define JPDFIUM_COLOR_IMAGE_NO_GCR (0x01)            // keep pure CMY (do not extract K)
#define JPDFIUM_COLOR_IMAGE_STRICT (0x02)            // fail on the first unconvertible image
#define JPDFIUM_COLOR_IMAGE_CONVERT_LOSSLESS (0x04)  // convert Flate/other lossless sources

// Probe which CMYK conversion paths this build supports.
JPDFIUM_EXPORT uint32_t jpdfium_color_capabilities(void) JPDFIUM_NOEXCEPT;

// Encode raw 8-bit samples to a DeviceCMYK JPEG (components: 1 = gray, 3 = RGB);
// returns JPEG bytes in *out_ptr, freed with jpdfium_free_buffer.
JPDFIUM_EXPORT int32_t jpdfium_color_samples_to_cmyk_jpeg(const uint8_t* samples,
                                                          int64_t samples_len, int32_t width,
                                                          int32_t height, int32_t components,
                                                          int32_t quality, int32_t flags,
                                                          uint8_t** out_ptr, int64_t* out_len);

// Re-encode every eligible image XObject on one page to DeviceCMYK JPEG and
// return the count in *out_converted; ineligible images are skipped. By default
// only DCT/JPEG sources are converted, so lossless Flate artwork is preserved;
// pass JPDFIUM_COLOR_IMAGE_CONVERT_LOSSLESS to opt in to converting those too.
JPDFIUM_EXPORT int32_t jpdfium_color_page_images_to_cmyk(int64_t doc_handle, int32_t page_index,
                                                         int32_t quality, int32_t flags,
                                                         int64_t* out_converted);

// Variant of jpdfium_color_page_images_to_cmyk that maps RGB pixels through a
// shared grid^3*4 byte RGB->CMYK LUT (grid 2..256). This is the same LUT the
// Java vector path uses, so a vector fill and an image pixel with the same sRGB
// components receive the same ink values.
JPDFIUM_EXPORT int32_t jpdfium_color_page_images_to_cmyk_ex(int64_t doc_handle, int32_t page_index,
                                                            int32_t quality, int32_t flags,
                                                            const uint8_t* lut, int32_t lut_grid,
                                                            int64_t* out_converted);

// Convert every eligible image in the document in one pass. Images are
// encoded before any page is mutated, so an image shared by several pages is
// still converted on each page instead of being skipped after the first edit.
JPDFIUM_EXPORT int32_t jpdfium_color_document_images_to_cmyk_ex(int64_t doc_handle, int32_t quality,
                                                                int32_t flags, const uint8_t* lut,
                                                                int32_t lut_grid,
                                                                int64_t* out_converted);

// Merge the document /OutputIntents entry (subtype defaults to GTS_PDFX):
// intents with the same /S are replaced, unrelated intents are preserved.
// Returns PDF bytes in *output, freed with jpdfium_free_buffer.
JPDFIUM_EXPORT int32_t jpdfium_color_output_intent_bytes(const uint8_t* input, int64_t input_len,
                                                         const uint8_t* icc, int64_t icc_len,
                                                         const char* subtype,
                                                         const char* condition_identifier,
                                                         const char* info, uint8_t** output,
                                                         int64_t* output_len);

// File-to-file variant of jpdfium_color_output_intent_bytes.
JPDFIUM_EXPORT int32_t jpdfium_color_output_intent_file(const char* in_path, const char* out_path,
                                                        const uint8_t* icc, int64_t icc_len,
                                                        const char* subtype,
                                                        const char* condition_identifier,
                                                        const char* info);

// PDF/X metadata bootstrap: merge a GTS_PDFX output intent and create/update
// the catalog XMP metadata with |version| (for example "PDF/X-4") and
// |conformance| (for example "PDF/X-4"). This does not certify PDF/X
// compliance. Returns PDF bytes in *output.
JPDFIUM_EXPORT int32_t jpdfium_color_pdfx_bytes(const uint8_t* input, int64_t input_len,
                                                const uint8_t* icc, int64_t icc_len,
                                                const char* version, const char* conformance,
                                                const char* condition_identifier, const char* info,
                                                uint8_t** output, int64_t* output_len);

// File-to-file variant of jpdfium_color_pdfx_bytes.
JPDFIUM_EXPORT int32_t jpdfium_color_pdfx_file(const char* in_path, const char* out_path,
                                               const uint8_t* icc, int64_t icc_len,
                                               const char* version, const char* conformance,
                                               const char* condition_identifier, const char* info);

#define JPDFIUM_PDFX_CONVERT_COLOURS (0x01)
#define JPDFIUM_PDFX_CONVERT_IMAGES (0x02)
#define JPDFIUM_PDFX_NEUTRALS_TO_BLACK (0x04)
#define JPDFIUM_PDFX_CONVERT_SPECIAL (0x08)
#define JPDFIUM_PDFX_STRICT_IMAGES (0x10)
#define JPDFIUM_PDFX_ALLOW_STRIP_OC (0x20)

JPDFIUM_EXPORT int32_t jpdfium_pdfx_prepare_bytes(const uint8_t* input, int64_t input_len,
                                                  int32_t level, const uint8_t* lut,
                                                  int32_t lut_grid, int32_t flags, int32_t quality,
                                                  uint8_t** output, int64_t* output_len,
                                                  char* message, int32_t message_cap);

JPDFIUM_EXPORT int32_t jpdfium_pdfx_prepare_file(const char* in_path, const char* out_path,
                                                 int32_t level, const uint8_t* lut,
                                                 int32_t lut_grid, int32_t flags, int32_t quality,
                                                 char* message, int32_t message_cap);

// N-Up Layout
//
// Tile multiple source pages onto a single output page using FPDF_ImportNPagesToOne.

// Create an N-up layout from a source document.
// srcDoc: raw FPDF_DOCUMENT pointer (obtained via jpdfium_doc_raw_handle).
// Returns PDF bytes of the N-up document via *output.
// Caller must free *output with jpdfium_free_buffer. Output above INT32_MAX
// bytes, the largest a Java byte[] can hold, fails with JPDFIUM_ERR_TOO_LARGE;
// use NUpLayout.saveTo for larger file-backed output.
JPDFIUM_EXPORT int32_t jpdfium_import_n_pages_to_one(void* srcDoc, float outputWidth,
                                                     float outputHeight, int32_t cols, int32_t rows,
                                                     uint8_t** output, int64_t* outputLen);

// Signatures (read-only inspection via the EmbedPDF signature model).

// Number of signature fields (signed or unsigned).
JPDFIUM_EXPORT int32_t jpdfium_signature_count(int64_t doc, int32_t* count);

// Number of byte revisions in the loaded document (-1 when indeterminate).
JPDFIUM_EXPORT int32_t jpdfium_signature_revision_count(int64_t doc, int32_t* count);

// Flat JSON with the signature field facts: fieldName, signed, kind, coverage,
// revisionIndex, br0..br3, docMdpPermission, catalogCertification,
// revisionChainValid, filter, subFilter, name, reason, location, contactInfo,
// signingTime, contentsLength. Caller frees with jpdfium_free_string.
JPDFIUM_EXPORT int32_t jpdfium_signature_info(int64_t doc, int32_t index, char** json);

// Digest of the signature's /ByteRange (algorithm: 0=SHA1, 1=SHA256,
// 2=SHA384, 3=SHA512). Caller frees with jpdfium_free_buffer.
JPDFIUM_EXPORT int32_t jpdfium_signature_digest(int64_t doc, int32_t index, int32_t algorithm,
                                                uint8_t** digest, int64_t* len);

// Rust-powered compression, repair, and image resize functions.
// Declared in a separate header for clarity; included here so jextract and
// callers only need to include jpdfium.h.
#include "jpdfium_rust.h"

#ifdef __cplusplus
}
#endif
