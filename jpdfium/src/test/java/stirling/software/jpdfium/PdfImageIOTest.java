package stirling.software.jpdfium;

import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;
import stirling.software.jpdfium.internal.ImageCodecs;
import stirling.software.jpdfium.model.ColorType;
import stirling.software.jpdfium.model.ImageFormat;

import java.awt.Color;
import java.awt.Graphics2D;
import java.awt.image.BufferedImage;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import javax.imageio.ImageIO;
import javax.imageio.ImageReader;
import javax.imageio.ImageTypeSpecifier;
import javax.imageio.stream.ImageInputStream;
import java.io.File;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

class PdfImageIOTest {

    private BufferedImage createSampleImage() {
        BufferedImage img = new BufferedImage(100, 80, BufferedImage.TYPE_INT_RGB);
        Graphics2D g = img.createGraphics();
        try {
            g.setColor(Color.RED);
            g.fillRect(0, 0, 100, 80);
            g.setColor(Color.BLUE);
            g.fillOval(10, 10, 80, 60);
        } finally {
            g.dispose();
        }
        return img;
    }

    @Test
    void writeAndReadPngPath(@TempDir Path tempDir) throws Exception {
        BufferedImage original = createSampleImage();
        Path file = tempDir.resolve("test.png");

        assertTrue(PdfImageIO.write(original, "PNG", file));
        assertTrue(Files.exists(file));
        assertTrue(Files.size(file) > 0);

        BufferedImage readBack = PdfImageIO.read(file);
        assertNotNull(readBack);
        assertEquals(original.getWidth(), readBack.getWidth());
        assertEquals(original.getHeight(), readBack.getHeight());
    }

    @Test
    void writeAndReadFile(@TempDir Path tempDir) throws Exception {
        BufferedImage original = createSampleImage();
        File file = tempDir.resolve("test.jpg").toFile();

        assertTrue(PdfImageIO.write(original, ImageFormat.JPEG, file));
        assertTrue(file.exists());
        assertTrue(file.length() > 0);

        BufferedImage readBack = PdfImageIO.read(file);
        assertNotNull(readBack);
        assertEquals(original.getWidth(), readBack.getWidth());
        assertEquals(original.getHeight(), readBack.getHeight());
    }

    @Test
    void writeAndReadStreamsAndBytes() throws Exception {
        BufferedImage original = createSampleImage();

        ByteArrayOutputStream baos = new ByteArrayOutputStream();
        assertTrue(PdfImageIO.write(original, "PNG", baos));
        assertTrue(baos.size() > 0);

        BufferedImage fromStream = PdfImageIO.read(new ByteArrayInputStream(baos.toByteArray()));
        assertNotNull(fromStream);
        assertEquals(original.getWidth(), fromStream.getWidth());

        byte[] bytes = PdfImageIO.writeToBytes(original, "PNG");
        assertTrue(bytes.length > 0);
        BufferedImage fromBytes = PdfImageIO.read(bytes);
        assertNotNull(fromBytes);
        assertEquals(original.getWidth(), fromBytes.getWidth());
    }

    @Test
    void canWriteChecks() {
        assertTrue(PdfImageIO.canWrite("png"));
        assertTrue(PdfImageIO.canWrite("jpg"));
        assertTrue(PdfImageIO.canWrite(ImageFormat.PNG));
        assertTrue(PdfImageIO.canWrite(ImageFormat.JPEG));
        assertFalse(PdfImageIO.canWrite("nonexistent_format_xyz"));
    }

    @Test
    void pdfImageConverterDelegates(@TempDir Path tempDir) throws Exception {
        BufferedImage original = createSampleImage();
        Path file = tempDir.resolve("converter-test.png");

        assertTrue(PdfImageConverter.write(original, "PNG", file));
        assertTrue(Files.exists(file));

        BufferedImage readBack = PdfImageConverter.read(file);
        assertNotNull(readBack);
        assertEquals(original.getWidth(), readBack.getWidth());
    }

    @Test
    void multiPageTiffRoundTrip(@TempDir Path tempDir) throws Exception {
        BufferedImage frame1 = createSampleImage();
        BufferedImage frame2 = new BufferedImage(120, 90, BufferedImage.TYPE_INT_RGB);
        Graphics2D g = frame2.createGraphics();
        try {
            g.setColor(Color.GREEN);
            g.fillRect(0, 0, 120, 90);
        } finally {
            g.dispose();
        }

        List<BufferedImage> frames = List.of(frame1, frame2);
        Path tiffFile = tempDir.resolve("multipage.tiff");

        PdfImageIO.writeMultiPageTiff(frames, tiffFile);
        assertTrue(Files.exists(tiffFile));
        assertTrue(Files.size(tiffFile) > 0);

        List<BufferedImage> readBack = PdfImageIO.readAllFrames(tiffFile);
        assertEquals(2, readBack.size());
        assertEquals(100, readBack.get(0).getWidth());
        assertEquals(80, readBack.get(0).getHeight());
        assertEquals(120, readBack.get(1).getWidth());
        assertEquals(90, readBack.get(1).getHeight());

        // Test bytes round trip
        byte[] tiffBytes = PdfImageIO.writeMultiPageTiffToBytes(frames);
        assertNotNull(tiffBytes);
        assertTrue(tiffBytes.length > 0);
        List<BufferedImage> fromBytes = PdfImageIO.readAllFrames(tiffBytes);
        assertEquals(2, fromBytes.size());
    }

    @Test
    void multiPageTiffPreservesGrayAndBinary() throws Exception {
        BufferedImage gray = new BufferedImage(64, 64, BufferedImage.TYPE_BYTE_GRAY);
        BufferedImage binary = new BufferedImage(64, 64, BufferedImage.TYPE_BYTE_BINARY);
        Graphics2D grayGraphics = gray.createGraphics();
        Graphics2D binaryGraphics = binary.createGraphics();
        try {
            grayGraphics.setColor(new Color(128, 128, 128));
            grayGraphics.fillRect(0, 0, 64, 64);
            binaryGraphics.setColor(Color.BLACK);
            binaryGraphics.fillRect(0, 0, 64, 64);
            binaryGraphics.setColor(Color.WHITE);
            binaryGraphics.fillRect(0, 0, 32, 64);
        } finally {
            grayGraphics.dispose();
            binaryGraphics.dispose();
        }

        assertTiffType(PdfImageIO.writeMultiPageTiffToBytes(List.of(gray, gray)), 1, 8);
        assertTiffType(PdfImageIO.writeMultiPageTiffToBytes(List.of(binary, binary)), 1, 1);
    }

    private static void assertTiffType(byte[] tiff, int bands, int pixelBits) throws Exception {
        try (ImageInputStream input = ImageIO.createImageInputStream(new ByteArrayInputStream(tiff))) {
            assertNotNull(input);
            var readers = ImageIO.getImageReaders(input);
            assertTrue(readers.hasNext(), "JDK TIFF reader unavailable");
            ImageReader reader = readers.next();
            try {
                reader.setInput(input);
                ImageTypeSpecifier type = reader.getRawImageType(0);
                if (type == null) {
                    type = reader.getImageTypes(0).next();
                }
                assertEquals(bands, type.getNumBands());
                assertEquals(pixelBits, type.getColorModel().getPixelSize());
            } finally {
                reader.dispose();
            }
        }
    }

    @Test
    void combineVerticallyTest() {
        BufferedImage img1 = new BufferedImage(100, 50, BufferedImage.TYPE_INT_RGB);
        BufferedImage img2 = new BufferedImage(80, 70, BufferedImage.TYPE_INT_RGB);

        BufferedImage combined = PdfImageIO.combineVertically(List.of(img1, img2));
        assertNotNull(combined);
        assertEquals(100, combined.getWidth()); // maxWidth(100, 80)
        assertEquals(120, combined.getHeight()); // totalHeight(50 + 70)

        BufferedImage combinedGray = PdfImageIO.combineVertically(
                List.of(img1, img2),
                ColorType.GRAY,
                false);
        assertNotNull(combinedGray);
        assertEquals(BufferedImage.TYPE_BYTE_GRAY, combinedGray.getType());
    }

    @Test
    void combineVerticallyRejectsBoundingBoxOverflow() {
        // Fuzz regression: sum of frame pixels is small, but the bounding box
        // (maxWidth * totalHeight) exceeds the pixel budget and would otherwise
        // overflow int or OOM during BufferedImage allocation.
        BufferedImage wide = new BufferedImage(10_000, 1, BufferedImage.TYPE_INT_RGB);
        BufferedImage tall = new BufferedImage(1, 60_000, BufferedImage.TYPE_INT_RGB);

        IllegalArgumentException error = assertThrows(IllegalArgumentException.class,
                () -> PdfImageIO.combineVertically(List.of(wide, tall)));
        assertTrue(error.getMessage().contains("max_pixels"), error.getMessage());
    }

    @Test
    void thumbnailImageTest() throws Exception {
        BufferedImage original = createSampleImage();
        byte[] pngBytes = PdfImageIO.writeToBytes(original, "PNG");

        BufferedImage thumb = PdfImageIO.thumbnailImage(pngBytes, 50);
        assertNotNull(thumb);
        assertEquals(50, thumb.getWidth());
        assertEquals(40, thumb.getHeight());
    }

    @Test
    void hugeDeclaredPngDimensionsAreRejectedBeforeDecode() {
        // Fuzz regression: PNG IHDR declares 20046 x 1313754702 pixels. The
        // dimension guard must reject it before ImageIO allocates the raster.
        byte[] png = {
            (byte) 0x89, (byte) 0x50, (byte) 0x4e, (byte) 0x47, (byte) 0x0d, (byte) 0x0a,
            (byte) 0x1a, (byte) 0x0a, (byte) 0x00, (byte) 0x00, (byte) 0x00, (byte) 0x0d,
            (byte) 0x49, (byte) 0x48, (byte) 0x44, (byte) 0x52, (byte) 0x00, (byte) 0x00,
            (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e,
            (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e,
            (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e,
            (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e,
            (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e,
            (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e, (byte) 0x4e,
            (byte) 0x4e, (byte) 0x63, (byte) 0x00, (byte) 0x00, (byte) 0x00, (byte) 0x2b,
            (byte) 0x49, (byte) 0x44, (byte) 0x41, (byte) 0x54, (byte) 0x78, (byte) 0x9c,
            (byte) 0xed, (byte) 0xcd, (byte) 0xb1, (byte) 0x09, (byte) 0x00, (byte) 0x00,
            (byte) 0x08, (byte) 0xc0, (byte) 0xb0, (byte) 0x0a, (byte) 0x0a, (byte) 0x82,
            (byte) 0xff, (byte) 0xff, (byte) 0xeb, (byte) 0x13, (byte) 0xba, (byte) 0x15,
            (byte) 0xb2, (byte) 0x27, (byte) 0x80, (byte) 0xa6, (byte) 0xfe, (byte) 0x24,
            (byte) 0x53, (byte) 0xf0, (byte) 0xc8, (byte) 0xc0, (byte) 0xc0, (byte) 0xc0,
            (byte) 0xc0, (byte) 0xc0, (byte) 0xc0, (byte) 0xc0, (byte) 0xe0, (byte) 0xc6,
            (byte) 0x82
        };
        assertThrows(IOException.class, () -> PdfImageIO.readAllFrames(png));
    }

    @Test
    void frameFromSubImage() {
        BufferedImage parent = new BufferedImage(100, 100, BufferedImage.TYPE_INT_ARGB);
        BufferedImage sub = parent.getSubimage(10, 10, 40, 30);
        byte[] frame = ImageCodecs.frameFromImage(sub);
        assertNotNull(frame);
        assertEquals(8 + 40 * 30 * 4, frame.length);
    }
}
