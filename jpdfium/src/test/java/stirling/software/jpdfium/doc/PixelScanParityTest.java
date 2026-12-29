package stirling.software.jpdfium.doc;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNull;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.nio.ByteOrder;
import java.util.Arrays;
import java.util.Random;

import org.junit.jupiter.api.Test;

import stirling.software.jpdfium.doc.PdfDiff.DiffBounds;

class PixelScanParityTest {

    private static final ValueLayout.OfInt PIXEL_LAYOUT =
            ValueLayout.JAVA_INT_UNALIGNED.withOrder(ByteOrder.LITTLE_ENDIAN);

    @Test
    void diffPixelsMatchesNaiveOnIdenticalBuffers() {
        byte[] a = pattern(11, 7, 1);
        byte[] b = a.clone();
        assertDiffParity(a, b, 11, 7, 0);
    }

    @Test
    void diffPixelsMatchesNaiveOnSinglePixelsAtCornersAndCenter() {
        int w = 11;
        int h = 7;
        int[][] points = {{0, 0}, {w - 1, 0}, {0, h - 1}, {w - 1, h - 1}, {w / 2, h / 2}};
        for (int[] point : points) {
            byte[] a = pattern(w, h, 1);
            byte[] b = a.clone();
            int idx = (point[1] * w + point[0]) * 4;
            b[idx] = (byte) (a[idx] + 100);
            assertDiffParity(a, b, w, h, 10);
        }
    }

    @Test
    void diffPixelsIgnoresAlphaOnlyDifference() {
        int w = 9;
        int h = 5;
        byte[] a = pattern(w, h, 2);
        byte[] b = a.clone();
        for (int i = 3; i < b.length; i += 4) {
            b[i] = (byte) (b[i] ^ 0xFF);
        }
        DiffBounds result = PdfDiff.diffPixels(a, b, w, h, 0);
        assertEquals(-1, result.maxX());
        assertEquals(0, result.diffCount());
        assertDiffParity(a, b, w, h, 0);
    }

    @Test
    void diffPixelsMatchesNaiveOnDenseAndSparseDiffs() {
        byte[] a = pattern(13, 9, 3);
        byte[] b = a.clone();
        for (int i = 0; i < b.length; i++) {
            b[i] = (byte) (b[i] + 17);
        }
        assertDiffParity(a, b, 13, 9, 5);

        byte[] c = a.clone();
        c[(4 * 13 + 7) * 4 + 2] = (byte) (c[(4 * 13 + 7) * 4 + 2] ^ 0x7F);
        assertDiffParity(a, c, 13, 9, 5);
    }

    @Test
    void diffPixelsMatchesNaiveAtThresholdBoundary() {
        int w = 5;
        int h = 3;
        int threshold = 10;
        byte[] a = pattern(w, h, 4);
        int idx = (1 * w + 2) * 4;
        a[idx] = 100;
        byte[] b = a.clone();
        b[idx] = (byte) (a[idx] + threshold);
        DiffBounds equal = PdfDiff.diffPixels(a, b, w, h, threshold);
        assertEquals(0, equal.diffCount());
        assertDiffParity(a, b, w, h, threshold);

        b[idx] = (byte) (a[idx] + threshold + 1);
        DiffBounds above = PdfDiff.diffPixels(a, b, w, h, threshold);
        assertEquals(1, above.diffCount());
        assertDiffParity(a, b, w, h, threshold);
    }

    @Test
    void diffPixelsMatchesNaiveOnOddWidthsAndRandomBuffers() {
        Random random = new Random(42);
        for (int[] size : new int[][]{{1, 1}, {3, 2}, {7, 5}, {17, 4}, {31, 9}}) {
            int w = size[0];
            int h = size[1];
            byte[] a = new byte[w * h * 4];
            random.nextBytes(a);
            byte[] b = a.clone();
            for (int i = 0; i < b.length; i++) {
                if (random.nextInt(7) == 0) {
                    b[i] = (byte) random.nextInt(256);
                }
            }
            assertDiffParity(a, b, w, h, random.nextInt(80));
        }
    }

    @Test
    void findContentBoundsMatchesNaiveOnWhiteAndSingleDarkPixels() {
        int w = 11;
        int h = 7;
        int stride = w * 4;
        int white = 250;

        int[] allWhite = new int[w * h];
        Arrays.fill(allWhite, 0xFFFFFFFF);
        try (Arena arena = Arena.ofConfined()) {
            assertNull(PdfAutoCrop.findContentBounds(
                    toSegment(arena, allWhite, w, h, stride, 0xFFFFFFFF), w, h, stride, white));

            int[][] points = {{0, 0}, {w - 1, 0}, {0, h - 1}, {w - 1, h - 1}, {w / 2, h / 2}};
            for (int[] point : points) {
                int[] pixels = allWhite.clone();
                pixels[point[1] * w + point[0]] = 0xFF000000 | 10;
                MemorySegment buffer = toSegment(arena, pixels, w, h, stride, 0xFFFFFFFF);
                assertArrayEquals(naiveFindContentBounds(buffer, w, h, stride, white),
                        PdfAutoCrop.findContentBounds(buffer, w, h, stride, white));
            }
        }
    }

    @Test
    void findContentBoundsMatchesNaiveForNearWhiteAndPadding() {
        int w = 9;
        int h = 6;
        int stride = w * 4 + 12;
        int white = 249;
        int[] pixels = new int[w * h];
        Arrays.fill(pixels, 0xFFFFFFFF);
        // Red channel 248 is below 249; red channel 249 is not.
        pixels[1 * w + 2] = 0xFFF8FFFF;
        pixels[4 * w + 6] = 0xFFFFFFF9;
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment buffer = toSegment(arena, pixels, w, h, stride, 0xFFFFFFFF);
            assertArrayEquals(new int[]{2, 1, 2, 1},
                    PdfAutoCrop.findContentBounds(buffer, w, h, stride, white));
            assertArrayEquals(naiveFindContentBounds(buffer, w, h, stride, white),
                    PdfAutoCrop.findContentBounds(buffer, w, h, stride, white));
        }
    }

    @Test
    void findContentBoundsMatchesNaiveOnFullBleedBorderAndRandomPixels() {
        int w = 13;
        int h = 8;
        int stride = w * 4 + 4;
        int[] pixels = new int[w * h];
        Arrays.fill(pixels, 0xFFFFFFFF);
        for (int x = 0; x < w; x++) {
            pixels[x] = 0xFF000000;
            pixels[(h - 1) * w + x] = 0xFF000000;
        }
        for (int y = 0; y < h; y++) {
            pixels[y * w] = 0xFF000000;
            pixels[y * w + w - 1] = 0xFF000000;
        }
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment buffer = toSegment(arena, pixels, w, h, stride, 0xFFFFFFFF);
            assertArrayEquals(new int[]{0, 0, w - 1, h - 1},
                    PdfAutoCrop.findContentBounds(buffer, w, h, stride, 240));
            assertArrayEquals(naiveFindContentBounds(buffer, w, h, stride, 240),
                    PdfAutoCrop.findContentBounds(buffer, w, h, stride, 240));
        }

        Random random = new Random(7);
        for (int iteration = 0; iteration < 5; iteration++) {
            int[] randomPixels = new int[w * h];
            for (int i = 0; i < randomPixels.length; i++) {
                randomPixels[i] = random.nextInt(10) == 0
                        ? random.nextInt() : 0xFFFFFFFF;
            }
            try (Arena arena = Arena.ofConfined()) {
                MemorySegment buffer = toSegment(arena, randomPixels, w, h, stride, 0xFFFFFFFF);
                assertArrayEquals(naiveFindContentBounds(buffer, w, h, stride, 230),
                        PdfAutoCrop.findContentBounds(buffer, w, h, stride, 230));
            }
        }
    }

    @Test
    void isUniformMatchesNaiveOnUniformAndPatternedPixels() {
        byte[] white = new byte[16 * 12 * 4];
        Arrays.fill(white, (byte) 0xFF);
        assertUniformParity(white, 16, 12, 0.01);

        byte[] gray = new byte[16 * 12 * 4];
        for (int i = 0; i < gray.length; i++) {
            gray[i] = (byte) 128;
        }
        assertUniformParity(gray, 16, 12, 0.01);

        byte[] stripes = new byte[16 * 12 * 4];
        for (int y = 0; y < 12; y++) {
            for (int x = 0; x < 16; x++) {
                int idx = (y * 16 + x) * 4;
                int value = (y % 2 == 0) ? 0 : 255;
                stripes[idx] = (byte) value;
                stripes[idx + 1] = (byte) value;
                stripes[idx + 2] = (byte) value;
            }
        }
        assertUniformParity(stripes, 16, 12, 0.01);

        byte[] checker = new byte[16 * 12 * 4];
        for (int y = 0; y < 12; y++) {
            for (int x = 0; x < 16; x++) {
                int idx = (y * 16 + x) * 4;
                int value = ((x + y) % 2 == 0) ? 20 : 220;
                checker[idx] = (byte) value;
                checker[idx + 1] = (byte) (value / 2);
                checker[idx + 2] = (byte) (255 - value);
            }
        }
        assertUniformParity(checker, 16, 12, 0.01);
    }

    @Test
    void isUniformMatchesNaiveAtEdgeThresholds() {
        byte[] pixels = new byte[16 * 12 * 4];
        for (int i = 0; i < 16 * 12; i++) {
            int idx = i * 4;
            pixels[idx] = (byte) (i % 256);
            pixels[idx + 1] = (byte) ((i * 3) % 256);
            pixels[idx + 2] = (byte) ((i * 7) % 256);
        }
        double base = naiveNormalizedVariance(pixels, 16, 12);
        double[] thresholds = {
            0.0, base * 0.999999, base * 1.000001, 0.01, 0.5, 1.0
        };
        for (double threshold : thresholds) {
            assertUniformParity(pixels, 16, 12, threshold);
        }
    }

    @Test
    void isUniformMatchesNaiveOnTruncatedBuffer() {
        byte[] pixels = new byte[20];
        for (int i = 0; i < pixels.length; i++) {
            pixels[i] = (byte) (i * 31);
        }
        assertUniformParity(pixels, 8, 8, 0.01);
        assertUniformParity(pixels, 8, 8, 0.0001);
    }

    private static void assertDiffParity(byte[] a, byte[] b, int w, int h, int threshold) {
        int[] expected = naiveDiff(a, b, w, h, threshold);
        DiffBounds actual = PdfDiff.diffPixels(a, b, w, h, threshold);
        assertEquals(expected[0], actual.minX());
        assertEquals(expected[1], actual.minY());
        assertEquals(expected[2], actual.maxX());
        assertEquals(expected[3], actual.maxY());
        assertEquals(expected[4], actual.diffCount());
    }

    private static int[] naiveDiff(byte[] pixels1, byte[] pixels2,
                                   int w, int h, int threshold) {
        int minX = w;
        int minY = h;
        int maxX = -1;
        int maxY = -1;
        int diffCount = 0;
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                int idx = (y * w + x) * 4;
                if (idx + 2 >= pixels1.length || idx + 2 >= pixels2.length) continue;
                int db = Math.abs(Byte.toUnsignedInt(pixels1[idx])
                        - Byte.toUnsignedInt(pixels2[idx]));
                int dg = Math.abs(Byte.toUnsignedInt(pixels1[idx + 1])
                        - Byte.toUnsignedInt(pixels2[idx + 1]));
                int dr = Math.abs(Byte.toUnsignedInt(pixels1[idx + 2])
                        - Byte.toUnsignedInt(pixels2[idx + 2]));
                if (db > threshold || dg > threshold || dr > threshold) {
                    diffCount++;
                    minX = Math.min(minX, x);
                    maxX = Math.max(maxX, x);
                    minY = Math.min(minY, y);
                    maxY = Math.max(maxY, y);
                }
            }
        }
        return new int[]{minX, minY, maxX, maxY, diffCount};
    }

    private static byte[] pattern(int w, int h, int seed) {
        byte[] pixels = new byte[w * h * 4];
        for (int i = 0; i < pixels.length; i++) {
            pixels[i] = (byte) ((i * 31 + seed * 17) & 0xFF);
        }
        return pixels;
    }

    private static MemorySegment toSegment(Arena arena, int[] pixels,
                                           int w, int h, int stride, int pad) {
        MemorySegment segment = arena.allocate((long) stride * h);
        for (int y = 0; y < h; y++) {
            long rowOffset = (long) y * stride;
            for (int x = 0; x < w; x++) {
                segment.set(PIXEL_LAYOUT, rowOffset + (long) x * 4, pixels[y * w + x]);
            }
            for (int x = w; x < stride / 4; x++) {
                segment.set(PIXEL_LAYOUT, rowOffset + (long) x * 4, pad);
            }
        }
        return segment;
    }

    private static int[] naiveFindContentBounds(MemorySegment buffer, int w, int h,
                                                int stride, int whiteVal) {
        int minX = w;
        int minY = h;
        int maxX = -1;
        int maxY = -1;
        for (int y = 0; y < h; y++) {
            long rowOffset = (long) y * stride;
            for (int x = 0; x < w; x++) {
                int pixel = buffer.get(PIXEL_LAYOUT, rowOffset + (long) x * 4);
                int b = pixel & 0xFF;
                int g = (pixel >>> 8) & 0xFF;
                int r = (pixel >>> 16) & 0xFF;
                if (r < whiteVal || g < whiteVal || b < whiteVal) {
                    minX = Math.min(minX, x);
                    maxX = Math.max(maxX, x);
                    minY = Math.min(minY, y);
                    maxY = Math.max(maxY, y);
                }
            }
        }
        return maxX < 0 ? null : new int[]{minX, minY, maxX, maxY};
    }

    private static void assertUniformParity(byte[] pixels, int w, int h, double threshold) {
        boolean expected = naiveUniform(pixels, w, h, threshold);
        assertEquals(expected, BlankPageDetector.isUniform(pixels, w, h, threshold));
    }

    private static boolean naiveUniform(byte[] pixels, int w, int h, double threshold) {
        if (pixels.length < 4) return true;
        int count = w * h;
        long sumR = 0;
        long sumG = 0;
        long sumB = 0;
        for (int i = 0; i < count && i * 4 + 2 < pixels.length; i++) {
            sumR += pixels[i * 4] & 0xFF;
            sumG += pixels[i * 4 + 1] & 0xFF;
            sumB += pixels[i * 4 + 2] & 0xFF;
        }
        double meanR = (double) sumR / count;
        double meanG = (double) sumG / count;
        double meanB = (double) sumB / count;
        double varR = 0;
        double varG = 0;
        double varB = 0;
        for (int i = 0; i < count && i * 4 + 2 < pixels.length; i++) {
            double dr = (pixels[i * 4] & 0xFF) - meanR;
            double dg = (pixels[i * 4 + 1] & 0xFF) - meanG;
            double db = (pixels[i * 4 + 2] & 0xFF) - meanB;
            varR += dr * dr;
            varG += dg * dg;
            varB += db * db;
        }
        varR /= count;
        varG /= count;
        varB /= count;
        double normalizedVariance = (varR + varG + varB) / (3.0 * 255.0 * 255.0);
        return normalizedVariance < threshold;
    }

    private static double naiveNormalizedVariance(byte[] pixels, int w, int h) {
        int count = w * h;
        long sumR = 0;
        long sumG = 0;
        long sumB = 0;
        for (int i = 0; i < count; i++) {
            sumR += pixels[i * 4] & 0xFF;
            sumG += pixels[i * 4 + 1] & 0xFF;
            sumB += pixels[i * 4 + 2] & 0xFF;
        }
        double meanR = (double) sumR / count;
        double meanG = (double) sumG / count;
        double meanB = (double) sumB / count;
        double varR = 0;
        double varG = 0;
        double varB = 0;
        for (int i = 0; i < count; i++) {
            double dr = (pixels[i * 4] & 0xFF) - meanR;
            double dg = (pixels[i * 4 + 1] & 0xFF) - meanG;
            double db = (pixels[i * 4 + 2] & 0xFF) - meanB;
            varR += dr * dr;
            varG += dg * dg;
            varB += db * db;
        }
        varR /= count;
        varG /= count;
        varB /= count;
        return (varR + varG + varB) / (3.0 * 255.0 * 255.0);
    }
}
