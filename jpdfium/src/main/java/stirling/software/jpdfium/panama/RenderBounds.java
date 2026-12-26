package stirling.software.jpdfium.panama;

import stirling.software.jpdfium.exception.JPDFiumException;

/** Overflow-safe render-dimension checks shared by {@link JpdfiumLib} and unit tests. */
final class RenderBounds {

    private RenderBounds() {}

    static void check(float pw, float ph, int dpi, long maxPixels) {
        if (maxPixels <= 0) return;
        double scale = dpi / 72.0;
        long w = Math.max(1L, (long) Math.floor(pw * scale));
        long h = Math.max(1L, (long) Math.floor(ph * scale));
        if (w > maxPixels / h) {
            throw new JPDFiumException(String.format(
                    "refusing to render %dx%d pixels (page %.1fx%.1f pt at %d dpi) - "
                            + "exceeds jpdfium.maxRenderPixels=%d. Reduce the DPI or raise "
                            + "-Djpdfium.maxRenderPixels (0 disables the bound)",
                    w, h, pw, ph, dpi, maxPixels));
        }
    }
}
