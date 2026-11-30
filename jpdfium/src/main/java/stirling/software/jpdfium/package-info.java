/**
 * Core API: open, render, edit, split, merge, and save PDF documents.
 *
 * <p>{@link PdfDocument} is the starting point. It opens a PDF from a file or
 * byte array and hands out its pages. Around it: {@link PdfRenderer}
 * rasterises pages, {@link PdfPipeline} runs page-level work in streaming or
 * parallel mode, {@link PdfMerge} and {@link PdfSplit} combine and divide
 * documents, and {@link SvgConverter} turns SVG into PDF.
 *
 * <p>A single JVM serialises PDFium on a global lock. When genuine parallelism
 * is needed, {@link PdfProcessPool} runs work in warm worker processes instead.
 *
 * @see PdfDocument
 * @see PdfRenderer
 */
package stirling.software.jpdfium;
