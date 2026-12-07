package stirling.software.jpdfium.doc;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.Path;

import org.apache.pdfbox.Loader;
import org.apache.pdfbox.cos.COSArray;
import org.apache.pdfbox.cos.COSDictionary;
import org.apache.pdfbox.cos.COSInteger;
import org.apache.pdfbox.cos.COSName;
import org.apache.pdfbox.cos.COSStream;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.PDPageContentStream;
import org.apache.pdfbox.pdmodel.common.PDRectangle;
import org.apache.pdfbox.pdmodel.font.PDType0Font;
import org.apache.pdfbox.text.PDFTextStripper;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;
import org.junit.jupiter.api.io.TempDir;

import stirling.software.jpdfium.panama.FontLib;
import stirling.software.jpdfium.panama.QpdfLib;

/** Contract tests for expanding embedded font cmaps with full donor faces. */
@EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
class PdfFontCmapCoverageTest {

    private static final Path DONOR_DIR = Path.of("src/test/resources/fonts");

    @Test
    void expandsSubsetCmapToBasicAlnum(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] input = subsetPdf(temp.resolve("subset.pdf"), false);
        String baseName = embeddedBaseName(input);
        byte[] before = QpdfLib.fontProgram(input, baseName);
        assertNotNull(before, "embedded subset program must be extractable");
        assertFalse(coversAll(before, PdfFontEmbedder.BASIC_ALNUM),
                "fixture must start with missing basic alphanumerics");

        PdfFontEmbedder.Result result =
                PdfFontEmbedder.expandBasicAlnumCoverage(input, DONOR_DIR);

        assertTrue(result.unresolved().isEmpty(), result.unresolved().toString());
        assertTrue(result.embedded().contains(baseName), result.embedded().toString());
        byte[] after = QpdfLib.fontProgram(result.pdf(), baseName);
        assertNotNull(after, "expanded program must be extractable");
        assertTrue(coversAll(after, PdfFontEmbedder.BASIC_ALNUM),
                "expanded cmap must cover all basic alphanumerics");

        assertEquals(textOf(input), textOf(result.pdf()));
        assertEquals(pageCount(input), pageCount(result.pdf()));
    }

    @Test
    void expandsWithExplicitDonorPrograms(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] input = subsetPdf(temp.resolve("explicit-donor.pdf"), false);
        String baseName = embeddedBaseName(input);
        byte[] donor = Files.readAllBytes(DONOR_DIR.resolve("DejaVuSerif.ttf"));

        PdfFontEmbedder.Result result = PdfFontEmbedder.expandBasicAlnumCoverage(
                input, java.util.Map.of(baseName, donor));

        assertTrue(result.unresolved().isEmpty(), result.unresolved().toString());
        assertTrue(result.embedded().contains(baseName), result.embedded().toString());
        assertTrue(coversAll(QpdfLib.fontProgram(result.pdf(), baseName),
                PdfFontEmbedder.BASIC_ALNUM));
        assertEquals(textOf(input), textOf(result.pdf()));
    }

    @Test
    void expandsFullLatinCoverage(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] input = subsetPdf(temp.resolve("latin.pdf"), false);
        String baseName = embeddedBaseName(input);

        PdfFontEmbedder.Result result = PdfFontEmbedder.expandLatinCoverage(input, DONOR_DIR);

        assertTrue(result.unresolved().isEmpty(), result.unresolved().toString());
        assertTrue(result.embedded().contains(baseName), result.embedded().toString());
        byte[] after = QpdfLib.fontProgram(result.pdf(), baseName);
        assertTrue(coversAll(after, PdfFontEmbedder.LATIN_TEXT));
        assertEquals(textOf(input), textOf(result.pdf()));
    }

    @Test
    void expandsSubsetWithCustomCidToGidMap(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] input = subsetPdf(temp.resolve("custom-map.pdf"), true);
        String baseName = embeddedBaseName(input);
        byte[] before = QpdfLib.fontProgram(input, baseName);
        assertFalse(coversAll(before, PdfFontEmbedder.BASIC_ALNUM));

        PdfFontEmbedder.Result result =
                PdfFontEmbedder.expandBasicAlnumCoverage(input, DONOR_DIR);

        assertTrue(result.unresolved().isEmpty(), result.unresolved().toString());
        byte[] after = QpdfLib.fontProgram(result.pdf(), baseName);
        assertTrue(coversAll(after, PdfFontEmbedder.BASIC_ALNUM));
        assertEquals(textOf(input), textOf(result.pdf()));
        assertTrue(hasCidToGidStream(result.pdf()), "custom CID map must be rebuilt as a stream");
    }

    @Test
    void preservesExistingCidWidthsWhenAdvancesDiffer(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] input = subsetPdf(temp.resolve("mismatched-widths.pdf"), false);
        String baseName = embeddedBaseName(input);
        input = doubleCidWidths(input);
        byte[] before = QpdfLib.fontProgram(input, baseName);
        assertFalse(coversAll(before, PdfFontEmbedder.BASIC_ALNUM));

        PdfFontEmbedder.Result result =
                PdfFontEmbedder.expandBasicAlnumCoverage(input, DONOR_DIR);

        assertTrue(result.unresolved().isEmpty(), result.unresolved().toString());
        assertTrue(result.embedded().contains(baseName), result.embedded().toString());
        assertTrue(coversAll(QpdfLib.fontProgram(result.pdf(), baseName),
                PdfFontEmbedder.BASIC_ALNUM));
        assertEquals(textOf(input), textOf(result.pdf()),
                "replacement must preserve the PDF's existing advances");
    }

    @Test
    void leavesAlreadyCoveredFontUntouched(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] input = subsetPdf(temp.resolve("full.pdf"), false, false);
        String baseName = embeddedBaseName(input);
        byte[] program = QpdfLib.fontProgram(input, baseName);
        assumeTrue(coversAll(program, PdfFontEmbedder.BASIC_ALNUM),
                "fixture must embed a full font");

        PdfFontEmbedder.Result result =
                PdfFontEmbedder.expandBasicAlnumCoverage(input, DONOR_DIR);

        assertTrue(result.embedded().isEmpty(), result.embedded().toString());
        assertArrayEquals(input, result.pdf(), "no rewrite when every cmap is already complete");
    }

    private static byte[] subsetPdf(Path target, boolean customCidMap) throws Exception {
        return subsetPdf(target, customCidMap, true);
    }

    private static byte[] subsetPdf(Path target, boolean customCidMap, boolean subset)
            throws Exception {
        byte[] pdf;
        try (PDDocument doc = new PDDocument();
                InputStream fontStream = Files.newInputStream(DONOR_DIR.resolve("DejaVuSerif.ttf"))) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            doc.addPage(page);
            PDType0Font font = PDType0Font.load(doc, fontStream, subset);
            try (PDPageContentStream cs = new PDPageContentStream(doc, page)) {
                cs.beginText();
                cs.setFont(font, 12);
                cs.newLineAtOffset(72, 700);
                cs.showText("ABC abc 123");
                cs.endText();
            }
            if (customCidMap) {
                forceIdentityCidMapStream(page, font);
            }
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            doc.save(out);
            pdf = out.toByteArray();
        }
        Files.write(target, pdf);
        return pdf;
    }

    private static void forceIdentityCidMapStream(PDPage page, PDType0Font font) throws Exception {
        COSDictionary fontDict = font.getCOSObject();
        COSArray descendants =
                (COSArray) fontDict.getDictionaryObject(COSName.DESCENDANT_FONTS);
        COSDictionary descendant = (COSDictionary) descendants.getObject(0);
        byte[] map = new byte[2 * 65536];
        for (int cid = 0; cid < 65536; cid++) {
            map[2 * cid] = (byte) (cid >>> 8);
            map[2 * cid + 1] = (byte) cid;
        }
        COSStream stream = new COSStream();
        try (OutputStream out = stream.createOutputStream()) {
            out.write(map);
        }
        descendant.setItem(COSName.CID_TO_GID_MAP, stream);
    }

    private static byte[] doubleCidWidths(byte[] pdf) throws Exception {
        try (PDDocument doc = Loader.loadPDF(pdf)) {
            for (PDPage page : doc.getPages()) {
                for (COSName name : page.getResources().getFontNames()) {
                    COSDictionary font = page.getResources().getFont(name).getCOSObject();
                    COSArray descendants =
                            (COSArray) font.getDictionaryObject(COSName.DESCENDANT_FONTS);
                    if (descendants == null) continue;
                    COSDictionary descendant = (COSDictionary) descendants.getObject(0);
                    COSArray widths = (COSArray) descendant.getDictionaryObject(COSName.W);
                    if (widths == null) continue;
                    for (int i = 0; i < widths.size(); i++) {
                        if (!(widths.getObject(i) instanceof COSArray inner)) continue;
                        for (int j = 0; j < inner.size(); j++) {
                            if (inner.getObject(j) instanceof COSInteger value) {
                                inner.set(j, COSInteger.get(value.longValue() * 2));
                            }
                        }
                    }
                    ByteArrayOutputStream out = new ByteArrayOutputStream();
                    doc.save(out);
                    return out.toByteArray();
                }
            }
        }
        return pdf;
    }

    private static String embeddedBaseName(byte[] pdf) {
        for (PdfFontAuditor.FontResource resource :
                PdfFontAuditor.inspectInventory(pdf).allResources()) {
            if (resource.embedded() && !"Type3".equalsIgnoreCase(resource.subtype())) {
                return resource.baseName();
            }
        }
        throw new AssertionError("no embedded font in fixture");
    }

    private static boolean coversAll(byte[] font, java.util.Set<Integer> codepoints) {
        int[] cps = codepoints.stream().mapToInt(Integer::intValue).toArray();
        boolean[] covered = FontLib.coversText(font, cps);
        for (boolean value : covered) {
            if (!value) return false;
        }
        return true;
    }

    private static String textOf(byte[] pdf) throws Exception {
        try (PDDocument doc = Loader.loadPDF(pdf)) {
            return new PDFTextStripper().getText(doc).trim();
        }
    }

    private static int pageCount(byte[] pdf) throws Exception {
        try (PDDocument doc = Loader.loadPDF(pdf)) {
            return doc.getNumberOfPages();
        }
    }

    private static boolean hasCidToGidStream(byte[] pdf) throws Exception {
        try (PDDocument doc = Loader.loadPDF(pdf)) {
            COSDictionary resources = doc.getPage(0).getResources().getCOSObject();
            COSDictionary fonts =
                    (COSDictionary) resources.getDictionaryObject(COSName.FONT);
            COSDictionary font =
                    (COSDictionary) fonts.getDictionaryObject(COSName.getPDFName("F1"));
            COSArray descendants =
                    (COSArray) font.getDictionaryObject(COSName.DESCENDANT_FONTS);
            COSDictionary descendant = (COSDictionary) descendants.getObject(0);
            return descendant.getDictionaryObject(COSName.CID_TO_GID_MAP) instanceof COSStream;
        }
    }
}
