/**
 * Font inspection and repair.
 *
 * <p>{@link FontInfo} reports the fonts a document uses and whether each one is
 * embedded. {@link FontNormalizer} repairs fonts whose missing
 * {@code /ToUnicode} or {@code /W} data causes garbled text extraction and
 * failed redaction.
 *
 * @see FontNormalizer
 */
package stirling.software.jpdfium.fonts;
