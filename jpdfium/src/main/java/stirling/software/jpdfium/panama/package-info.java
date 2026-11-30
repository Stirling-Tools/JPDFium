/**
 * Low-level PDFium bindings for callers who need more than the core API.
 *
 * <p>{@link JpdfiumLib} wraps the jextract-generated bindings and handles arena
 * lifecycle, string conversion, and result-code translation. Focused
 * companions such as {@link DocBindings}, {@link PageEditBindings}, and
 * {@link Pcre2Lib} expose individual function groups. {@link NativeLoader}
 * finds and loads the native library.
 *
 * <p>Most applications should use {@link PdfDocument} instead.
 */
package stirling.software.jpdfium.panama;

import stirling.software.jpdfium.PdfDocument;
