package stirling.software.jpdfium.doc;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.awt.image.BufferedImage;
import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.lang.reflect.Method;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.List;
import java.util.Set;
import java.util.stream.Collectors;
import java.util.stream.Stream;

import javax.imageio.ImageIO;

import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

import stirling.software.jpdfium.internal.ImageCodecs;
import stirling.software.jpdfium.internal.PixelFormat;
import stirling.software.jpdfium.internal.RenderedPageView;
import stirling.software.jpdfium.model.ImageFormat;
import stirling.software.jpdfium.spi.ImageCodec;

class ImageBulkLoopsTest {

    @Test
    void extractedImageBgraPackingMatchesReference() {
        int width = 3;
        int height = 2;
        byte[] decoded = new byte[width * height * 4];
        for (int i = 0; i < width * height; i++) {
            decoded[i * 4] = (byte) (0x10 + i * 7);
            decoded[i * 4 + 1] = (byte) (0x40 + i * 5);
            decoded[i * 4 + 2] = (byte) (0x80 + i * 3);
            decoded[i * 4 + 3] = (byte) (i == 0 ? 0 : (i == 1 ? 0xFF : 0x80 + i));
        }
        ExtractedImage image = new ExtractedImage(
                0, 0, 0, width, height, 32, null, "FlateDecode", null, null, decoded);

        BufferedImage actual = image.toBufferedImage();
        BufferedImage expected = new BufferedImage(width, height, BufferedImage.TYPE_INT_ARGB);
        for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++) {
                int off = (y * width + x) * 4;
                int b = decoded[off] & 0xFF;
                int g = decoded[off + 1] & 0xFF;
                int r = decoded[off + 2] & 0xFF;
                int a = decoded[off + 3] & 0xFF;
                expected.setRGB(x, y, (a << 24) | (r << 16) | (g << 8) | b);
            }
        }

        for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++) {
                assertEquals(expected.getRGB(x, y), actual.getRGB(x, y),
                        "pixel mismatch at " + x + "," + y);
            }
        }
    }

    @Test
    void extractedImageSkipsIncompleteTrailingRow() {
        int width = 1;
        int height = 2;
        byte[] decoded = {(byte) 0x33, (byte) 0x66, (byte) 0x99, (byte) 0xCC, (byte) 0xAA};
        ExtractedImage image = new ExtractedImage(
                0, 0, 0, width, height, 32, null, "FlateDecode", null, null, decoded);

        BufferedImage actual = image.toBufferedImage();
        assertEquals(0xCC996633, actual.getRGB(0, 0));
        assertEquals(0, actual.getRGB(0, 1));
    }

    @Test
    void encodeViewFallbackHandlesTightAndPaddedViews() throws IOException {
        int width = 3;
        int height = 2;
        byte[] pixels = new byte[width * height * 4];
        for (int i = 0; i < width * height; i++) {
            pixels[i * 4] = (byte) (0x20 + i * 9);
            pixels[i * 4 + 1] = (byte) (0x50 + i * 5);
            pixels[i * 4 + 2] = (byte) (0x90 + i * 3);
            pixels[i * 4 + 3] = (byte) (i == 0 ? 0x40 : 0xFF);
        }

        try (RenderedPageView tight = view(width, height, width * 4, pixels)) {
            assertDecoded(tight, pixels, width, height);
        }

        int stride = width * 4 + 4;
        byte[] padded = new byte[stride * height];
        Arrays.fill(padded, (byte) 0x7F);
        for (int y = 0; y < height; y++) {
            System.arraycopy(pixels, y * width * 4, padded, y * stride, width * 4);
        }
        try (RenderedPageView view = view(width, height, stride, padded)) {
            assertDecoded(view, pixels, width, height);
        }
    }

    @Test
    void encodeViewToFileFallbackWritesDecodedPixels(@TempDir Path dir) throws IOException {
        int width = 2;
        int height = 1;
        byte[] pixels = {
            (byte) 0x11, (byte) 0x22, (byte) 0x33, (byte) 0xFF,
            (byte) 0x44, (byte) 0x55, (byte) 0x66, (byte) 0x80
        };
        Path output = dir.resolve("view.png");
        try (RenderedPageView view = view(width, height, width * 4, pixels)) {
            ImageCodecs.encodeViewToFile(view, output, ImageFormat.PNG, 100);
        }
        BufferedImage decoded = ImageIO.read(output.toFile());
        assertNotNull(decoded);
        assertPixels(decoded, pixels, width, height);
    }

    @Test
    void encodeViewRetriesCodecWithCompactFrameWhenPaddedViewRejected(@TempDir Path dir)
            throws IOException, ReflectiveOperationException {
        int width = 3;
        int height = 2;
        int stride = width * 4 + 4;
        byte[] pixels = new byte[width * height * 4];
        for (int i = 0; i < width * height; i++) {
            pixels[i * 4] = (byte) (0x10 + i * 7);
            pixels[i * 4 + 1] = (byte) (0x30 + i * 5);
            pixels[i * 4 + 2] = (byte) (0x70 + i * 3);
            pixels[i * 4 + 3] = (byte) (i == 0 ? 0x80 : 0xFF);
        }
        byte[] padded = new byte[stride * height];
        Arrays.fill(padded, (byte) 0x55);
        for (int y = 0; y < height; y++) {
            System.arraycopy(pixels, y * width * 4, padded, y * stride, width * 4);
        }
        byte[] sentinel = {1, 2, 3, 4};
        ImageCodec compactOnly =
                new ImageCodec() {
                    @Override
                    public String name() {
                        return "compact-only";
                    }

                    @Override
                    public boolean canEncode(ImageFormat format) {
                        return true;
                    }

                    @Override
                    public List<byte[]> decodeFrames(Path path) {
                        throw new UnsupportedOperationException();
                    }

                    @Override
                    public byte[] decodeFrame(byte[] data) {
                        throw new UnsupportedOperationException();
                    }

                    @Override
                    public byte[] encodeFrame(byte[] frame, ImageFormat format, int quality) {
                        assertEquals(8 + pixels.length, frame.length);
                        byte[] actual = Arrays.copyOfRange(frame, 8, frame.length);
                        assertArrayEquals(pixels, actual);
                        return sentinel;
                    }

                    @Override
                    public byte[] encodeView(RenderedPageView view, ImageFormat format, int quality) {
                        if (!view.isTight()) {
                            throw new IllegalArgumentException("non-tight view rejected");
                        }
                        return sentinel;
                    }

                    @Override
                    public void encodeViewToFile(
                            RenderedPageView view, Path output, ImageFormat format, int quality) {
                        if (!view.isTight()) {
                            throw new IllegalArgumentException("non-tight view rejected");
                        }
                        throw new AssertionError("expected padded view retry via encodeFrame");
                    }
                };
        try (RenderedPageView view = view(width, height, stride, padded)) {
            Method encView = ImageCodecs.class.getDeclaredMethod(
                    "encodeView",
                    RenderedPageView.class,
                    ImageFormat.class,
                    int.class,
                    ImageCodec.class);
            encView.setAccessible(true);
            // AVIF has no ImageIO writer, so success proves the codec, not the fallback, handled it.
            byte[] encoded = (byte[]) encView.invoke(null, view, ImageFormat.AVIF, 90, compactOnly);
            assertArrayEquals(sentinel, encoded);

            Path out = dir.resolve("compact-retry.bin");
            Method encFile = ImageCodecs.class.getDeclaredMethod(
                    "encodeViewToFile",
                    RenderedPageView.class,
                    Path.class,
                    ImageFormat.class,
                    int.class,
                    ImageCodec.class);
            encFile.setAccessible(true);
            encFile.invoke(null, view, out, ImageFormat.AVIF, 90, compactOnly);
            assertArrayEquals(sentinel, Files.readAllBytes(out));
        }
    }

    @Test
    void encodeViewFallsBackWhenPaddedViewRetryThrowsIOException(@TempDir Path dir)
            throws IOException, ReflectiveOperationException {
        int width = 3;
        int height = 2;
        int stride = width * 4 + 4;
        byte[] pixels = new byte[width * height * 4];
        for (int i = 0; i < width * height; i++) {
            pixels[i * 4] = (byte) (0x12 + i * 5);
            pixels[i * 4 + 1] = (byte) (0x34 + i * 3);
            pixels[i * 4 + 2] = (byte) (0x56 + i * 7);
            pixels[i * 4 + 3] = (byte) (i == 0 ? 0x80 : 0xFF);
        }
        byte[] padded = new byte[stride * height];
        Arrays.fill(padded, (byte) 0x7F);
        for (int y = 0; y < height; y++) {
            System.arraycopy(pixels, y * width * 4, padded, y * stride, width * 4);
        }
        ImageCodec ioFailingCodec =
                new ImageCodec() {
                    @Override
                    public String name() {
                        return "io-failing";
                    }

                    @Override
                    public boolean canEncode(ImageFormat format) {
                        return true;
                    }

                    @Override
                    public List<byte[]> decodeFrames(Path path) {
                        throw new UnsupportedOperationException();
                    }

                    @Override
                    public byte[] decodeFrame(byte[] data) {
                        throw new UnsupportedOperationException();
                    }

                    @Override
                    public byte[] encodeFrame(byte[] frame, ImageFormat format, int quality)
                            throws IOException {
                        throw new IOException("codec encodeFrame failed");
                    }

                    @Override
                    public byte[] encodeView(RenderedPageView view, ImageFormat format, int quality) {
                        throw new IllegalArgumentException("non-tight view rejected");
                    }

                    @Override
                    public void encodeViewToFile(
                            RenderedPageView view, Path output, ImageFormat format, int quality) {
                        throw new IllegalArgumentException("non-tight view rejected");
                    }
                };
        try (RenderedPageView view = view(width, height, stride, padded)) {
            Method encView = ImageCodecs.class.getDeclaredMethod(
                    "encodeView",
                    RenderedPageView.class,
                    ImageFormat.class,
                    int.class,
                    ImageCodec.class);
            encView.setAccessible(true);
            byte[] encoded = (byte[]) encView.invoke(null, view, ImageFormat.PNG, 90, ioFailingCodec);
            BufferedImage decoded = ImageIO.read(new ByteArrayInputStream(encoded));
            assertNotNull(decoded);
            assertPixels(decoded, pixels, width, height);

            Path out = dir.resolve("io-fallback.png");
            Method encFile = ImageCodecs.class.getDeclaredMethod(
                    "encodeViewToFile",
                    RenderedPageView.class,
                    Path.class,
                    ImageFormat.class,
                    int.class,
                    ImageCodec.class);
            encFile.setAccessible(true);
            encFile.invoke(null, view, out, ImageFormat.PNG, 90, ioFailingCodec);
            BufferedImage fileDecoded = ImageIO.read(out.toFile());
            assertNotNull(fileDecoded);
            assertPixels(fileDecoded, pixels, width, height);
        }
    }

    @Test
    void imageIoEncodeAndDecodeDoNotSpillTempFiles(@TempDir Path dir) throws IOException {
        assertTrue(ImageIO.getUseCache(), "ImageIO cache is expected to be enabled by default");
        Path tmpDir = Path.of(System.getProperty("java.io.tmpdir"));
        Set<Path> before = listImageIoTempFiles(tmpDir);

        BufferedImage image = patterned(32, 24, BufferedImage.TYPE_INT_RGB, 17);
        for (ImageFormat format : List.of(
                ImageFormat.PNG,
                ImageFormat.JPEG,
                ImageFormat.BMP,
                ImageFormat.TIFF)) {
            byte[] encoded = ImageCodecs.encode(image, format, 90);
            assertTrue(encoded.length > 0, "empty encoding for " + format);
            assertFalse(ImageCodecs.decodeFrames(encoded).isEmpty(), "decode failed for " + format);
        }

        Set<Path> after = listImageIoTempFiles(tmpDir);
        after.removeAll(before);
        assertTrue(after.isEmpty(), "ImageIO spilled temp files: " + after);
    }

    private static Set<Path> listImageIoTempFiles(Path dir) throws IOException {
        try (Stream<Path> files = Files.list(dir)) {
            return files
                    .filter(path -> {
                        String name = path.getFileName().toString();
                        return name.startsWith("imageio") && name.endsWith(".tmp");
                    })
                    .collect(Collectors.toSet());
        }
    }

    @Test
    void thumbnailAndLongImageStrideGuardsRejectInvalidStrides() {
        assertFalse(PdfThumbnails.isValidStride(10, 0, 4));
        assertFalse(PdfThumbnails.isValidStride(10, -4, 4));
        assertFalse(PdfThumbnails.isValidStride(10, 39, 4));
        assertTrue(PdfThumbnails.isValidStride(10, 40, 4));
        assertFalse(PdfThumbnails.isValidStride(1_000_000_000, 1_000_000_000, 4));
        assertTrue(PdfThumbnails.pixelOffset(1, 1_000_000, 3_000, 4) > Integer.MAX_VALUE);

        assertFalse(PdfLongImage.isValidBitmapStride(10, 0));
        assertFalse(PdfLongImage.isValidBitmapStride(10, -4));
        assertFalse(PdfLongImage.isValidBitmapStride(10, 39));
        assertTrue(PdfLongImage.isValidBitmapStride(10, 40));
        assertFalse(PdfLongImage.isValidBitmapStride(1_000_000_000, 1_000_000_000));
    }

    @Test
    void meanAbsDiffFastPathMatchesGetRgbReference() {
        int width = 4;
        int height = 4;
        BufferedImage[] images = {
            patterned(width, height, BufferedImage.TYPE_INT_ARGB, 3),
            patterned(width, height, BufferedImage.TYPE_INT_RGB, 5),
            patterned(width, height, BufferedImage.TYPE_INT_BGR, 7),
            patterned(width, height, BufferedImage.TYPE_3BYTE_BGR, 11)
        };
        for (BufferedImage a : images) {
            for (BufferedImage b : images) {
                double expected = referenceMeanAbsDiff(a, b, 1, 1, 2, 2);
                double actual = PdfCompressor.meanAbsDiff(a, b, 1, 1, 2, 2);
                assertEquals(expected, actual, 1e-9,
                        "mismatch for types " + a.getType() + " vs " + b.getType());
            }
        }
    }

    @SuppressWarnings("MustBeClosedChecker")
    private static RenderedPageView view(int width, int height, int stride, byte[] pixels) {
        Arena arena = Arena.ofShared();
        try {
            MemorySegment segment = arena.allocateFrom(ValueLayout.JAVA_BYTE, pixels);
            return new RenderedPageView(
                    width, height, stride, 4, PixelFormat.RGBA_STRAIGHT, segment, arena::close);
        } catch (RuntimeException e) {
            arena.close();
            throw e;
        }
    }

    private static void assertDecoded(RenderedPageView view, byte[] expected, int width, int height)
            throws IOException {
        byte[] encoded = ImageCodecs.encodeView(view, ImageFormat.PNG, 90);
        BufferedImage decoded = ImageIO.read(new ByteArrayInputStream(encoded));
        assertNotNull(decoded);
        assertPixels(decoded, expected, width, height);
    }

    private static void assertPixels(BufferedImage image, byte[] rgba, int width, int height) {
        assertEquals(width, image.getWidth());
        assertEquals(height, image.getHeight());
        for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++) {
                int off = (y * width + x) * 4;
                int expected = ((rgba[off + 3] & 0xFF) << 24)
                        | ((rgba[off] & 0xFF) << 16)
                        | ((rgba[off + 1] & 0xFF) << 8)
                        | (rgba[off + 2] & 0xFF);
                assertEquals(expected, image.getRGB(x, y),
                        "pixel mismatch at " + x + "," + y);
            }
        }
    }

    private static BufferedImage patterned(int width, int height, int type, int seed) {
        BufferedImage image = new BufferedImage(width, height, type);
        for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++) {
                int r = (seed + x * 17 + y * 31) & 0xFF;
                int g = (seed * 3 + x * 7 + y * 13) & 0xFF;
                int b = (seed * 5 + x * 23 + y * 11) & 0xFF;
                image.setRGB(x, y, 0xFF000000 | (r << 16) | (g << 8) | b);
            }
        }
        return image;
    }

    private static double referenceMeanAbsDiff(
            BufferedImage a, BufferedImage b, int x0, int y0, int tw, int th) {
        long sum = 0;
        long count = 0;
        for (int y = y0; y < y0 + th; y++) {
            for (int x = x0; x < x0 + tw; x++) {
                int pa = a.getRGB(x, y);
                int pb = b.getRGB(x, y);
                sum += Math.abs(((pa >> 16) & 0xFF) - ((pb >> 16) & 0xFF));
                sum += Math.abs(((pa >> 8) & 0xFF) - ((pb >> 8) & 0xFF));
                sum += Math.abs((pa & 0xFF) - (pb & 0xFF));
                count += 3;
            }
        }
        return count == 0 ? 0.0 : (double) sum / count;
    }
}
