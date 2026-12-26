package stirling.software.jpdfium.vips;

import app.photofox.vipsffm.VBlob;
import app.photofox.vipsffm.VImage;
import app.photofox.vipsffm.Vips;
import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.model.ImageToPdfOptions;
import stirling.software.jpdfium.model.PageSize;
import stirling.software.jpdfium.panama.JpdfiumLib;
import stirling.software.jpdfium.internal.PixelFormat;
import stirling.software.jpdfium.internal.RenderedPageView;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.Semaphore;

/**
 * Optional, vips-backed imaging facade for {@code jpdfium}.
 *
 * <p>This is the vips replacement for the core module's {@code ImageIO} image
 * codec path. A page is rendered straight into a native {@link RenderedPageView}
 * (a {@code MemorySegment} owned by PDFium) and handed to vips via
 * {@link VImage#newFromMemory} - that single native-to-vips copy is the only
 * allocation in the render -> encode path. Encoding supports every format libvips
 * ships a saver for (PNG, JPEG, WEBP, HEIC, HEIF, AVIF, JXL, TIFF, JPEG2000), and decoding
 * flows {@code image bytes -> VipsDecoder -> the bridge's raw-RGBA (format=3)
 * embed}. No {@code BufferedImage}, no {@code ImageIO}, no AWT raster.
 *
 * <p>Requires the optional {@code jpdfium-vips} module plus a libvips native
 * (bundled via the {@code jpdfium-natives-vips-*} jars, resolved by
 * {@link VipsNatives}, or a system libvips as fallback).
 */
public final class VipsImageConverter {

    private VipsImageConverter() {}

    /**
     * Bound for image jobs, unlimited by default. Negative is rejected.
     *
     * <p>{@link #IMAGE_BOUND} carries the configured bound separately from live
     * semaphore availability: while encodes are in flight
     * {@code availablePermits()} reports fewer free slots than were configured,
     * and {@link #setMaxConcurrency} must still hand back the number the caller
     * set so the documented save-and-restore pattern works.
     */
    private static volatile Semaphore IMAGE_PERMITS = createPermits();
    private static volatile int IMAGE_BOUND = configuredBound();

    private static int configuredBound() {
        int configured = Integer.getInteger("jpdfium.image.maxConcurrency", 0);
        if (configured < 0) {
            throw new IllegalStateException(
                    "invalid jpdfium.image.maxConcurrency=" + configured + " (use 0 for unlimited)");
        }
        return configured;
    }

    private static Semaphore createPermits() {
        int configured = configuredBound();
        return configured == 0 ? null : new Semaphore(Math.max(1, configured));
    }

    /**
     * Set the image-job bound (0 = explicit unlimited). Negative is rejected.
     *
     * @return the previously configured bound, not the currently free slot count
     */
    public static synchronized int setMaxConcurrency(int maxJobs) {
        if (maxJobs < 0) throw new IllegalArgumentException("maxConcurrency must be >= 0");
        int prev = IMAGE_BOUND;
        IMAGE_BOUND = maxJobs;
        IMAGE_PERMITS = maxJobs == 0 ? null : new Semaphore(Math.max(1, maxJobs));
        return prev;
    }

    /** Current configured bound (0 = unlimited). */
    public static int maxConcurrency() {
        return IMAGE_BOUND;
    }

    /**
     * Render one page to encoded bytes.
     *
     * @return raw bytes of page {@code pageIndex} rendered at {@code dpi} and encoded to {@code format}
     */
    public static byte[] pageToBytes(PdfDocument doc, int pageIndex, int dpi, VipsFormat format) {
        return pageToBytes(doc, pageIndex, dpi, format, 75);
    }

    /**
     * Render one page to encoded bytes with an explicit quality.
     *
     * @return encoded page bytes; {@code quality} is the codec quality (1-100)
     */
    public static byte[] pageToBytes(PdfDocument doc, int pageIndex, int dpi,
                                     VipsFormat format, int quality) {
        try (PdfPage page = doc.page(pageIndex)) {
            return pageToBytes(page, dpi, format, quality);
        }
    }

    /**
     * Render an open page to encoded bytes.
     *
     * @return raw bytes of the page rendered at {@code dpi} and encoded to {@code format}
     */
    public static byte[] pageToBytes(PdfPage page, int dpi, VipsFormat format) {
        return pageToBytes(page, dpi, format, 75);
    }

    /**
     * Render an open page to encoded bytes with an explicit quality.
     *
     * @return raw bytes of the page rendered at {@code dpi} and encoded with custom quality
     */
    public static byte[] pageToBytes(PdfPage page, int dpi, VipsFormat format, int quality) {
        // Hold on to the semaphore that granted the slot: the bound can be
        // swapped while this encode runs, and releasing to the new semaphore
        // would inflate its limit while waiters stayed parked on the old one.
        Semaphore held;
        try {
            held = IMAGE_PERMITS;
            if (held != null) held.acquire();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new JPDFiumException("image encode interrupted while waiting for a job slot", e);
        }
        try (RenderedPageView view = JpdfiumLib.renderPageView(page.nativeHandle(), dpi)) {
            VipsEncodeOptions encodeOptions = VipsEncodeOptions.builder(format).quality(quality).build();
            return VipsEncoder.encodeToBytes(view, encodeOptions);
        } finally {
            if (held != null) held.release();
        }
    }

    /** Render a page directly to an image file via libvips. */
    public static void pageToFile(PdfPage page, int dpi, Path outputPath, VipsFormat format) throws IOException {
        byte[] bytes = pageToBytes(page, dpi, format);
        Files.write(outputPath, bytes);
    }

    /** Render a document page directly to an image file via libvips. */
    public static void pageToFile(PdfDocument doc, int pageIndex, int dpi, Path outputPath, VipsFormat format) throws IOException {
        try (PdfPage page = doc.page(pageIndex)) {
            pageToFile(page, dpi, outputPath, format);
        }
    }

    /**
     * Rasterize an SVG with the core resvg renderer and encode it with libvips.
     *
     * <p>This is the SVG path for the vips stack: the source build ships no
     * librsvg (its cairo/gdk-pixbuf chain hard-links X11), so SVG is rasterized
     * by the Rust resvg renderer in the core natives and handed to vips as raw
     * RGBA.
     *
     * @param svg     SVG document bytes
     * @param width   target box width in pixels, or 0 for the natural size
     * @param height  target box height in pixels, or 0 for the natural size
     * @param format  output format (any libvips saver)
     * @param quality codec quality (1-100)
     * @return encoded image bytes
     */
    public static byte[] svgToBytes(byte[] svg, int width, int height, VipsFormat format, int quality) {
        // The resvg raster stays in native memory and is handed to vips as a
        // MemorySegment: no Java-heap RGBA copy, no intermediate BufferedImage.
        try (JpdfiumLib.SvgRaster raster = JpdfiumLib.svgToNative(svg, width, height);
             RenderedPageView view = new RenderedPageView(
                     raster.width(), raster.height(), raster.width() * 4, 4,
                     PixelFormat.RGBA_STRAIGHT, raster.pixels(), null)) {
            VipsEncodeOptions encodeOptions =
                    VipsEncodeOptions.builder(format).quality(quality).build();
            return VipsEncoder.encodeToBytes(view, encodeOptions);
        }
    }

    /**
     * Rasterize an SVG and encode it at fixed quality 75. This is the
     * JPDFium default for this overload, not the codec default: the pinned
     * libvips HEIF saver defaults to a lower quality, so callers must not
     * expect codec-default output from this method.
     *
     * @return SVG rasterized and encoded at quality 75
     */
    public static byte[] svgToBytes(byte[] svg, int width, int height, VipsFormat format) {
        return svgToBytes(svg, width, height, format, 75);
    }

    /**
     * Encode every page of a document.
     *
     * @return one encoded byte buffer per page, in page order
     */
    public static List<byte[]> pdfToBytes(PdfDocument doc, int dpi, VipsFormat format) {
        int pageCount = doc.pageCount();
        List<byte[]> outputBytesList = new ArrayList<>(pageCount);
        for (int i = 0; i < pageCount; i++) {
            outputBytesList.add(pageToBytes(doc, i, dpi, format));
        }
        return outputBytesList;
    }

    /**
     * Render every page to an image file under {@code dir}, named
     * {@code <stem>-p<N>.<ext>}.
     *
     * @return the list of written paths, in page order
     */
    public static List<Path> pdfToImages(PdfDocument doc, int dpi, VipsFormat format, Path dir)
            throws IOException {
        Files.createDirectories(dir);
        List<Path> writtenFilePaths = new ArrayList<>();
        int pageCount = doc.pageCount();
        for (int i = 0; i < pageCount; i++) {
            VipsEncodeOptions encodeOptions = VipsEncodeOptions.builder(format).build();
            try (PdfPage page = doc.page(i);
                 RenderedPageView view = JpdfiumLib.renderPageView(page.nativeHandle(), dpi)) {
                Path file = dir.resolve(filename(i, format));
                VipsEncoder.encodeToFile(view, file, encodeOptions);
                writtenFilePaths.add(file);
            }
        }
        return writtenFilePaths;
    }

    /**
     * Thumbnail the page to roughly {@code maxDimPx} on its long edge, encoded
     * to {@code format}. Renders directly at the scaled dpi so no extra vips
     * resize allocation is needed.
     */
    public static byte[] thumbnail(PdfDocument doc, int pageIndex, int maxDimPx, VipsFormat format) {
        try (PdfPage page = doc.page(pageIndex)) {
            PageSize size = page.size();
            int longer = (int) Math.max(size.width(), size.height());
            int dpi = (int) Math.max(72.0, (double) Math.round(72.0 * maxDimPx / longer));
            try (RenderedPageView view = JpdfiumLib.renderPageView(page.nativeHandle(), dpi)) {
                return VipsEncoder.encodeToBytes(view, VipsEncodeOptions.defaults(format));
            }
        }
    }

    /**
     * Thumbnail an image file using libvips shrink-on-load (vips_thumbnail).
     */
    public static byte[] thumbnailImage(Path imagePath, int maxDimPx, VipsFormat format, int quality) {
        VipsAvailability.require(format);
        byte[][] result = new byte[1][];
        Vips.run(arena -> {
            VImage thumb = VImage.thumbnail(arena, imagePath.toAbsolutePath().toString(), maxDimPx);
            result[0] = VipsEncoder.encodeToBlob(thumb, VipsEncodeOptions.builder(format).quality(quality).build()).getBytes();
        });
        return result[0];
    }

    /**
     * Thumbnail image bytes using libvips shrink-on-load (vips_thumbnail).
     */
    public static byte[] thumbnailImage(byte[] imageBytes, int maxDimPx, VipsFormat format, int quality) {
        VipsAvailability.require(format);
        byte[][] result = new byte[1][];
        Vips.run(arena -> {
            VBlob blob = VBlob.newFromBytes(arena, imageBytes);
            VImage thumb = VImage.thumbnailBuffer(arena, blob, maxDimPx);
            result[0] = VipsEncoder.encodeToBlob(thumb, VipsEncodeOptions.builder(format).quality(quality).build()).getBytes();
        });
        return result[0];
    }

    /**
     * Decode image files (PNG/JPEG/HEIC/HEIF/AVIF/JXL/WEBP/TIFF/JPEG2000) into PDF pages.
     * The decode is vips-backed ({@link VipsDecoder}); the embed uses the
     * bridge's zero-allocation raw-RGBA path ({@code format=3}).
     */
    public static PdfDocument imagesToPdf(List<Path> images, ImageToPdfOptions options)
            throws IOException {
        return VipsImageToPdf.fromImages(images, options);
    }

    private static String filename(int index, VipsFormat format) {
        String stem = "page";
        String ext = switch (format) {
            case PNG -> "png";
            case JPEG -> "jpg";
            case WEBP -> "webp";
            case HEIC, HEIF -> "heic";
            case AVIF -> "avif";
            case JXL -> "jxl";
            case TIFF -> "tiff";
            case JPEG2000 -> "jp2";
        };
        return stem + "-p" + index + "." + ext;
    }
}
