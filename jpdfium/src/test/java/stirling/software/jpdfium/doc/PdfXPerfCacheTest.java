package stirling.software.jpdfium.doc;

import org.junit.jupiter.api.Test;

import java.awt.color.ColorSpace;
import java.awt.color.ICC_Profile;
import java.io.InputStream;

import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.panama.NativeRuntime;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

class PdfXPerfCacheTest {

    @Test
    void iccLutCacheHitMatchesCacheMissBitForBit() {
        byte[] profile = PdfIccProfiles.compactCmyk();
        // Fill the bounded cache with other profiles so the target is a guaranteed miss.
        for (int i = 1; i <= IccCmykTransform.MAX_CACHED_LUTS; i++) {
            new IccCmykTransform(variantProfile(profile, i));
        }

        IccCmykTransform first = new IccCmykTransform(profile.clone());
        byte[] firstLut = first.lutBytes();
        IccCmykTransform second = new IccCmykTransform(profile.clone());
        assertArrayEquals(firstLut, second.lutBytes());

        int[] firstOut = new int[4];
        int[] secondOut = new int[4];
        for (int grey = 0; grey < 256; grey++) {
            first.toCmyk(grey, grey, grey, firstOut);
            second.toCmyk(grey, grey, grey, secondOut);
            assertArrayEquals(firstOut, secondOut, "neutral grey " + grey);
        }
        int[][] colors = {
            {12, 130, 240}, {255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {7, 89, 201}
        };
        for (int[] color : colors) {
            first.toCmyk(color[0], color[1], color[2], firstOut);
            second.toCmyk(color[0], color[1], color[2], secondOut);
            assertArrayEquals(firstOut, secondOut, "rgb " + color[0] + "," + color[1] + ","
                    + color[2]);
        }
        float[][] components = {
            {0f, 0f, 0f, 1f}, {0.1f, 0.2f, 0.3f, 0.4f}, {0.5f, 0.25f, 0.75f, 0.05f}
        };
        for (float[] component : components) {
            first.toCmykFromIcc(profile, component, firstOut);
            second.toCmykFromIcc(profile, component, secondOut);
            assertArrayEquals(firstOut, secondOut);
        }
    }

    @Test
    void iccLutCacheIsBoundedAndRejectsInvalidProfiles() {
        byte[] profile = PdfIccProfiles.compactCmyk();
        for (int i = 1; i <= IccCmykTransform.MAX_CACHED_LUTS * 3; i++) {
            new IccCmykTransform(variantProfile(profile, i));
        }
        assertTrue(IccCmykTransform.cachedLutCount() > 0);
        assertTrue(IccCmykTransform.cachedLutCount() <= IccCmykTransform.MAX_CACHED_LUTS);
        assertTrue(IccCmykTransform.cachedLutBytes() <= IccCmykTransform.MAX_CACHED_BYTES);

        assertThrows(JPDFiumException.class, () -> new IccCmykTransform(null));
        assertThrows(JPDFiumException.class, () -> new IccCmykTransform(new byte[8]));
        byte[] badSignature = profile.clone();
        badSignature[36] = 'X';
        assertThrows(JPDFiumException.class, () -> new IccCmykTransform(badSignature));
        assertThrows(JPDFiumException.class, () -> new IccCmykTransform(badSignature));

        byte[] rgbProfile = ICC_Profile.getInstance(ColorSpace.CS_sRGB).getData();
        JPDFiumException error = assertThrows(
                JPDFiumException.class, () -> new IccCmykTransform(rgbProfile));
        assertTrue(error.getMessage().contains("not a CMYK profile"), error.getMessage());
    }

    @Test
    void hasFontExtensionMatchesPattern() {
        String[] names = {
            "font.ttf",
            "font.otf",
            "font.ttc",
            "font.otc",
            "font.pfb",
            "font.pfa",
            "font.t1",
            "font.TTF",
            "font.ttf.bak",
            "font",
            ".ttf",
            "font.tt",
            "font.t",
            "font.ttc\n",
            "font..ttf",
            "font.tiff",
            "font\n.ttf"
        };
        for (String name : names) {
            assertEquals(
                    PdfFontEmbedder.PATTERN.matcher(name).matches(),
                    PdfFontEmbedder.hasFontExtension(name),
                    name);
        }
    }

    @Test
    void embedMissingWithNoUnembeddedFontsReturnsInputUnchanged() throws Exception {
        assumeTrue(NativeRuntime.isFull(), "real native bridge unavailable");
        byte[] pdf;
        try (InputStream in = PdfXPerfCacheTest.class.getResourceAsStream(
                "/pdfs/general/mozilla_tracemonkey.pdf")) {
            assertNotNull(in, "mozilla_tracemonkey.pdf test resource is missing");
            pdf = in.readAllBytes();
        }
        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(pdf);
        assertArrayEquals(pdf, result.pdf());
        assertTrue(result.embedded().isEmpty());
        assertTrue(result.unresolved().isEmpty());
        assertTrue(result.statuses().isEmpty());
    }

    private static byte[] variantProfile(byte[] profile, int marker) {
        byte[] variant = profile.clone();
        variant[84] = (byte) (variant[84] ^ marker);
        return variant;
    }
}
