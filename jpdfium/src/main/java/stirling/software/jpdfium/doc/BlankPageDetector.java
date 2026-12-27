package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.panama.PageEditBindings;
import stirling.software.jpdfium.panama.RenderBindings;
import stirling.software.jpdfium.panama.TextPageBindings;

import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;

/**
 * Detect blank pages in a PDF document.
 *
 * <p>A page is considered "blank" if it has no text and its rendered image
 * is essentially uniform (below a configurable pixel variance threshold).
 */
public final class BlankPageDetector {

    private BlankPageDetector() {}

    /**
     * Check if a page is blank using text content only (fast check).
     *
     * @param rawPage raw FPDF_PAGE segment
     * @return true if the page has no text characters
     */
    public static boolean isBlankText(MemorySegment rawPage) {
        MemorySegment textPage;
        try {
            textPage = (MemorySegment) TextPageBindings.FPDFText_LoadPage.invokeExact(rawPage);
        } catch (Throwable t) { return true; }
        if (textPage.equals(MemorySegment.NULL)) return true;

        try {
            int charCount;
            try {
                charCount = (int) TextPageBindings.FPDFText_CountChars.invokeExact(textPage);
            } catch (Throwable t) { return true; }
            return charCount <= 0;
        } finally {
            try { TextPageBindings.FPDFText_ClosePage.invokeExact(textPage); }
            catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
        }
    }

    /**
     * Check if a page is blank using both text and visual analysis.
     *
     * @param rawPage         raw FPDF_PAGE segment
     * @param pageWidth       page width in points
     * @param pageHeight      page height in points
     * @param varianceThreshold maximum pixel variance to consider blank (0.0-1.0, default 0.01)
     * @return true if the page appears blank
     */
    public static boolean isBlank(MemorySegment rawPage, float pageWidth, float pageHeight,
                                   double varianceThreshold) {
        // First: check text
        if (!isBlankText(rawPage)) return false;

        // Second: check page objects
        int objCount;
        try {
            objCount = (int) PageEditBindings.FPDFPage_CountObjects.invokeExact(rawPage);
        } catch (Throwable t) { return true; }
        if (objCount == 0) return true;

        // Third: render at low DPI and check pixel uniformity
        int dpi = 36; // Low DPI for fast check
        int w = Math.max(1, Math.round(pageWidth * dpi / 72f));
        int h = Math.max(1, Math.round(pageHeight * dpi / 72f));

        try {
            MemorySegment bitmap = (MemorySegment) RenderBindings.FPDFBitmap_Create.invokeExact(w, h, 1);
            if (bitmap.equals(MemorySegment.NULL)) return true;

            try {
                // Fill white background
                RenderBindings.FPDFBitmap_FillRect.invokeExact(bitmap, 0, 0, w, h, 0xFFFFFFFFL);
                // Render
                RenderBindings.FPDF_RenderPageBitmap.invokeExact(
                        bitmap, rawPage, 0, 0, w, h, 0,
                        RenderBindings.FPDF_ANNOT | RenderBindings.FPDF_REVERSE_BYTE_ORDER);

                // Analyze pixels
                MemorySegment buffer = (MemorySegment) PageEditBindings.FPDFBitmap_GetBuffer.invokeExact(bitmap);
                int stride = (int) PageEditBindings.FPDFBitmap_GetStride.invokeExact(bitmap);
                if (buffer.equals(MemorySegment.NULL) || stride <= 0
                        || stride < (long) w * 4L) return false;
                MemorySegment pixels = buffer.reinterpret((long) stride * h);
                return isUniform(pixels, stride, w, h, varianceThreshold);
            } finally {
                PageEditBindings.FPDFBitmap_Destroy.invokeExact(bitmap);
            }
        } catch (Throwable t) { return true; }
    }

    /**
     * Check with default variance threshold (1%).
     */
    public static boolean isBlank(MemorySegment rawPage, float pageWidth, float pageHeight) {
        return isBlank(rawPage, pageWidth, pageHeight, 0.01);
    }

    private static boolean isUniform(MemorySegment pixels, int stride, int width, int height,
                                     double threshold) {
        long count = (long) width * height;
        long sumR = 0;
        long sumG = 0;
        long sumB = 0;
        long sumSqR = 0;
        long sumSqG = 0;
        long sumSqB = 0;
        for (int y = 0; y < height; y++) {
            long row = (long) y * stride;
            for (int x = 0; x < width; x++) {
                long offset = row + (long) x * 4L;
                int r = pixels.get(ValueLayout.JAVA_BYTE, offset) & 0xFF;
                int g = pixels.get(ValueLayout.JAVA_BYTE, offset + 1) & 0xFF;
                int b = pixels.get(ValueLayout.JAVA_BYTE, offset + 2) & 0xFF;
                sumR += r;
                sumG += g;
                sumB += b;
                sumSqR += (long) r * r;
                sumSqG += (long) g * g;
                sumSqB += (long) b * b;
            }
        }
        if (count <= 0) return true;

        double meanR = (double) sumR / count;
        double meanG = (double) sumG / count;
        double meanB = (double) sumB / count;
        double varR = Math.max(0.0, (double) sumSqR / count - meanR * meanR);
        double varG = Math.max(0.0, (double) sumSqG / count - meanG * meanG);
        double varB = Math.max(0.0, (double) sumSqB / count - meanB * meanB);

        // Normalize to 0-1 range (variance of 255^2 = max)
        double normalizedVariance = (varR + varG + varB) / (3.0 * 255.0 * 255.0);
        return normalizedVariance < threshold;
    }
}
