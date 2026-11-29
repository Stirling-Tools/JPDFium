/**
 * Text extraction and search.
 *
 * <p>{@link PdfTextExtractor} returns a page as {@link PageText}: lines, words,
 * and characters, each with its position and typography.
 * {@link PdfTextSearcher} finds text across a document,
 * {@link PdfBoundedText} reads a rectangle, and {@link PdfTableExtractor}
 * recovers tables from text positions.
 *
 * <pre>{@code
 * try (PdfDocument doc = PdfDocument.open(Path.of("document.pdf"))) {
 *     PageText text = PdfTextExtractor.extractPage(doc, 0);
 *     System.out.println(text.plainText());
 * }
 * }</pre>
 *
 * @see PdfTextExtractor
 * @see PageText
 */
package stirling.software.jpdfium.text;
