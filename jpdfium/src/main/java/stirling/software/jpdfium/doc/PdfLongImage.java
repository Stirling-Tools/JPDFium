package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.panama.PageEditBindings;
import stirling.software.jpdfium.panama.RenderBindings;

import java.awt.Color;
import java.awt.Graphics2D;
import java.awt.image.BufferedImage;
import java.awt.image.DataBufferInt;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.nio.ByteOrder;
import stirling.software.jpdfium.exception.JPDFiumException;

/**
 * Render all pages of a PDF as one continuous vertical image.
 *
 * <p>Stitches page renders top-to-bottom into a single tall PNG/JPEG.
 * Optionally adds a separator line between pages.
 *
 * <pre>{@code
 * try (PdfDocument doc = PdfDocument.open(Path.of("input.pdf"))) {
 *     BufferedImage img = PdfLongImage.render(doc, 150, true);
 *     ImageIO.write(img, "PNG", Path.of("long-image.png").toFile());
 * }
 * }</pre>
 */
public final class PdfLongImage {

    private PdfLongImage() {}

    /**
     * Render entire document as one tall continuous image.
     *
     * @param doc       open PDF document
     * @param dpi       render resolution
     * @param separator if true, draw a 1px gray line between pages
     * @return stitched BufferedImage
     */
    public static BufferedImage render(PdfDocument doc, int dpi, boolean separator) {
        int pageCount = doc.pageCount();
        if (pageCount == 0) throw new IllegalArgumentException("Document has no pages");

        // Calculate total height and max width
        int maxWidth = 0;
        int[] pageWidths = new int[pageCount];
        int[] pageHeights = new int[pageCount];

        for (int i = 0; i < pageCount; i++) {
            try (PdfPage page = doc.page(i)) {
                pageWidths[i] = (int) (page.size().width() * dpi / 72.0f);
                pageHeights[i] = (int) (page.size().height() * dpi / 72.0f);
                maxWidth = Math.max(maxWidth, pageWidths[i]);
            }
        }

        int separatorHeight = separator ? 1 : 0;
        long totalHeight = 0;
        for (int i = 0; i < pageCount; i++) {
            totalHeight += pageHeights[i];
            if (i < pageCount - 1) totalHeight += separatorHeight;
        }

        // Cap at reasonable size; accumulate in long so per-page heights cannot
        // overflow back into a negative value and bypass the cap.
        if (totalHeight > Integer.MAX_VALUE || (long) maxWidth * totalHeight > 200_000_000L) {
            throw new JPDFiumException("Combined image too large (" + maxWidth + "x" + totalHeight +
                    "). Reduce DPI or page count.");
        }
        int imageHeight = (int) totalHeight;

        BufferedImage result = new BufferedImage(maxWidth, imageHeight, BufferedImage.TYPE_INT_RGB);

        // Fill background white
        Graphics2D g = result.createGraphics();
        try {
            g.setColor(Color.WHITE);
            g.fillRect(0, 0, maxWidth, imageHeight);
            int[] dst = ((DataBufferInt) result.getRaster().getDataBuffer()).getData();

            int yOffset = 0;
            for (int i = 0; i < pageCount; i++) {
                try (PdfPage page = doc.page(i)) {
                    int w = pageWidths[i];
                    int h = pageHeights[i];

                    // Render page to native bitmap
                    MemorySegment rawPage = page.rawHandle();
                    MemorySegment bitmap;
                    try {
                        bitmap = (MemorySegment) RenderBindings.FPDFBitmap_Create.invokeExact(w, h, 0);
                    } catch (Throwable t) { throw new JPDFiumException("FPDFBitmap_Create failed", t); }
                    if (bitmap.equals(MemorySegment.NULL)) {
                        throw new JPDFiumException("FPDFBitmap_Create returned NULL for " + w + "x" + h);
                    }

                    try {
                        try { RenderBindings.FPDFBitmap_FillRect.invokeExact(bitmap, 0, 0, w, h, 0xFFFFFFFFL); }
                        catch (Throwable t) { throw new JPDFiumException(t); }

                        int flags = RenderBindings.FPDF_ANNOT | RenderBindings.FPDF_PRINTING;
                        try { RenderBindings.FPDF_RenderPageBitmap.invokeExact(bitmap, rawPage, 0, 0, w, h, 0, flags); }
                        catch (Throwable t) { throw new JPDFiumException(t); }

                        MemorySegment buf;
                        int stride;
                        try {
                            buf = (MemorySegment) PageEditBindings.FPDFBitmap_GetBuffer.invokeExact(bitmap);
                            stride = (int) PageEditBindings.FPDFBitmap_GetStride.invokeExact(bitmap);
                        } catch (Throwable t) { throw new JPDFiumException(t); }

                        if (!isValidBitmapStride(w, stride)) {
                            throw new JPDFiumException(
                                    "Invalid bitmap stride " + stride + " for " + w + "x" + h);
                        }
                        MemorySegment pixels = buf.reinterpret((long) stride * h);

                        // Center horizontally if narrower than max
                        int xOffset = (maxWidth - w) / 2;

                        // Copy pixels: BGRx -> RGB (little-endian int has R at bits 16..23)
                        var pixelLayout = ValueLayout.JAVA_INT_UNALIGNED.withOrder(ByteOrder.LITTLE_ENDIAN);
                        for (int y = 0; y < h; y++) {
                            long rowOfs = (long) y * stride;
                            int outRow = (yOffset + y) * maxWidth + xOffset;
                            for (int x = 0; x < w; x++) {
                                int px = pixels.get(pixelLayout, rowOfs + (long) x * 4);
                                dst[outRow + x] = px & 0x00FFFFFF;
                            }
                        }
                    } finally {
                        try { PageEditBindings.FPDFBitmap_Destroy.invokeExact(bitmap); }
                        catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
                    }
                }

                yOffset += pageHeights[i];
                if (separator && i < pageCount - 1) {
                    g.setColor(Color.LIGHT_GRAY);
                    g.fillRect(0, yOffset, maxWidth, separatorHeight);
                    yOffset += separatorHeight;
                }
            }
        } finally {
            g.dispose();
        }
        return result;
    }

    static boolean isValidBitmapStride(int width, int stride) {
        return stride > 0 && stride >= (long) width * 4;
    }

    /** Render with default 150 DPI and page separators. */
    public static BufferedImage render(PdfDocument doc) {
        return render(doc, 150, true);
    }
}
