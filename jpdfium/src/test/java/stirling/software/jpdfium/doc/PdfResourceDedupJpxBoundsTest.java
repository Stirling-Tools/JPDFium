package stirling.software.jpdfium.doc;

import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import org.junit.jupiter.api.Test;

class PdfResourceDedupJpxBoundsTest {

    private static final long MAX_PIXELS = 8L * 1024 * 1024;

    @Test
    void acceptsSmallRawJ2kAndJp2WithinBudget() {
        byte[] j2k = minimalJ2k(16, 16);
        byte[] jp2 = wrapInJp2(j2k);
        assertFalse(check(j2k));
        assertFalse(check(jp2));
    }

    @Test
    void rejectsOversizedJ2kAndJp2BeforeBitmapAllocation() {
        byte[] oversizedJ2k = minimalJ2k(10_000, 10_000);
        byte[] oversizedJp2 = wrapInJp2(oversizedJ2k);
        assertTrue(check(oversizedJ2k));
        assertTrue(check(oversizedJp2));
    }

    @Test
    void rejectsMalformedOrMultipleCodestreamInputs() {
        assertTrue(check(new byte[] {(byte) 0xFF, 0x4F, (byte) 0xFF, 0x51}));
        assertTrue(check(new byte[] {0, 1, 2, 3, 4, 5}));
        byte[] small = minimalJ2k(16, 16);
        byte[] jp2WithTwo = wrapInTwoCodestreams(small, small);
        assertTrue(check(jp2WithTwo));
    }

    @Test
    void rejectsJp2WithCodestreamPast128BoxesAndExcessComponents() {
        byte[] small = minimalJ2k(16, 16);
        assertTrue(check(wrapWithFillerBoxesThenTwoCodestreams(128, small, small)));
        assertTrue(check(minimalJ2kWithComponents(16, 16, 17)));
    }

    @Test
    void validatesDctDecodeDimensionsBeforeDecode() {
        assertFalse(checkDct(minimalJpeg(16, 16)));
        assertTrue(checkDct(minimalJpeg(10_000, 10_000)));
        assertTrue(checkDct(new byte[] {(byte) 0xFF, (byte) 0xD8, (byte) 0xFF, (byte) 0xD9}));
    }

    private static boolean checkDct(byte[] data) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment seg = arena.allocate(data.length);
            seg.copyFrom(MemorySegment.ofArray(data));
            return PdfResourceDedup.dctExceedsBitmapBudget(seg, data.length, MAX_PIXELS);
        }
    }

    private static boolean check(byte[] data) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment seg = arena.allocate(data.length);
            seg.copyFrom(MemorySegment.ofArray(data));
            return PdfResourceDedup.jpxExceedsBitmapBudget(seg, data.length, MAX_PIXELS);
        }
    }

    static byte[] minimalJ2k(int width, int height) {
        // SOC (2) + SIZ (2 + Lsiz=41) + EOC (2) = 47 bytes
        ByteBuffer buf = ByteBuffer.allocate(47).order(ByteOrder.BIG_ENDIAN);
        buf.putShort((short) 0xFF4F); // SOC
        buf.putShort((short) 0xFF51); // SIZ
        buf.putShort((short) 41); // Lsiz = 38 + 3 * 1
        buf.putShort((short) 0); // Rsiz
        buf.putInt(width); // Xsiz
        buf.putInt(height); // Ysiz
        buf.putInt(0); // XOsiz
        buf.putInt(0); // YOsiz
        buf.putInt(width); // XTsiz
        buf.putInt(height); // YTsiz
        buf.putInt(0); // XTOsiz
        buf.putInt(0); // YTOsiz
        buf.putShort((short) 1); // Csiz
        buf.put((byte) 7); // Ssiz (8-bit unsigned)
        buf.put((byte) 1); // XRsiz
        buf.put((byte) 1); // YRsiz
        buf.putShort((short) 0xFFD9); // EOC
        return buf.array();
    }

    private static byte[] wrapInJp2(byte[] codestream) {
        int jp2cLen = 8 + codestream.length;
        ByteBuffer buf = ByteBuffer.allocate(12 + jp2cLen).order(ByteOrder.BIG_ENDIAN);
        buf.putInt(12);
        buf.putInt(0x6A502020); // "jP  "
        buf.putInt(0x0D0A870A);
        buf.putInt(jp2cLen);
        buf.putInt(0x6A703263); // "jp2c"
        buf.put(codestream);
        return buf.array();
    }

    private static byte[] wrapInTwoCodestreams(byte[] a, byte[] b) {
        int boxA = 8 + a.length;
        int boxB = 8 + b.length;
        ByteBuffer buf = ByteBuffer.allocate(12 + boxA + boxB).order(ByteOrder.BIG_ENDIAN);
        buf.putInt(12);
        buf.putInt(0x6A502020);
        buf.putInt(0x0D0A870A);
        buf.putInt(boxA);
        buf.putInt(0x6A703263);
        buf.put(a);
        buf.putInt(boxB);
        buf.putInt(0x6A703263);
        buf.put(b);
        return buf.array();
    }

    private static byte[] wrapWithFillerBoxesThenTwoCodestreams(int fillers, byte[] a, byte[] b) {
        int fillerLen = 8;
        int total = 12 + fillers * fillerLen + (8 + a.length) + (8 + b.length);
        ByteBuffer buf = ByteBuffer.allocate(total).order(ByteOrder.BIG_ENDIAN);
        buf.putInt(12);
        buf.putInt(0x6A502020);
        buf.putInt(0x0D0A870A);
        for (int i = 0; i < fillers; i++) {
            buf.putInt(fillerLen);
            buf.putInt(0x66726565); // "free"
        }
        buf.putInt(8 + a.length);
        buf.putInt(0x6A703263);
        buf.put(a);
        buf.putInt(8 + b.length);
        buf.putInt(0x6A703263);
        buf.put(b);
        return buf.array();
    }

    private static byte[] minimalJ2kWithComponents(int width, int height, int comps) {
        int lsiz = 38 + 3 * comps;
        ByteBuffer buf = ByteBuffer.allocate(6 + lsiz).order(ByteOrder.BIG_ENDIAN);
        buf.putShort((short) 0xFF4F);
        buf.putShort((short) 0xFF51);
        buf.putShort((short) lsiz);
        buf.putShort((short) 0);
        buf.putInt(width);
        buf.putInt(height);
        buf.putInt(0);
        buf.putInt(0);
        buf.putInt(width);
        buf.putInt(height);
        buf.putInt(0);
        buf.putInt(0);
        buf.putShort((short) comps);
        for (int c = 0; c < comps; c++) {
            buf.put((byte) 7);
            buf.put((byte) 1);
            buf.put((byte) 1);
        }
        buf.putShort((short) 0xFFD9);
        return buf.array();
    }

    private static byte[] minimalJpeg(int width, int height) {
        ByteBuffer buf = ByteBuffer.allocate(17).order(ByteOrder.BIG_ENDIAN);
        buf.putShort((short) 0xFFD8); // SOI
        buf.putShort((short) 0xFFC0); // SOF0
        buf.putShort((short) 11); // length (8 + 3*1)
        buf.put((byte) 8); // precision
        buf.putShort((short) height);
        buf.putShort((short) width);
        buf.put((byte) 1); // components
        buf.put((byte) 1).put((byte) 0x11).put((byte) 0);
        buf.putShort((short) 0xFFD9); // EOI
        return buf.array();
    }
}
