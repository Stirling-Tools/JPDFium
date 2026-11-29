/**
 * Document operations beyond the core API.
 *
 * <p>Everything that acts on a document as a whole, or on one of its parts:
 * metadata, bookmarks, named destinations, attachments, and annotations;
 * forms and JavaScript; page geometry, reordering, and box manipulation;
 * compression, linearisation, and repair; encryption, signatures, and
 * sanitisation; image extraction and replacement; structure trees; and
 * conversion between PDF versions.
 *
 * <p>These classes back the convenience methods on {@link PdfDocument} and can
 * also be used directly.
 *
 * @see PdfMetadata
 * @see PdfAnnotations
 * @see PdfCompressor
 */
package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.PdfDocument;
