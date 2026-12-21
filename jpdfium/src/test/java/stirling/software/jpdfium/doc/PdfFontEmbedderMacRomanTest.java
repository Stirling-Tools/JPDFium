package stirling.software.jpdfium.doc;

import java.nio.charset.Charset;

import org.junit.jupiter.api.Test;

import static org.junit.jupiter.api.Assertions.assertEquals;

/** Pins the hand-written x-MacRoman decoder so removing -H:+AddAllCharsets stays safe. */
class PdfFontEmbedderMacRomanTest {

    @Test
    void decodesEveryByteLikeJdkMacRoman() {
        byte[] all = new byte[256];
        for (int i = 0; i < all.length; i++) all[i] = (byte) i;
        assertEquals(
                new String(all, Charset.forName("x-MacRoman")),
                PdfFontEmbedder.decodeMacRoman(all));
    }
}
