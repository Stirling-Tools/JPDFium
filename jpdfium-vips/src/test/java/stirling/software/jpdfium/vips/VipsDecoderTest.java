package stirling.software.jpdfium.vips;

import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;
import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.internal.ImageCodecs;
import stirling.software.jpdfium.internal.PixelFormat;
import stirling.software.jpdfium.internal.RenderedPageView;
import stirling.software.jpdfium.model.ImageToPdfOptions;
import stirling.software.jpdfium.model.PageSize;
import stirling.software.jpdfium.panama.NativeLoader;

import javax.imageio.IIOImage;
import javax.imageio.ImageIO;
import javax.imageio.ImageWriteParam;
import javax.imageio.ImageWriter;
import javax.imageio.stream.ImageOutputStream;
import java.awt.Color;
import java.awt.Graphics2D;
import java.awt.image.BufferedImage;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;
import java.util.NoSuchElementException;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

/**
 * Round-trip decode proof: synthesize an RGBA view, encode it via the existing
 * {@link VipsEncoder}, then decode it back with {@link VipsDecoder} and (when
 * the JPDFium bridge native is loadable) embed it as a PDF page via
 * {@link VipsImageToPdf}. Skips gracefully when libvips or a needed loader is
 * absent (mirrors {@link NativeProbeTest}).
 */
class VipsDecoderTest {

    @Test
    void decodePngRoundTrip() {
        assumeVips();
        assumeTrue(VipsAvailability.isFormatAvailable(VipsFormat.PNG), "pngsave unavailable");
        assumeTrue(VipsAvailability.isFormatDecodable(VipsFormat.PNG), "pngload unavailable");

        byte[] png = encodeTestView(VipsFormat.PNG);
        byte[] rgba = VipsDecoder.decodeToRgba(png);

        assertNotNull(rgba);
        assertTrue(rgba.length > 8, "decoded RGBA must carry header + pixels");
        int w = readLeInt32(rgba, 0);
        int h = readLeInt32(rgba, 4);
        assertTrue(w > 0 && h > 0, "decoded width/height must be positive: " + w + "x" + h);
        assertEquals(8 + (long) w * h * 4L, rgba.length,
                "RGBA payload size mismatch for " + w + "x" + h);
    }

    @Test
    void embedPngAsPdfPage() {
        assumeVips();
        assumeTrue(VipsAvailability.isFormatAvailable(VipsFormat.PNG), "pngsave unavailable");
        assumeTrue(VipsAvailability.isFormatDecodable(VipsFormat.PNG), "pngload unavailable");
        // VipsImageToPdf drives JpdfiumLib.imageToPdf(format=3), so the bridge
        // native must be loadable. Skip (don't fail) when it isn't present.
        try {
            NativeLoader.ensureLoaded();
        } catch (Throwable t) {
            assumeTrue(false, "JPDFium native not loadable: " + t.getMessage());
        }

        byte[] png = encodeTestView(VipsFormat.PNG);
        // The embed drives JpdfiumLib.imageToPdf(format=3). If the only bridge
        // native on the classpath is the stub (no jpdfium_image_to_pdf symbol)
        // or none at all, skip rather than fail - the vips decode itself is
        // already proven by decodePngRoundTrip.
        PdfDocument doc;
        try {
            doc = VipsImageToPdf.fromImageBytes(List.of(png),
                    ImageToPdfOptions.builder().pageSize(PageSize.A4).margin(36).build());
        } catch (ExceptionInInitializerError | UnsatisfiedLinkError
                 | NoSuchElementException e) {
            assumeTrue(false, "JPDFium bridge symbol/native not available: " + e.getMessage());
            return;
        }
        try (PdfDocument d = doc) {
            assertTrue(d.pageCount() >= 1, "embedded PDF must have >= 1 page");
        }
    }

    @Test
    void decodeFromPathAndAllFrames(@TempDir Path tempDir) throws IOException {
        assumeVips();
        assumeTrue(VipsAvailability.isFormatAvailable(VipsFormat.PNG), "pngsave unavailable");
        assumeTrue(VipsAvailability.isFormatDecodable(VipsFormat.PNG), "pngload unavailable");

        byte[] png = encodeTestView(VipsFormat.PNG);
        Path file = tempDir.resolve("test.png");
        Files.write(file, png);

        byte[] rgba = VipsDecoder.decodeToRgba(file);
        assertNotNull(rgba);
        int w = readLeInt32(rgba, 0);
        int h = readLeInt32(rgba, 4);
        assertEquals(64, w);
        assertEquals(64, h);

        List<byte[]> frames = VipsDecoder.decodeAllFrames(file);
        assertEquals(1, frames.size());
        assertEquals(rgba.length, frames.getFirst().length);
    }

    @Test
    void decodeAllFramesMultiPageTiffUsesExplicitPageZero(@TempDir Path tempDir) throws IOException {
        assumeVips();
        assumeTrue(VipsAvailability.isFormatDecodable(VipsFormat.TIFF), "tiffload unavailable");
        assumeTrue(ImageIO.getImageWritersByFormatName("tiff").hasNext(), "TIFF writer unavailable");

        byte[] tiff = multiPageTiff();
        List<byte[]> frames = VipsDecoder.decodeAllFrames(tiff);
        assertEquals(2, frames.size());
        assertFrameColour(frames.get(0), 255, 0, 0);
        assertFrameColour(frames.get(1), 0, 0, 255);

        Path file = tempDir.resolve("multi-page.tiff");
        Files.write(file, tiff);
        List<byte[]> pathFrames = VipsDecoder.decodeAllFrames(file);
        assertEquals(2, pathFrames.size());
        assertFrameColour(pathFrames.get(0), 255, 0, 0);
        assertFrameColour(pathFrames.get(1), 0, 0, 255);
    }

    @Test
    void thumbnailImageShrinkOnLoad(@TempDir Path tempDir) throws IOException {
        assumeVips();
        assumeTrue(VipsAvailability.isFormatAvailable(VipsFormat.PNG), "pngsave unavailable");
        assumeTrue(VipsAvailability.isFormatDecodable(VipsFormat.PNG), "pngload unavailable");

        byte[] png = encodeTestView(VipsFormat.PNG);
        Path file = tempDir.resolve("test-thumb.png");
        Files.write(file, png);

        byte[] thumbBytes = VipsImageConverter.thumbnailImage(file, 32, VipsFormat.PNG, 85);
        assertNotNull(thumbBytes);
        assertTrue(thumbBytes.length > 0);

        byte[] thumbFromBytes = VipsImageConverter.thumbnailImage(png, 32, VipsFormat.PNG, 85);
        assertNotNull(thumbFromBytes);
        assertTrue(thumbFromBytes.length > 0);
    }

    @Test
    void bombProtectionRejectsHugeDimensions() {
        byte[] fakeBombHeader = new byte[8];
        writeLeInt32(fakeBombHeader, 0, 50_000);
        writeLeInt32(fakeBombHeader, 4, 50_000);
        assertThrows(IllegalArgumentException.class, () ->
                ImageCodecs.imageFromFrame(fakeBombHeader));
    }

    private static void writeLeInt32(byte[] dst, int offset, int val) {
        dst[offset] = (byte) (val & 0xFF);
        dst[offset + 1] = (byte) ((val >> 8) & 0xFF);
        dst[offset + 2] = (byte) ((val >> 16) & 0xFF);
        dst[offset + 3] = (byte) ((val >> 24) & 0xFF);
    }

    private static void assumeVips() {
        VipsAvailability.State s = VipsAvailability.probe();
        assumeTrue(s.available(), "libvips unavailable: " + VipsAvailability.installMessage(s));
    }

    private static byte[] encodeTestView(VipsFormat format) {
        try (RenderedPageView view = createTestView()) {
            return VipsEncoder.encodeToBytes(view, VipsEncodeOptions.defaults(format));
        }
    }

    private static RenderedPageView createTestView() {
        int w = 64;
        int h = 64;
        byte[] rgba = new byte[w * h * 4];
        for (int i = 0; i < rgba.length; i += 4) {
            rgba[i] = (byte) 200;
            rgba[i + 1] = (byte) 100;
            rgba[i + 2] = (byte) 50;
            rgba[i + 3] = (byte) 255;
        }
        MemorySegment seg = MemorySegment.ofArray(rgba);
        MemorySegment owned = Arena.ofAuto().allocate(rgba.length);
        MemorySegment.copy(seg, 0L, owned, 0L, rgba.length);
        return new RenderedPageView(
                w, h, w * 4, 4,
                PixelFormat.RGBA_STRAIGHT,
                owned.reinterpret(rgba.length), () -> {});
    }

    private static byte[] multiPageTiff() throws IOException {
        BufferedImage red = solidImage(Color.RED);
        BufferedImage blue = solidImage(Color.BLUE);
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        ImageWriter writer = ImageIO.getImageWritersByFormatName("tiff").next();
        try (ImageOutputStream ios = ImageIO.createImageOutputStream(out)) {
            writer.setOutput(ios);
            ImageWriteParam param = writer.getDefaultWriteParam();
            writer.prepareWriteSequence(null);
            writer.writeToSequence(new IIOImage(red, null, null), param);
            writer.writeToSequence(new IIOImage(blue, null, null), param);
            writer.endWriteSequence();
        } finally {
            writer.dispose();
        }
        return out.toByteArray();
    }

    private static BufferedImage solidImage(Color color) {
        BufferedImage img = new BufferedImage(8, 8, BufferedImage.TYPE_INT_RGB);
        Graphics2D g = img.createGraphics();
        try {
            g.setColor(color);
            g.fillRect(0, 0, 8, 8);
        } finally {
            g.dispose();
        }
        return img;
    }

    private static void assertFrameColour(byte[] rgba, int r, int g, int b) {
        assertNotNull(rgba);
        assertTrue(rgba.length >= 12, "frame must carry header + pixel");
        int red = rgba[8] & 0xFF;
        int green = rgba[9] & 0xFF;
        int blue = rgba[10] & 0xFF;
        assertEquals(r, red, "red channel");
        assertEquals(g, green, "green channel");
        assertEquals(b, blue, "blue channel");
    }

    private static int readLeInt32(byte[] b, int off) {
        return (b[off] & 0xFF) | ((b[off + 1] & 0xFF) << 8)
                | ((b[off + 2] & 0xFF) << 16) | ((b[off + 3] & 0xFF) << 24);
    }
}
