package stirling.software.jpdfium.doc;

import org.apache.pdfbox.Loader;
import org.apache.pdfbox.cos.COSArray;
import org.apache.pdfbox.cos.COSDictionary;
import org.apache.pdfbox.cos.COSName;
import org.apache.pdfbox.cos.COSObject;
import org.apache.pdfbox.cos.COSStream;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.PDPageContentStream;
import org.apache.pdfbox.pdmodel.PDResources;
import org.apache.pdfbox.pdmodel.font.PDFont;
import org.apache.pdfbox.pdmodel.font.PDType0Font;
import org.apache.pdfbox.pdmodel.font.PDTrueTypeFont;
import org.apache.pdfbox.pdmodel.font.encoding.WinAnsiEncoding;
import org.apache.pdfbox.pdmodel.interactive.form.PDAcroForm;
import org.apache.pdfbox.text.PDFTextStripper;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;
import org.junit.jupiter.api.io.TempDir;

import java.awt.image.BufferedImage;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;

import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.panama.QpdfLib;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

@EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
class PdfCompressorTest {

    private static Path minimalPdf() throws Exception {
        URL url = PdfCompressorTest.class.getResource("/pdfs/general/minimal.pdf");
        assertNotNull(url, "minimal.pdf test resource missing");
        return Path.of(url.toURI());
    }

    /** PDF with a fully embedded LiberationSans program and one text run. */
    private static Path fullFontPdf(Path temp) throws Exception {
        Path src = temp.resolve("full-font.pdf");
        try (InputStream font = PdfCompressorTest.class.getResourceAsStream(
                        "/org/apache/pdfbox/resources/ttf/LiberationSans-Regular.ttf");
                PDDocument pdf = new PDDocument()) {
            assertNotNull(font, "PDFBox no longer bundles LiberationSans");
            PDPage page = new PDPage();
            pdf.addPage(page);
            PDType0Font typeface = PDType0Font.load(pdf, font, false);
            try (PDPageContentStream content = new PDPageContentStream(pdf, page)) {
                content.beginText();
                content.setFont(typeface, 24);
                content.newLineAtOffset(72, 700);
                content.showText("Hello World");
                content.endText();
            }
            pdf.save(src.toFile());
        }
        return src;
    }


    /** Full embedded program relabelled as a producer subset, so it has removable glyphs. */
    private static Path taggedFullFontPdf(Path temp) throws Exception {
        Path tagged = temp.resolve("tagged-full-font.pdf");
        try (PDDocument pdf = Loader.loadPDF(fullFontPdf(temp).toFile())) {
            for (COSObject object : pdf.getDocument().getObjectsByType(COSName.FONT)) {
                if (!(object.getObject() instanceof COSDictionary font)) continue;
                COSDictionary target = font;
                if (font.getDictionaryObject(COSName.DESCENDANT_FONTS) instanceof COSArray kids
                        && kids.size() > 0
                        && kids.getObject(0) instanceof COSDictionary kid) {
                    target = kid;
                }
                COSName base = target.getCOSName(COSName.BASE_FONT);
                if (base == null || base.getName().startsWith("ABCDEF+")) continue;
                COSName taggedName = COSName.getPDFName("ABCDEF+" + base.getName());
                target.setItem(COSName.BASE_FONT, taggedName);
                font.setItem(COSName.BASE_FONT, taggedName);
                COSDictionary descriptor = target.getCOSDictionary(COSName.FONT_DESC);
                if (descriptor != null) descriptor.setItem(COSName.FONT_NAME, taggedName);
            }
            pdf.save(tagged.toFile());
        }
        return tagged;
    }

    private static BufferedImage render(byte[] pdf, int pageIndex) throws Exception {
        try (PdfDocument doc = PdfDocument.open(pdf); PdfPage page = doc.page(pageIndex)) {
            return page.renderImage(72);
        }
    }

    private static int differingPixels(BufferedImage a, BufferedImage b) {
        assertEquals(a.getWidth(), b.getWidth(), "render width");
        assertEquals(a.getHeight(), b.getHeight(), "render height");
        int diff = 0;
        for (int y = 0; y < a.getHeight(); y++) {
            for (int x = 0; x < a.getWidth(); x++) {
                if (a.getRGB(x, y) != b.getRGB(x, y)) diff++;
            }
        }
        return diff;
    }

    private static int nonWhitePixels(BufferedImage a) {
        int count = 0;
        for (int y = 0; y < a.getHeight(); y++) {
            for (int x = 0; x < a.getWidth(); x++) {
                if ((a.getRGB(x, y) & 0x00FFFFFF) != 0x00FFFFFF) count++;
            }
        }
        return count;
    }

    /**
     * Type0 (Identity-H, fully embedded LiberationSans) page whose /Contents is
     * an ARRAY of two streams with the seam inside a literal string:
     * stream 1 ends with "(\000" and stream 2 opens with "\000e) Tj ET".
     * PDFium's renderer joins a /Contents array by inserting one space after
     * each stream (CPDF_ContentParser), so the rendered string is bytes
     * {0x00, 0x20, 0x00, 0x65} and, with CIDToGIDMap /Identity, the drawn
     * GIDs are 32 ('=') and 101. A CID scanner that joins the array with '\n'
     * instead predicts {0x00, 0x0A, 0x00, 0x65} - GID 10 (''') - and would
     * build a subset that drops the drawn glyph 32.
     */
    private static Path contentSeamType0Pdf(Path temp) throws Exception {
        Path src = temp.resolve("type0-content-seam.pdf");
        try (InputStream font = PdfCompressorTest.class.getResourceAsStream(
                        "/org/apache/pdfbox/resources/ttf/LiberationSans-Regular.ttf");
                PDDocument pdf = new PDDocument()) {
            assertNotNull(font, "PDFBox no longer bundles LiberationSans");
            PDPage page = new PDPage();
            pdf.addPage(page);
            PDType0Font typeface = PDType0Font.load(pdf, font, false);
            if (typeface.getCOSObject().getDictionaryObject(COSName.DESCENDANT_FONTS)
                            instanceof COSArray kids
                    && kids.getObject(0) instanceof COSDictionary kid) {
                kid.setItem(COSName.getPDFName("CIDToGIDMap"), COSName.IDENTITY);
            }
            PDResources resources = new PDResources();
            resources.put(COSName.getPDFName("F1"), typeface);
            page.setResources(resources);
            COSStream first = pdf.getDocument().createCOSStream();
            try (OutputStream out = first.createOutputStream()) {
                out.write("BT /F1 24 Tf 72 700 Td (\\000"
                        .getBytes(StandardCharsets.US_ASCII));
            }
            COSStream second = pdf.getDocument().createCOSStream();
            try (OutputStream out = second.createOutputStream()) {
                out.write("\\000e) Tj ET".getBytes(StandardCharsets.US_ASCII));
            }
            COSArray contents = new COSArray();
            contents.add(first);
            contents.add(second);
            page.getCOSObject().setItem(COSName.CONTENTS, contents);
            pdf.save(src.toFile());
        }
        return src;
    }

    @Test
    void compressSubsetType0FontAcrossContentArraySeam(@TempDir Path temp) throws Exception {
        assumeTrue(QpdfLib.isSubsetFontsSupported(), "native font subsetting unavailable");
        Path src = contentSeamType0Pdf(temp);
        BufferedImage before = render(Files.readAllBytes(src), 0);
        assertTrue(nonWhitePixels(before) > 10,
                "fixture must draw visible text through the seam");

        try (PdfDocument doc = PdfDocument.open(src)) {
            PdfCompressor.CompressResultWithBytes out = PdfCompressor.compress(
                    doc, CompressOptions.builder().preset(CompressPreset.WEB).subsetFonts(true)
                            .build());

            assertTrue(out.result().actions().contains("Subsetted 1 embedded font(s)"),
                    "expected one subsetted font, actions=" + out.result().actions());
            int diff = differingPixels(before, render(out.bytes(), 0));
            assertEquals(0, diff,
                    "rendering must survive subsetting of a /Contents array seam: the CID "
                            + "scanner must join streams with the same byte PDFium's renderer "
                            + "inserts (a space, not a newline)");
        }
    }

    @Test
    void compressReportsNonZeroOriginalSize() throws Exception {
        Path src = minimalPdf();
        // For a file-backed document, originalSize is the on-disk size, which
        // avoids a full serialization just to measure the input.
        long expectedOriginal = Files.size(src);
        try (PdfDocument doc = PdfDocument.open(src)) {
            PdfCompressor.CompressResultWithBytes out = PdfCompressor.compress(
                    doc, CompressOptions.builder().build());

            assertEquals(expectedOriginal, out.result().originalSize(),
                    "originalSize must equal Files.size() of the source file");
            assertTrue(out.bytes() != null && out.bytes().length > 0,
                    "compressed bytes must be present");
        }
    }

    @Test
    void compressSubsetsFullEmbeddedTrueTypeFont(@TempDir Path temp) throws Exception {
        assumeTrue(QpdfLib.isSubsetFontsSupported(), "native font subsetting unavailable");
        Path src = fullFontPdf(temp);
        long originalSize = Files.size(src);
        BufferedImage before = render(Files.readAllBytes(src), 0);

        try (PdfDocument doc = PdfDocument.open(src)) {
            PdfCompressor.CompressResultWithBytes out = PdfCompressor.compress(
                    doc, CompressOptions.builder().preset(CompressPreset.WEB).subsetFonts(true).build());

            assertTrue(out.result().actions().contains("Subsetted 1 embedded font(s)"),
                    "expected one subsetted font, actions=" + out.result().actions());
            assertTrue(out.bytes().length < originalSize / 2,
                    "subset output should be less than half the full-font source: "
                            + out.bytes().length + " vs " + originalSize);
            try (PDDocument reopened = Loader.loadPDF(out.bytes())) {
                assertEquals("Hello World", new PDFTextStripper().getText(reopened).strip(),
                        "subset font must still render the original text");
            }

            int diff = differingPixels(before, render(out.bytes(), 0));
            assertEquals(0, diff,
                    "rendering before and after font subsetting must match identically");
        }
    }

    private static Path simpleTrueTypePdf(Path temp) throws Exception {
        Path src = temp.resolve("simple-font.pdf");
        try (InputStream font = PdfCompressorTest.class.getResourceAsStream(
                        "/org/apache/pdfbox/resources/ttf/LiberationSans-Regular.ttf");
                PDDocument pdf = new PDDocument()) {
            assertNotNull(font, "PDFBox no longer bundles LiberationSans");
            PDPage page = new PDPage();
            pdf.addPage(page);
            PDTrueTypeFont typeface = PDTrueTypeFont.load(
                    pdf, font, WinAnsiEncoding.INSTANCE);
            try (PDPageContentStream content = new PDPageContentStream(pdf, page)) {
                content.beginText();
                content.setFont(typeface, 24);
                content.newLineAtOffset(72, 700);
                content.showText("Hello World");
                content.endText();
            }
            pdf.save(src.toFile());
        }
        return src;
    }

    @Test
    void compressSubsetsSimpleTrueTypeFont(@TempDir Path temp) throws Exception {
        assumeTrue(QpdfLib.isSubsetFontsSupported(), "native font subsetting unavailable");
        Path src = simpleTrueTypePdf(temp);
        long originalSize = Files.size(src);
        BufferedImage before = render(Files.readAllBytes(src), 0);

        try (PdfDocument doc = PdfDocument.open(src)) {
            PdfCompressor.CompressResultWithBytes out = PdfCompressor.compress(doc,
                    CompressOptions.builder().preset(CompressPreset.WEB).subsetFonts(true).build());
            assertTrue(out.result().actions().contains("Subsetted 1 embedded font(s)"),
                    "expected one subsetted simple font, actions=" + out.result().actions());
            assertTrue(out.bytes().length < originalSize / 2,
                    "simple subset output should be less than half the source: "
                            + out.bytes().length + " vs " + originalSize);
            assertTrue(out.bytes().length < originalSize / 10,
                    "compact simple subsets should approach service output, not retain "
                            + "every glyph slot: " + out.bytes().length + " vs " + originalSize);
            try (PDDocument reopened = Loader.loadPDF(out.bytes())) {
                assertEquals("Hello World", new PDFTextStripper().getText(reopened).strip(),
                        "the simple subset must keep the original text");
            }
            assertEquals(0, differingPixels(before, render(out.bytes(), 0)),
                    "simple subsetting must render identically");
        }
    }

    @Test
    void losslessPresetDoesNotSubsetFonts(@TempDir Path temp) throws Exception {
        assumeTrue(QpdfLib.isSubsetFontsSupported(), "native font subsetting unavailable");
        assertFalse(CompressPreset.LOSSLESS.subsetFonts(),
                "LOSSLESS preserves content exactly and must not subset fonts");
        Path src = fullFontPdf(temp);

        try (PdfDocument doc = PdfDocument.open(src)) {
            PdfCompressor.CompressResultWithBytes out = PdfCompressor.compress(
                    doc, CompressOptions.builder().preset(CompressPreset.LOSSLESS).build());
            assertFalse(out.result().actions().stream().anyMatch(a -> a.contains("Subsetted")),
                    "LOSSLESS preset must not subset fonts (PreservationMode.EXACT contract)");
        }
    }

    @Test
    void defaultAndWebPresetDoNotSubsetFonts(@TempDir Path temp) throws Exception {
        assumeTrue(QpdfLib.isSubsetFontsSupported(), "native font subsetting unavailable");
        assertFalse(CompressOptions.builder().build().subsetFonts(),
                "font subsetting must be opt-in");
        assertFalse(CompressPreset.WEB.subsetFonts(),
                "WEB preserves the caller's fonts unless subsetting is requested");
        Path src = fullFontPdf(temp);

        for (CompressOptions options : new CompressOptions[] {
                CompressOptions.builder().build(),
                CompressOptions.builder().preset(CompressPreset.WEB).build()}) {
            try (PdfDocument doc = PdfDocument.open(src)) {
                PdfCompressor.CompressResultWithBytes out =
                        PdfCompressor.compress(doc, options);
                assertFalse(
                        out.result().actions().stream().anyMatch(a -> a.contains("Subsetted")),
                        "default compression must not rewrite fonts: " + out.result().actions());
            }
        }
    }

    @Test
    void explicitSubsetFontsFalseDisablesPass(@TempDir Path temp) throws Exception {
        assumeTrue(QpdfLib.isSubsetFontsSupported(), "native font subsetting unavailable");
        Path src = fullFontPdf(temp);

        try (PdfDocument doc = PdfDocument.open(src)) {
            PdfCompressor.CompressResultWithBytes out = PdfCompressor.compress(
                    doc, CompressOptions.builder().preset(CompressPreset.WEB).subsetFonts(false).build());
            assertFalse(out.result().actions().stream().anyMatch(a -> a.contains("Subsetted")),
                    "subsetFonts(false) must disable the subsetting pass");
        }
    }

    private static long presetBytes(PdfDocument doc, CompressPreset preset, boolean subset)
            throws Exception {
        return PdfCompressor.compress(doc, CompressOptions.builder().preset(preset)
                .subsetFonts(subset).build()).bytes().length;
    }

    @Test
    void compressToTargetSizeStopsAtTheFirstPresetThatFits(@TempDir Path temp) throws Exception {
        assumeTrue(QpdfLib.isSubsetFontsSupported(), "native font subsetting unavailable");
        Path src = fullFontPdf(temp);

        try (PdfDocument doc = PdfDocument.open(src)) {
            long lossless = presetBytes(doc, CompressPreset.LOSSLESS, false);
            byte[] out = PdfCompressor.compressToTargetSize(doc, lossless);
            assertEquals(lossless, out.length,
                    "a target the first rung already meets must return exactly that rung's "
                            + "result instead of walking the whole ladder");
        }
    }

    @Test
    void compressToTargetSizeReturnsTheBestAttemptWhenTargetIsUnreachable(
            @TempDir Path temp) throws Exception {
        assumeTrue(QpdfLib.isSubsetFontsSupported(), "native font subsetting unavailable");
        Path src = fullFontPdf(temp);

        try (PdfDocument doc = PdfDocument.open(src)) {
            long maximum = presetBytes(doc, CompressPreset.MAXIMUM, true);
            byte[] out = PdfCompressor.compressToTargetSize(doc, 1L);
            assertEquals(maximum, out.length,
                    "an unreachable target must return the smallest result the ladder "
                            + "achieves, not null or the largest");
            try (PDDocument reopened = Loader.loadPDF(out)) {
                assertEquals(1, reopened.getNumberOfPages(),
                        "the best attempt must still be a valid one-page PDF");
            }
        }
    }

    @Test
    void compressToTargetSizeHonorsAMidLadderTarget(@TempDir Path temp) throws Exception {
        assumeTrue(QpdfLib.isSubsetFontsSupported(), "native font subsetting unavailable");
        Path src = fullFontPdf(temp);

        try (PdfDocument doc = PdfDocument.open(src)) {
            long lossless = presetBytes(doc, CompressPreset.LOSSLESS, false);
            long maximum = presetBytes(doc, CompressPreset.MAXIMUM, true);
            assertTrue(maximum < lossless,
                    "fixture must shrink across the ladder: " + maximum + " vs " + lossless);
            long mid = maximum + (lossless - maximum) / 2;
            byte[] out = PdfCompressor.compressToTargetSize(doc, mid);
            assertTrue(out.length <= mid || out.length == maximum,
                    "a mid-ladder target must be met or fall back to the best attempt: "
                            + out.length + " vs target " + mid);
            try (PdfDocument check = PdfDocument.open(out)) {
                assertEquals(1, check.pageCount(), "result must stay a valid document");
            }
        }
    }

    @Test
    void compressKeepsAcroFormDefaultResourceFontWhole(@TempDir Path temp) throws Exception {
        Path src = temp.resolve("form-font.pdf");
        try (InputStream font = PdfCompressorTest.class.getResourceAsStream(
                        "/org/apache/pdfbox/resources/ttf/LiberationSans-Regular.ttf");
                PDDocument pdf = new PDDocument()) {
            assertNotNull(font, "PDFBox no longer bundles LiberationSans");
            PDPage page = new PDPage();
            pdf.addPage(page);
            PDType0Font typeface = PDType0Font.load(pdf, font, false);
            try (PDPageContentStream content = new PDPageContentStream(pdf, page)) {
                content.beginText();
                content.setFont(typeface, 24);
                content.newLineAtOffset(72, 700);
                content.showText("Hello World");
                content.endText();
            }
            // Form fields type with /DR fonts, so they need every glyph, not just the drawn ones.
            PDAcroForm form = new PDAcroForm(pdf);
            PDResources dr = new PDResources();
            dr.put(COSName.getPDFName("LibSans"), typeface);
            form.setDefaultResources(dr);
            pdf.getDocumentCatalog().setAcroForm(form);
            pdf.save(src.toFile());
        }

        try (PdfDocument doc = PdfDocument.open(src)) {
            PdfCompressor.CompressResultWithBytes out = PdfCompressor.compress(
                    doc, CompressOptions.builder().preset(CompressPreset.LOSSLESS).build());

            assertFalse(out.result().actions().stream().anyMatch(a -> a.startsWith("Subsetted")),
                    "AcroForm /DR font must not be subset, actions=" + out.result().actions());
            try (PDDocument reopened = Loader.loadPDF(out.bytes())) {
                PDResources resources = reopened.getPage(0).getResources();
                PDFont kept = resources.getFont(resources.getFontNames().iterator().next());
                assertFalse(kept.getName().matches("^[A-Z]{6}\\+.*"),
                        "form font must keep its untagged full program: " + kept.getName());
            }
        }
    }

    @Test
    void taggedFontSubsettingIsStrictlyOptIn(@TempDir Path temp) throws Exception {
        assumeTrue(QpdfLib.isSubsetFontsSupported(), "native font subsetting unavailable");
        assertFalse(CompressOptions.builder().build().reSubsetTaggedFonts(),
                "tagged font re-subsetting must default to false");
        Path src = taggedFullFontPdf(temp);
        long fullSize = Files.size(src);
        BufferedImage before = render(Files.readAllBytes(src), 0);

        try (PdfDocument doc = PdfDocument.open(src)) {
            PdfCompressor.CompressResultWithBytes out = PdfCompressor.compress(
                    doc, CompressOptions.builder().preset(CompressPreset.WEB).subsetFonts(true).build());
            assertFalse(out.result().actions().stream().anyMatch(a -> a.contains("Subsetted")),
                    "a tagged font must not be re-subsetted by default");
        }

        try (PdfDocument doc = PdfDocument.open(src)) {
            PdfCompressor.CompressResultWithBytes out = PdfCompressor.compress(
                    doc, CompressOptions.builder().preset(CompressPreset.WEB)
                            .subsetFonts(true).reSubsetTaggedFonts(true).build());
            assertTrue(out.result().actions().contains("Subsetted 1 embedded font(s)"),
                    "opt-in must re-subset the tagged full program, actions=" + out.result().actions());
            assertTrue(out.bytes().length < fullSize / 2,
                    "re-subsetting must shrink the full program: " + out.bytes().length
                            + " vs " + fullSize);
            try (PDDocument reopened = Loader.loadPDF(out.bytes())) {
                assertEquals("Hello World", new PDFTextStripper().getText(reopened).strip(),
                        "re-subset font must keep the original text");
            }
            assertEquals(0, differingPixels(before, render(out.bytes(), 0)),
                    "re-subset font must render identically");
        }
    }
}
