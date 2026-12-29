package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.panama.PageEditBindings;
import stirling.software.jpdfium.panama.ThumbnailBindings;

import java.awt.image.BufferedImage;
import java.awt.image.DataBufferInt;
import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.lang.invoke.MethodHandle;
import java.nio.ByteOrder;
import java.util.Optional;
import stirling.software.jpdfium.exception.JPDFiumException;

/**
 * Extract embedded page thumbnails from a PDF.
 *
 * <p>Many PDFs include pre-rendered thumbnail images for each page.
 * This class provides access to both decoded (bitmap) and raw
 * (compressed) thumbnail data.
 *
 * <pre>{@code
 * try (var doc = PdfDocument.open(path);
 *      var page = doc.openPage(0)) {
 *     MemorySegment rawPage = JpdfiumLib.pageRawHandle(page.nativeHandle());
 *     Optional<byte[]> thumbnail = PdfThumbnails.getDecoded(rawPage);
 *     thumbnail.ifPresent(data ->
 *         System.out.printf("Thumbnail: %d bytes%n", data.length));
 * }
 * }</pre>
 */
public final class PdfThumbnails {

    private PdfThumbnails() {}

    /**
     * Get the decoded (uncompressed) thumbnail data for a page.
     *
     * @param page raw FPDF_PAGE segment
     * @return the decoded image data, or empty if no thumbnail exists
     */
    public static Optional<byte[]> getDecoded(MemorySegment page) {
        return getThumbnailData(page, ThumbnailBindings.FPDFPage_GetDecodedThumbnailData);
    }

    /**
     * Get the raw (compressed) thumbnail data for a page.
     *
     * @param page raw FPDF_PAGE segment
     * @return the raw image data, or empty if no thumbnail exists
     */
    public static Optional<byte[]> getRaw(MemorySegment page) {
        return getThumbnailData(page, ThumbnailBindings.FPDFPage_GetRawThumbnailData);
    }

    /**
     * Get the thumbnail for a page as a {@link BufferedImage}.
     *
     * <p>Uses {@code FPDFPage_GetThumbnailAsBitmap} to obtain the bitmap with known
     * dimensions, then converts from PDFium's BGRA memory layout to a Java
     * {@code BufferedImage} (TYPE_INT_ARGB).
     *
     */
    // FPDFBitmap format constants
    private static final int FMT_GRAY = 1;
    private static final int FMT_BGR  = 2;
    private static final int FMT_BGRA = 4;

    public static Optional<BufferedImage> getAsImage(MemorySegment page) {
        MemorySegment bitmap;
        try {
            bitmap = (MemorySegment) ThumbnailBindings.FPDFPage_GetThumbnailAsBitmap.invokeExact(page);
        } catch (Throwable t) { throw new JPDFiumException("FPDFPage_GetThumbnailAsBitmap failed", t); }

        if (bitmap.equals(MemorySegment.NULL)) return Optional.empty();

        try {
            int w;
            int h;
            int stride;
            int fmt;
            MemorySegment buf;
            try {
                w      = (int)           PageEditBindings.FPDFBitmap_GetWidth.invokeExact(bitmap);
                h      = (int)           PageEditBindings.FPDFBitmap_GetHeight.invokeExact(bitmap);
                stride = (int)           PageEditBindings.FPDFBitmap_GetStride.invokeExact(bitmap);
                fmt    = (int)           PageEditBindings.FPDFBitmap_GetFormat.invokeExact(bitmap);
                buf    = (MemorySegment) PageEditBindings.FPDFBitmap_GetBuffer.invokeExact(bitmap);
            } catch (Throwable t) { throw new JPDFiumException("FPDFBitmap_Get* failed", t); }

            if (w <= 0 || h <= 0 || buf.equals(MemorySegment.NULL)) return Optional.empty();

            int bpp = switch (fmt) {
                case FMT_GRAY -> 1;
                case FMT_BGR  -> 3;
                default       -> 4; // BGRx or BGRA
            };
            if (!isValidStride(w, stride, bpp)) return Optional.empty();

            MemorySegment pixels = buf.reinterpret((long) stride * h);
            long limit = pixels.byteSize();
            var pixelLayout = ValueLayout.JAVA_INT_UNALIGNED.withOrder(ByteOrder.LITTLE_ENDIAN);

            BufferedImage img = new BufferedImage(w, h, BufferedImage.TYPE_INT_ARGB);
            int[] dst = ((DataBufferInt) img.getRaster().getDataBuffer()).getData();
            for (int y = 0; y < h; y++) {
                for (int x = 0; x < w; x++) {
                    long off = pixelOffset(x, y, stride, bpp);
                    if (off < 0 || off + bpp - 1 >= limit) continue;
                    int argb;
                    if (fmt == FMT_GRAY) {
                        int gray = pixels.get(ValueLayout.JAVA_BYTE, off) & 0xFF;
                        argb = 0xFF000000 | (gray << 16) | (gray << 8) | gray;
                    } else if (fmt == FMT_BGR) {
                        int b = pixels.get(ValueLayout.JAVA_BYTE, off) & 0xFF;
                        int g = pixels.get(ValueLayout.JAVA_BYTE, off + 1) & 0xFF;
                        int r = pixels.get(ValueLayout.JAVA_BYTE, off + 2) & 0xFF;
                        argb = 0xFF000000 | (r << 16) | (g << 8) | b;
                    } else {
                        // BGRA bytes are A,R,G,B in little-endian int order (already ARGB);
                        // BGRx ignores the padding byte and is always opaque.
                        int px = pixels.get(pixelLayout, off);
                        argb = fmt == FMT_BGRA ? px : (px & 0x00FFFFFF) | 0xFF000000;
                    }
                    dst[y * w + x] = argb;
                }
            }
            return Optional.of(img);
        } finally {
            try { PageEditBindings.FPDFBitmap_Destroy.invokeExact(bitmap); }
            catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
        }
    }

    static boolean isValidStride(int width, int stride, int bpp) {
        return stride > 0 && stride >= (long) width * bpp;
    }

    static long pixelOffset(int x, int y, int stride, int bpp) {
        return (long) y * stride + (long) x * bpp;
    }

    private static Optional<byte[]> getThumbnailData(MemorySegment page,
                                                      MethodHandle getter) {
        try (Arena arena = Arena.ofConfined()) {
            long needed;
            try {
                needed = (long) getter.invokeExact(page, MemorySegment.NULL, 0L);
            } catch (Throwable t) { throw new JPDFiumException(t); }
            if (needed <= 0) return Optional.empty();

            MemorySegment buf = arena.allocate(needed);
            try {
                long _ = (long) getter.invokeExact(page, buf, needed);
            } catch (Throwable t) { throw new JPDFiumException(t); }
            return Optional.of(buf.asSlice(0, needed).toArray(ValueLayout.JAVA_BYTE));
        }
    }
}
