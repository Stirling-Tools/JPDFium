package stirling.software.jpdfium.model;

import org.junit.jupiter.api.Test;

import java.awt.image.BufferedImage;
import java.awt.image.DataBufferByte;
import java.awt.image.DataBufferInt;
import java.util.Random;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertThrows;

/** Bit-exact parity tests for the VarHandle pixel packing in {@link RenderResult}. */
class RenderResultPackTest {

    @Test
    void argbAndRgbPackingMatchesReference() {
        int[][] shapes = {{1, 1}, {3, 2}, {7, 5}, {17, 3}};
        for (int[] shape : shapes) {
            int width = shape[0];
            int height = shape[1];
            byte[] rgba = randomRgba(width * height, width * 31 + height);
            RenderResult result = new RenderResult(width, height, rgba);

            assertArrayEquals(referenceArgb(rgba, width * height),
                    pixels(result.toBufferedImage(true)), "ARGB " + width + "x" + height);
            assertArrayEquals(referenceRgb(rgba, width * height),
                    pixels(result.toBufferedImage(false)), "RGB " + width + "x" + height);
            assertArrayEquals(referenceRgb(rgba, width * height),
                    pixels(result.toBufferedImage(ColorType.RGB)), "RGB ColorType");
            assertArrayEquals(referenceArgb(rgba, width * height),
                    pixels(result.toBufferedImage(ColorType.ARGB)), "ARGB ColorType");
        }
    }

    @Test
    void highBitBytesInEveryChannel() {
        byte[] rgba = {
                (byte) 0xFF, (byte) 0xFF, (byte) 0xFF, (byte) 0xFF,
                (byte) 0x80, (byte) 0x81, (byte) 0xFE, (byte) 0x7F,
                (byte) 0x00, (byte) 0x80, (byte) 0xFF, (byte) 0x80,
                (byte) 0x7F, (byte) 0x00, (byte) 0x80, (byte) 0x01
        };
        RenderResult result = new RenderResult(4, 1, rgba);

        assertArrayEquals(referenceArgb(rgba, 4), pixels(result.toBufferedImage(true)));
        assertArrayEquals(referenceRgb(rgba, 4), pixels(result.toBufferedImage(false)));
        assertEquals(0xFF_FFFFFF, result.toBufferedImage(true).getRGB(0, 0));
        assertEquals(0x7F_8081FE, result.toBufferedImage(true).getRGB(1, 0));
        assertEquals(0x00_8081FE, pixels(result.toBufferedImage(false))[1]);
    }

    @Test
    void grayMatchesReference() {
        int[][] shapes = {{1, 1}, {5, 3}, {16, 2}};
        for (int[] shape : shapes) {
            int width = shape[0];
            int height = shape[1];
            byte[] rgba = randomRgba(width * height, width * 17 + height);
            BufferedImage image = new RenderResult(width, height, rgba).toBufferedImage(ColorType.GRAY);
            assertEquals(BufferedImage.TYPE_BYTE_GRAY, image.getType());
            byte[] actual = ((DataBufferByte) image.getRaster().getDataBuffer()).getData();
            byte[] expected = new byte[width * height];
            for (int i = 0; i < expected.length; i++) {
                int off = i * 4;
                int r = rgba[off] & 0xFF;
                int g = rgba[off + 1] & 0xFF;
                int b = rgba[off + 2] & 0xFF;
                expected[i] = (byte) ((r * 77 + g * 150 + b * 29) >> 8);
            }
            assertArrayEquals(expected, actual, "GRAY " + width + "x" + height);
        }
    }

    @Test
    void binaryMatchesReference() {
        int[][] shapes = {{1, 1}, {7, 2}, {9, 4}, {16, 3}};
        for (int[] shape : shapes) {
            int width = shape[0];
            int height = shape[1];
            byte[] rgba = randomRgba(width * height, width * 13 + height);
            BufferedImage image = new RenderResult(width, height, rgba).toBufferedImage(ColorType.BINARY);
            assertEquals(BufferedImage.TYPE_BYTE_BINARY, image.getType());
            byte[] actual = ((DataBufferByte) image.getRaster().getDataBuffer()).getData();
            int lineBytes = (width + 7) / 8;
            byte[] expected = new byte[lineBytes * height];
            for (int y = 0; y < height; y++) {
                for (int x = 0; x < width; x++) {
                    int off = (y * width + x) * 4;
                    int r = rgba[off] & 0xFF;
                    int g = rgba[off + 1] & 0xFF;
                    int b = rgba[off + 2] & 0xFF;
                    if (((r * 77 + g * 150 + b * 29) >> 8) > 128) {
                        expected[y * lineBytes + (x >> 3)] |= (byte) (0x80 >> (x & 7));
                    }
                }
            }
            assertArrayEquals(expected, actual, "BINARY " + width + "x" + height);
        }
    }

    @Test
    void shortRgbaIsRejected() {
        RenderResult result = new RenderResult(2, 1, new byte[4]);
        assertThrows(ArrayIndexOutOfBoundsException.class, () -> result.toBufferedImage(true));
        assertThrows(ArrayIndexOutOfBoundsException.class, () -> result.toBufferedImage(false));
        assertThrows(ArrayIndexOutOfBoundsException.class, () -> result.toBufferedImage(ColorType.GRAY));
        assertThrows(ArrayIndexOutOfBoundsException.class, () -> result.toBufferedImage(ColorType.BINARY));
    }

    private static byte[] randomRgba(int pixels, long seed) {
        byte[] data = new byte[pixels * 4];
        Random random = new Random(seed);
        random.nextBytes(data);
        // Force edge values in every channel so sign-extension bugs surface.
        for (int i = 0; i < data.length; i += 7) {
            data[i] = (byte) 0x80;
        }
        if (data.length > 0) {
            data[0] = (byte) 0xFF;
            data[data.length - 1] = (byte) 0xFF;
        }
        return data;
    }

    private static int[] pixels(BufferedImage image) {
        return ((DataBufferInt) image.getRaster().getDataBuffer()).getData();
    }

    private static int[] referenceArgb(byte[] rgba, int pixels) {
        int[] out = new int[pixels];
        for (int i = 0; i < pixels; i++) {
            int off = i * 4;
            int r = rgba[off] & 0xFF;
            int g = rgba[off + 1] & 0xFF;
            int b = rgba[off + 2] & 0xFF;
            int a = rgba[off + 3] & 0xFF;
            out[i] = (a << 24) | (r << 16) | (g << 8) | b;
        }
        return out;
    }

    private static int[] referenceRgb(byte[] rgba, int pixels) {
        int[] out = new int[pixels];
        for (int i = 0; i < pixels; i++) {
            int off = i * 4;
            int r = rgba[off] & 0xFF;
            int g = rgba[off + 1] & 0xFF;
            int b = rgba[off + 2] & 0xFF;
            out[i] = (r << 16) | (g << 8) | b;
        }
        return out;
    }
}
