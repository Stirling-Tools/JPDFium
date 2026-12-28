# Native fuzz targets

GitHub's native fuzz job builds every target against ASan + UBSan.
ClusterFuzzLite builds the same list with ASan only, matching its bad-build
contract. Java Jazzer exercises the FFM and lifecycle layer separately.

| Target | Major surface |
| --- | --- |
| `jpdfium_fuzz` | open/save (full + incremental), render, text, redaction entry points, flatten, repair, compression, N-up |
| `jpdfium_lifecycle_fuzz` | page/document generations, stale handles, progressive rendering, invalidation, close ordering |
| `jpdfium_document_ops_fuzz` | qpdf split/extract, merge, hard crop/content removal, bulk page rotation, full-document raster flatten, sanitize, encryption/decryption, PDF/X preparation |
| `jpdfium_redact_fuzz` | region/word/pattern/glyph redaction, mark/commit Object Fission, REDACT annotations, XMP and `/Info` redaction |
| `jpdfium_codec_fuzz` | raw image and JPEG2000 decoders |
| `jpdfium_font_fuzz` | FreeType/HarfBuzz font programs and tables |
| `jpdfium_stream_fuzz` | Brotli and ICC stream parsers |
| `jpdfium_filter_fuzz` | A85, ASCIIHex, RunLength, LZW, JBIG2, Flate and related PDF filters |

Java Jazzer adds the FFM/lifecycle layer: `PdfFuzzTarget`, `PdfTextFuzzTarget`,
`PdfRenderFuzzTarget`, `PdfEditFuzzTarget`, `PdfStructureFuzzTarget`, and the
image targets. The libvips target covers the optional native image backend.

## Adding a feature

A new feature that accepts untrusted bytes, parses a format, or mutates a
document must add or extend a target above and wire it into:

- `native/CMakeLists.txt`
- `.github/workflows/fuzz.yml`
- `.clusterfuzzlite/build.sh`

Use bounded input sizes, deterministic framing when bytes carry operations,
free every native output, and provide a seed corpus for document-format inputs.
