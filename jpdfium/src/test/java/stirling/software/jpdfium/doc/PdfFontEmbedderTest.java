package stirling.software.jpdfium.doc;

import java.io.ByteArrayInputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;

import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.fonts.FontNormalizer;
import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.panama.QpdfLib;

import org.apache.fontbox.ttf.TTFParser;
import org.apache.fontbox.ttf.TrueTypeFont;
import org.apache.pdfbox.Loader;
import org.apache.pdfbox.cos.COSArray;
import org.apache.pdfbox.cos.COSBase;
import org.apache.pdfbox.cos.COSDictionary;
import org.apache.pdfbox.cos.COSFloat;
import org.apache.pdfbox.cos.COSInteger;
import org.apache.pdfbox.cos.COSName;
import org.apache.pdfbox.cos.COSStream;
import org.apache.pdfbox.io.RandomAccessReadBuffer;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.graphics.form.PDFormXObject;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.PDPageContentStream;
import org.apache.pdfbox.pdmodel.PDResources;
import org.apache.pdfbox.pdmodel.common.PDRectangle;
import org.apache.pdfbox.pdmodel.common.PDStream;
import org.apache.pdfbox.pdmodel.font.PDFont;
import org.apache.pdfbox.pdmodel.font.PDType1Font;
import org.apache.pdfbox.pdmodel.font.Standard14Fonts;
import org.apache.pdfbox.text.PDFTextStripper;
import stirling.software.jpdfium.panama.FontLib;
import org.apache.pdfbox.pdmodel.interactive.form.PDAcroForm;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;
import org.junit.jupiter.api.io.TempDir;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotEquals;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

/** Contract tests for qpdf-backed exact font-stream replacement. */
@EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
class PdfFontEmbedderTest {

    @Test
    void fileBackedEmbeddingWritesEmbeddedFontToOutput(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        Path input = helveticaPage(temp.resolve("input.pdf"));
        Path output = temp.resolve("output.pdf");

        PdfFontEmbedder.FileResult result =
                PdfFontEmbedder.embedMissingTo(input, output, liberationSansDir(temp));

        assertEquals(List.of("Helvetica"), result.embedded());
        assertTrue(firstFontEmbedded(output), "file-backed output font must be embedded");
    }

    @Test
    void fileBackedEmbeddingRewritesInPlace(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        Path pdf = helveticaPage(temp.resolve("input.pdf"));

        PdfFontEmbedder.FileResult result =
                PdfFontEmbedder.embedMissingTo(pdf, pdf, liberationSansDir(temp));

        assertEquals(List.of("Helvetica"), result.embedded());
        assertTrue(firstFontEmbedded(pdf), "in-place output font must be embedded");
    }

    @Test
    void indexesFontFilesWithUpperCaseExtensions(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        Path input = helveticaPage(temp.resolve("input.pdf"));
        Path dir = Files.createDirectories(temp.resolve("upper-fonts"));
        try (InputStream font = PDDocument.class.getResourceAsStream(
                "/org/apache/pdfbox/resources/ttf/LiberationSans-Regular.ttf")) {
            assertNotNull(font, "PDFBox no longer bundles LiberationSans");
            // The directory scan must be case-insensitive: a mixed-case or
            // upper-case extension indexes the file exactly like .ttf.
            Files.copy(font, dir.resolve("LiberationSans-Regular.TTF"));
        }

        PdfFontEmbedder.FileResult result =
                PdfFontEmbedder.embedMissingTo(input, temp.resolve("output.pdf"), dir);

        assertEquals(List.of("Helvetica"), result.embedded(),
                "FONT.TTF must be indexed like font.ttf");
        assertTrue(firstFontEmbedded(temp.resolve("output.pdf")),
                "upper-case extension font must be embedded");
    }

    @Test
    void embedsJapan1RksjCidFontWithAUnicodeFallback() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        var url = getClass().getResource("/pdfs/general/90ms_rksj_h_sample.pdf");
        assertNotNull(url, "90ms-RKSJ-H fixture missing");
        byte[] input = Files.readAllBytes(Path.of(url.toURI()));

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input);

        assertTrue(result.embedded().contains("HeiseiMin-W3"),
                "predefined-CMap CID font must embed, got " + result);
        try (PDDocument doc = Loader.loadPDF(result.pdf())) {
            String text = new PDFTextStripper().getText(doc);
            assertTrue(text.contains("日本語テスト"),
                    "the embedded fallback must preserve Japanese text, got: " + text);
        }
        try (PdfDocument doc =
                        PdfDocument.open(result.pdf());
                PdfPage page = doc.page(0)) {
            assertTrue(page.extractText().contains("日本語テスト"),
                    "PDFium must extract Japanese after embedding, got: " + page.extractText());
        }
    }

    @Test
    void embedsJapan1ProportionalRksjCidFont() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        var url = getClass().getResource("/pdfs/general/90ms_rksj_h_sample.pdf");
        assertNotNull(url, "90ms-RKSJ-H fixture missing");
        byte[] input = Files.readAllBytes(Path.of(url.toURI()));
        byte[] proportional = withCidEncoding(input, "90ms-RKSJ-H", "90msp-RKSJ-H");

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(proportional);

        assertTrue(result.embedded().contains("HeiseiMin-W3"),
                "the proportional predefined CMap must embed, got " + result);
        try (PDDocument doc = Loader.loadPDF(result.pdf())) {
            assertTrue(new PDFTextStripper().getText(doc).contains("日本語テスト"),
                    "90msp-RKSJ-H must preserve Japanese text");
        }

        byte[] ascii = withPageContent(proportional,
                "BT /F1 14 Tf 72 700 Td (A) Tj ET");
        PdfFontEmbedder.Result asciiResult = PdfFontEmbedder.embedMissing(ascii);
        try (PDDocument doc = Loader.loadPDF(asciiResult.pdf())) {
            assertEquals("A", new PDFTextStripper().getText(doc).strip(),
                    "90msp-RKSJ-H ASCII must map through CID 34");
            COSDictionary font = doc.getPage(0).getResources()
                    .getFont(COSName.getPDFName("F1")).getCOSObject();
            COSArray descendants = (COSArray) font.getDictionaryObject(COSName.DESCENDANT_FONTS);
            COSDictionary descendant = (COSDictionary) descendants.getObject(0);
            COSBase mapping = descendant.getDictionaryObject(COSName.CID_TO_GID_MAP);
            assertTrue(mapping instanceof COSStream, "ASCII mapping needs a CIDToGIDMap stream");
            byte[] bytes;
            try (var in = ((COSStream) mapping).createInputStream()) {
                bytes = in.readAllBytes();
            }
            int gid = ((bytes[34 * 2] & 0xFF) << 8) | (bytes[34 * 2 + 1] & 0xFF);
            assertTrue(gid > 0, "90msp-RKSJ-H code A must map to the glyph at CID 34");
        }
    }

    @Test
    void embedsJapan1VerticalRksjCidFont() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        var url = getClass().getResource("/pdfs/general/90ms_rksj_h_sample.pdf");
        assertNotNull(url, "90ms-RKSJ-H fixture missing");
        byte[] input = Files.readAllBytes(Path.of(url.toURI()));
        for (String verticalCMap : List.of("90ms-RKSJ-V", "90msp-RKSJ-V")) {
            byte[] vertical = withCidEncoding(input, "90ms-RKSJ-H", verticalCMap);
            PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(vertical);
            assertTrue(result.embedded().contains("HeiseiMin-W3"),
                    verticalCMap + " must embed, got " + result);
            try (PDDocument doc = Loader.loadPDF(result.pdf())) {
                String text = new PDFTextStripper().getText(doc).replaceAll("\\s+", "");
                assertTrue(text.contains("日本語テスト"),
                        verticalCMap + " must preserve Japanese text");
            }
        }
    }

    @Test
    void embedsVerticalKoreaAndGbPredefinedCMaps() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        var gbUrl = getClass().getResource("/pdfs/general/gb_euc_h_sample.pdf");
        assertNotNull(gbUrl, "GB-EUC-H fixture missing");
        byte[] gbInput = Files.readAllBytes(Path.of(gbUrl.toURI()));
        byte[] gbVertical = withCidEncoding(gbInput, "GB-EUC-H", "GB-EUC-V");
        PdfFontEmbedder.Result gbResult = PdfFontEmbedder.embedMissing(gbVertical);
        assertTrue(gbResult.embedded().contains("SimSun"),
                "GB-EUC-V must embed, got " + gbResult);
        try (PDDocument doc = Loader.loadPDF(gbResult.pdf())) {
            String text = new PDFTextStripper().getText(doc).replaceAll("\\s+", "");
            assertTrue(text.contains("中文测试"),
                    "GB-EUC-V must preserve Chinese text");
        }

        assumeTrue(PdfFontEmbedder.diagnose("Batang").resolved(),
                "no Korean-capable substitute installed");
        var kscUrl = getClass().getResource("/pdfs/general/ksc_euc_h_sample.pdf");
        assertNotNull(kscUrl, "KSC-EUC-H fixture missing");
        byte[] kscInput = Files.readAllBytes(Path.of(kscUrl.toURI()));
        byte[] kscVertical = withCidEncoding(kscInput, "KSC-EUC-H", "KSC-EUC-V");
        PdfFontEmbedder.Result kscResult = PdfFontEmbedder.embedMissing(kscVertical);
        assertTrue(kscResult.embedded().contains("Batang"),
                "KSC-EUC-V must embed, got " + kscResult);
        try (PDDocument doc = Loader.loadPDF(kscResult.pdf())) {
            String text = new PDFTextStripper().getText(doc).replaceAll("\\s+", "");
            assertTrue(text.contains("한국어테스트"),
                    "KSC-EUC-V must preserve Korean text");
        }
    }

    @Test
    void embedsJapan1RksjWithNonAsciiBaseFontWithoutToUnicode() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        var url = getClass().getResource("/pdfs/general/90ms_rksj_h_sample.pdf");
        assertNotNull(url, "90ms-RKSJ-H fixture missing");
        byte[] input = Files.readAllBytes(Path.of(url.toURI()));
        byte[] modified;
        try (PDDocument doc = Loader.loadPDF(input)) {
            for (PDPage page : doc.getPages()) {
                for (COSName name : page.getResources().getFontNames()) {
                    COSDictionary font = page.getResources().getFont(name).getCOSObject();
                    COSArray descendants = (COSArray) font.getDictionaryObject(COSName.DESCENDANT_FONTS);
                    if (descendants != null && descendants.size() > 0) {
                        font.removeItem(COSName.TO_UNICODE);
                        font.setItem(COSName.BASE_FONT, COSName.getPDFName("\uFF2D\uFF33 \u30B4\u30B7\u3083\u30AF"));
                        COSDictionary desc = (COSDictionary) descendants.getObject(0);
                        desc.removeItem(COSName.TO_UNICODE);
                        desc.setItem(COSName.BASE_FONT, COSName.getPDFName("\uFF2D\uFF33 \u30B4\u30B7\u3083\u30AF"));
                    }
                }
            }
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            doc.save(out);
            modified = out.toByteArray();
        }

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(modified);
        assertFalse(result.statuses().stream().anyMatch(s -> s.reason().contains("legacy non-ASCII")),
                "bundled CJK CMap must not be blocked by non-ASCII BaseFont check: " + result);
    }

    private static byte[] withPageContent(byte[] pdf, String content) throws IOException {
        try (PDDocument doc = Loader.loadPDF(pdf)) {
            doc.getPage(0).setContents(new PDStream(doc,
                    new ByteArrayInputStream(content.getBytes(StandardCharsets.US_ASCII))));
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            doc.save(out);
            return out.toByteArray();
        }
    }

    private static byte[] withCidEncoding(byte[] pdf, String from, String to) throws IOException {
        try (PDDocument doc = Loader.loadPDF(pdf)) {
            for (PDPage page : doc.getPages()) {
                for (COSName name : page.getResources().getFontNames()) {
                    COSDictionary font = page.getResources().getFont(name).getCOSObject();
                    COSBase encoding = font.getDictionaryObject(COSName.ENCODING);
                    if (encoding instanceof COSName value && value.getName().equals(from)) {
                        font.setItem(COSName.ENCODING, COSName.getPDFName(to));
                    }
                }
            }
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            doc.save(out);
            return out.toByteArray();
        }
    }

    @Test
    void embedsGb1GbeucCidFontWithAUnicodeFallback() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        var url = getClass().getResource("/pdfs/general/gb_euc_h_sample.pdf");
        assertNotNull(url, "GB-EUC-H fixture missing");
        byte[] input = Files.readAllBytes(Path.of(url.toURI()));

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input);

        assertTrue(result.embedded().contains("SimSun"),
                "predefined-CMap CID font must embed, got " + result);
        try (PDDocument doc = Loader.loadPDF(result.pdf())) {
            String text = new PDFTextStripper().getText(doc);
            assertTrue(text.contains("中文测试"),
                    "the embedded fallback must preserve Chinese text, got: " + text);
        }
        try (PdfDocument doc =
                        PdfDocument.open(result.pdf());
                PdfPage page = doc.page(0)) {
            assertTrue(page.extractText().contains("中文测试"),
                    "PDFium must extract Chinese after embedding, got: " + page.extractText());
        }
    }

    @Test
    void embedsKorea1KsceucCidFontWhenFallbackAvailable() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        var url = getClass().getResource("/pdfs/general/ksc_euc_h_sample.pdf");
        assertNotNull(url, "KSC-EUC-H fixture missing");
        byte[] input = Files.readAllBytes(Path.of(url.toURI()));

        assumeTrue(PdfFontEmbedder.diagnose("Batang").resolved(),
                "no Korean-capable substitute installed");
        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input);
        assertFalse(result.statuses().stream().anyMatch(s -> s.reason().contains("predefined CMap")),
                "KSC-EUC-H must be supported and never blocked as unsupported CMap");
        assertTrue(result.embedded().contains("Batang"),
                "the Korean substitute must be embedded, got " + result);
        try (PDDocument doc = Loader.loadPDF(result.pdf())) {
            String text = new PDFTextStripper().getText(doc);
            assertTrue(text.contains("한국어 테스트"),
                    "the embedded fallback must preserve Korean text, got: " + text);
        }
        try (PdfDocument doc =
                        PdfDocument.open(result.pdf());
                PdfPage page = doc.page(0)) {
            assertTrue(page.extractText().contains("한국어 테스트"),
                    "PDFium must extract Korean after embedding, got: " + page.extractText());
        }
    }

    @Test
    void fileBackedEmbeddingCopiesTheInputWhenNoFontMatches(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        Path input = helveticaPage(temp.resolve("input.pdf"));
        // No bundled or on-disk substitute can resolve this family, so the
        // copy-through premise of the test holds on every embedding path.
        try (PDDocument doc = Loader.loadPDF(Files.readAllBytes(input))) {
            COSDictionary fonts = (COSDictionary) doc.getPage(0).getResources()
                    .getCOSObject().getDictionaryObject(COSName.FONT);
            for (COSName key : fonts.keySet()) {
                COSDictionary font = (COSDictionary) fonts.getDictionaryObject(key);
                font.setItem(COSName.BASE_FONT, COSName.getPDFName("ACME-TestFace"));
            }
            doc.save(input.toFile());
        }
        Path output = temp.resolve("output.pdf");
        Path empty = Files.createDirectory(temp.resolve("no-fonts"));

        PdfFontEmbedder.FileResult result = PdfFontEmbedder.embedMissingTo(input, output, empty);

        assertTrue(result.embedded().isEmpty());
        assertEquals(List.of("ACME-TestFace"), result.unresolved());
        assertArrayEquals(Files.readAllBytes(input), Files.readAllBytes(output));
    }

    @Test
    void nestedFormsWithInheritedCidFontKeepEveryCid() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] input = nestedInheritedCidPdf();

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input);

        assertTrue(result.embedded().contains("ArialMT"), "the inherited font must embed: " + result);
        try (PdfDocument doc = PdfDocument.open(result.pdf()); PdfPage page = doc.page(0)) {
            String text = page.extractText();
            assertTrue(text.contains("A"), "the outer form CID must survive: " + text);
            assertTrue(text.contains("B"), "the nested form CID must survive: " + text);
        }
        try (PDDocument loaded = Loader.loadPDF(result.pdf())) {
            COSBase mapping = identityCidDescendant(loaded)
                    .getDictionaryObject(COSName.CID_TO_GID_MAP);
            assertTrue(mapping instanceof COSStream,
                    "the subset must publish an explicit /CIDToGIDMap stream");
            byte[] bytes;
            try (var in = ((COSStream) mapping).createInputStream()) {
                bytes = in.readAllBytes();
            }
            assertTrue(bytes.length >= 6, "both nested CIDs need glyph entries: " + bytes.length);
            int outer = ((bytes[2] & 0xFF) << 8) | (bytes[3] & 0xFF);
            int inner = ((bytes[4] & 0xFF) << 8) | (bytes[5] & 0xFF);
            assertTrue(outer > 0 && inner > 0 && outer != inner,
                    "CID 1 and CID 2 must retain distinct glyphs: " + outer + ", " + inner);
        }
    }

    @Test
    void repeatedDistinctFormsExhaustTheScanBudgetAndFailClosed(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        Path input = manyFormPage(temp.resolve("many-forms.pdf"), 2_100);

        PdfFontEmbedder.Result result =
                PdfFontEmbedder.embedMissing(Files.readAllBytes(input), liberationSansDir(temp));

        assertTrue(result.unresolved().contains("Helvetica"),
                "a scan that exhausts its stream budget must not claim success");
    }


    private static byte[] nestedInheritedCidPdf() throws Exception {
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            pdf.addPage(page);
            COSDictionary font = identityCidFont("ArialMT");
            COSDictionary descendant = (COSDictionary) ((COSArray) font.getDictionaryObject(
                    COSName.DESCENDANT_FONTS)).getObject(0);
            COSArray widths = new COSArray();
            for (int cid : new int[] {1, 2}) {
                widths.add(COSInteger.get(cid));
                COSArray run = new COSArray();
                run.add(COSInteger.get(500));
                widths.add(run);
            }
            descendant.setItem(COSName.W, widths);
            COSStream toUnicode = new COSStream();
            try (OutputStream out = toUnicode.createOutputStream()) {
                out.write("""
                        /CIDInit /ProcSet findresource begin
                        12 dict begin
                        begincmap
                        /CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def
                        /CMapName /Adobe-Identity-UCS def
                        /CMapType 2 def
                        1 begincodespacerange
                        <0000> <FFFF>
                        endcodespacerange
                        2 beginbfchar
                        <0001> <0041>
                        <0002> <0042>
                        endbfchar
                        endcmap
                        CMapName currentdict /CMap defineresource pop
                        end
                        end
                        """.getBytes(StandardCharsets.US_ASCII));
            }
            font.setItem(COSName.TO_UNICODE, toUnicode);

            PDStream innerStream = new PDStream(pdf);
            try (OutputStream out = innerStream.createOutputStream()) {
                out.write("BT /F1 12 Tf 72 700 Td <0002> Tj ET"
                        .getBytes(StandardCharsets.US_ASCII));
            }
            PDFormXObject inner = new PDFormXObject(innerStream);
            inner.setBBox(new PDRectangle(0, 0, 200, 200));

            PDStream outerStream = new PDStream(pdf);
            try (OutputStream out = outerStream.createOutputStream()) {
                out.write("BT /F1 12 Tf 72 700 Td <0001> Tj ET /X1 Do"
                        .getBytes(StandardCharsets.US_ASCII));
            }
            PDFormXObject outer = new PDFormXObject(outerStream);
            outer.setBBox(new PDRectangle(0, 0, 200, 200));

            COSDictionary fonts = new COSDictionary();
            fonts.setItem("F1", font);
            COSDictionary xobjects = new COSDictionary();
            xobjects.setItem("X0", outer.getCOSObject());
            xobjects.setItem("X1", inner.getCOSObject());
            COSDictionary resourceDict = new COSDictionary();
            resourceDict.setItem(COSName.FONT, fonts);
            resourceDict.setItem(COSName.XOBJECT, xobjects);
            page.setResources(new PDResources(resourceDict));

            PDStream pageContent = new PDStream(pdf);
            try (OutputStream out = pageContent.createOutputStream()) {
                out.write("/X0 Do".getBytes(StandardCharsets.US_ASCII));
            }
            page.setContents(pageContent);

            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    private static Path manyFormPage(Path target, int forms) throws IOException {
        try (PDDocument doc = new PDDocument()) {
            PDPage page = new PDPage();
            doc.addPage(page);
            PDResources resources = new PDResources();
            resources.put(COSName.getPDFName("F1"),
                    new PDType1Font(Standard14Fonts.FontName.HELVETICA));
            page.setResources(resources);
            PDFormXObject[] xobjects = new PDFormXObject[forms];
            for (int i = 0; i < forms; i++) {
                PDStream stream = new PDStream(doc);
                try (OutputStream out = stream.createOutputStream()) {
                    out.write("q Q\n".getBytes(StandardCharsets.ISO_8859_1));
                }
                PDFormXObject form = new PDFormXObject(stream);
                form.setBBox(new PDRectangle(0, 0, 10, 10));
                xobjects[i] = form;
            }
            try (PDPageContentStream content = new PDPageContentStream(doc, page)) {
                for (PDFormXObject form : xobjects) content.drawForm(form);
            }
            doc.save(target.toFile());
        }
        return target;
    }

    private static Path helveticaPage(Path target) throws IOException {
        try (PDDocument doc = new PDDocument()) {
            PDPage page = new PDPage();
            doc.addPage(page);
            try (PDPageContentStream content = new PDPageContentStream(doc, page)) {
                content.beginText();
                content.setFont(new PDType1Font(Standard14Fonts.FontName.HELVETICA), 12);
                content.newLineAtOffset(72, 720);
                content.showText("file backed font embedding");
                content.endText();
            }
            doc.save(target.toFile());
        }
        return target;
    }

    private static Path liberationSansDir(Path temp) throws IOException {
        Path dir = Files.createDirectories(temp.resolve("fonts"));
        try (InputStream font = PDDocument.class.getResourceAsStream(
                "/org/apache/pdfbox/resources/ttf/LiberationSans-Regular.ttf")) {
            assertNotNull(font, "PDFBox no longer bundles LiberationSans");
            Files.copy(font, dir.resolve("LiberationSans-Regular.ttf"));
        }
        return dir;
    }

    private static boolean firstFontEmbedded(Path pdf) throws IOException {
        try (PDDocument doc = Loader.loadPDF(pdf.toFile())) {
            PDResources resources = doc.getPage(0).getResources();
            return resources.getFont(resources.getFontNames().iterator().next()).isEmbedded();
        }
    }

    @Test
    void exactFaceNamesSurviveSuffixTrimming() {
        assertEquals(PdfFontEmbedder.key("X-Regular"), PdfFontEmbedder.key("X-Regular-Book"));
        assertNotEquals(
                PdfFontEmbedder.exactKey("X-Regular"),
                PdfFontEmbedder.exactKey("X-Regular-Book"));
    }

    @Test
    void fontWithoutTypeKeyIsEmbedded(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] input = Files.readAllBytes(
                Path.of("src/test/resources/pdfs/general/p2-font-without-type.pdf"));
        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input, liberationSansDir(temp));
        assertTrue(result.embedded().contains("Helvetica"), result.embedded().toString());
        assertFalse(result.unresolved().contains("Helvetica"), result.unresolved().toString());
    }

    @Test
    void cidFontWithoutProgramEmbedsWithRemappedCids() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] input = Files.readAllBytes(
                Path.of("src/test/resources/pdfs/general/p6-cid-identity-h-no-program.pdf"));
        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input);
        assertTrue(result.embedded().contains("FreeSans"), result.toString());
        assertTrue(result.unresolved().isEmpty(), result.unresolved().toString());
        try (PDDocument pdf = Loader.loadPDF(result.pdf())) {
            COSDictionary descendant = identityCidDescendant(pdf);
            COSBase mapping = descendant.getDictionaryObject(COSName.CID_TO_GID_MAP);
            assertTrue(mapping instanceof COSStream
                            || (mapping instanceof COSName name
                                    && name.equals(COSName.IDENTITY)),
                    "the substitute must carry a usable CIDToGIDMap: " + mapping);
        }
    }

    @Test
    void bundledDejaVuSerifKeepsItsOwnNameWithoutSystemFonts(@TempDir Path empty) {
        PdfFontEmbedder.FontStatus status = PdfFontEmbedder.diagnose("DejaVuSerif", empty);
        assertTrue(status.resolved(), status.reason());
        assertTrue(status.source().endsWith("DejaVuSerif.ttf.xz"), status.toString());
    }

    @Test
    void explicitDejaVuSerifBeatsBundledMetricAlias() {
        PdfFontEmbedder.FontStatus status =
                PdfFontEmbedder.diagnose("DejaVuSerif", Path.of("src/test/resources/fonts"));
        assertTrue(status.resolved(), status.reason());
        assertTrue(status.source().endsWith("DejaVuSerif.ttf"), status.toString());
    }

    @Test
    void arialUnicodeResolvesToCjkCapableBundledFace(@TempDir Path empty) {
        PdfFontEmbedder.FontStatus status = PdfFontEmbedder.diagnose("ArialUnicodeMS", empty);
        assertTrue(status.resolved(), status.reason());
        assertTrue(status.source().endsWith("DroidSansFallbackFull.ttf.xz"), status.toString());
    }

    @Test
    void unknownCidStatusIsNotSubstitutable() {
        PdfFontAuditor.FontResource fallback = new PdfFontAuditor.FontResource(
                "Arial", "", "", false, false, false, false, false, "", Set.of(), "");
        assertFalse(PdfFontEmbedder.safeToSubstitute(fallback));
    }

    @Test
    void styledRequestWithoutStyledFaceIsUnresolved(@TempDir Path empty) {
        PdfFontEmbedder.FontStatus status = PdfFontEmbedder.diagnose("Verdana-Bold", empty);
        assertFalse(status.resolved(), status.toString());
    }

    @Test
    void widthAndWeightVariantsAreNotMetricAliases(@TempDir Path empty) {
        for (String name : List.of("ArialNarrow", "Arial-Black", "Helvetica-Condensed",
                "HelveticaNeue-Light", "HeiseiMin-W3")) {
            PdfFontEmbedder.FontStatus status = PdfFontEmbedder.diagnose(name, empty);
            assertFalse(status.resolved(), status.toString());
        }
        assertTrue(PdfFontEmbedder.diagnose("NimbusRomNo9L-MediItal", empty).source()
                .endsWith("LiberationSerif-BoldItalic.ttf.xz"));
        assertTrue(PdfFontEmbedder.diagnose("ArialUnicodeMS", empty).resolved());
    }

    @Test
    void replacesAnExistingEmbeddedFontStreamWithExactMatching() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        Path source = Path.of(PdfFontEmbedderTest.class.getResource("/pdfs/general/basic-text.pdf")
                .toURI());
        byte[] input = Files.readAllBytes(source);
        Map<String, byte[]> originalFonts = findAllEmbeddedFonts(input);
        FontProgram font = findEmbeddedFont(input);
        assertNotNull(font, "fixture must contain an embedded font");
        assertFalse(font.data().length == 0, "fixture font stream is empty");

        byte[] replacementData = new byte[font.data().length];
        System.arraycopy(font.data(), 0, replacementData, 0, font.data().length);
        replacementData[replacementData.length - 1] ^= 0x55; // slightly mutate sentinel byte

        byte[] output = PdfFontEmbedder.embed(input,
                Map.of(font.baseName(), replacementData));

        assertTrue(output.length > 0);
        boolean verified = false;
        try (PDDocument pdf = Loader.loadPDF(output)) {
            PDResources resources = pdf.getPage(0).getResources();
            assertTrue(resources.getFontNames().iterator().hasNext(),
                    "rewritten PDF must keep its font resources");
            for (COSName name : resources.getFontNames()) {
                PDFont f = resources.getFont(name);
                var desc = f.getFontDescriptor();
                if (desc == null || desc.getFontFile2() == null) continue;
                ByteArrayOutputStream out = new ByteArrayOutputStream();
                try (var in = desc.getFontFile2().createInputStream()) {
                    in.transferTo(out);
                }
                if (f.getName().equals(font.baseName())) {
                    assertArrayEquals(replacementData, out.toByteArray(),
                            "stream bytes must be updated to new font data");
                    assertEquals(replacementData.length,
                            desc.getFontFile2().getCOSObject().getInt(COSName.LENGTH1),
                            "/Length1 must match replacement size");
                    verified = true;
                } else {
                    byte[] orig = originalFonts.get(f.getName());
                    if (orig != null) {
                        assertArrayEquals(orig, out.toByteArray(),
                                "non-matching font must remain untouched");
                    }
                }
            }
        }
        assertTrue(verified, "The target font must be verified in the output");
        try (var pdf = PdfDocument.open(output)) {
            assertFalse(PdfFontAuditor.hasNonEmbeddedFonts(pdf),
                    "fixture was already embedded and must remain embedded");
        }
    }

    @Test
    void replacesTrueTypeFontStreamInSimpleTrueTypePdf() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        Path source = Path.of(PdfFontEmbedderTest.class.getResource("/pdfs/general/pdfjs_TrueType_without_cmap.pdf").toURI());
        byte[] input = Files.readAllBytes(source);
        FontProgram font = findEmbeddedFont(input);
        assertNotNull(font, "fixture must contain an embedded font");
        assertTrue(font.baseName().contains("Masis"), "fixture font should be Masis TrueType");

        byte[] replacementData = new byte[font.data().length];
        System.arraycopy(font.data(), 0, replacementData, 0, font.data().length);
        replacementData[replacementData.length - 1] ^= 0x77;

        byte[] output = PdfFontEmbedder.replace(input, Map.of(font.baseName(), replacementData));
        assertTrue(output.length > 0);

        boolean verified = false;
        try (PDDocument pdf = Loader.loadPDF(output)) {
            for (PDPage page : pdf.getPages()) {
                PDResources resources = page.getResources();
                if (resources == null) continue;
                for (COSName name : resources.getFontNames()) {
                    PDFont f = resources.getFont(name);
                    var desc = f.getFontDescriptor();
                    if (desc == null || desc.getFontFile2() == null) continue;
                    if (f.getName().equals(font.baseName())) {
                        ByteArrayOutputStream out = new ByteArrayOutputStream();
                        try (var in = desc.getFontFile2().createInputStream()) {
                            in.transferTo(out);
                        }
                        assertArrayEquals(replacementData, out.toByteArray(),
                                "stream bytes must match replacement data");
                        assertEquals(replacementData.length,
                                desc.getFontFile2().getCOSObject().getInt(COSName.LENGTH1),
                                "/Length1 must match replacement size");
                        verified = true;
                    }
                }
            }
        }
        assertTrue(verified, "Target TrueType font must be verified in rewritten PDF");
    }

    @Test
    void subsetPrefixStrippingIsRefused() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        Path source = Path.of(PdfFontEmbedderTest.class.getResource("/pdfs/general/basic-text.pdf").toURI());
        byte[] input = Files.readAllBytes(source);
        FontProgram font = findEmbeddedFont(input);
        assertNotNull(font);
        JPDFiumException ex = assertThrows(JPDFiumException.class,
                () -> PdfFontEmbedder.embed(input, Map.of(font.baseNameWithoutSubset(), font.data())));
        assertTrue(ex.getMessage().contains("no font descriptor") || ex.getMessage().contains("matching"), ex.getMessage());
    }

    @Test
    void blankNormalizedFontNameIsRejected() {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        byte[] pdf = {1};
        byte[] font = {1, 2, 3};
        for (String name : new String[] {"/", " / ", "  "}) {
            IllegalArgumentException failure = assertThrows(IllegalArgumentException.class,
                    () -> PdfFontEmbedder.embed(pdf, Map.of(name, font)),
                    "blank font name must be rejected before native work: '" + name + "'");
            assertTrue(failure.getMessage().contains("must not be empty"), failure.getMessage());
        }
    }

    @Test
    void fontNameWithNulIsRejected() {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        IllegalArgumentException failure = assertThrows(IllegalArgumentException.class,
                () -> PdfFontEmbedder.embed(new byte[] {1}, Map.of("Helvetica\0Other", new byte[] {1, 2, 3})));
        assertTrue(failure.getMessage().contains("must not be empty"), failure.getMessage());
    }

    @Test
    void equivalentCollectionEntriesDoNotConflict() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        byte[] input = Files.readAllBytes(Path.of(PdfFontEmbedderTest.class.getResource("/pdfs/general/minimal.pdf")
                .toURI()));
        ByteBuffer ttc = ByteBuffer.allocate(52)
                .putInt(0x74746366).putInt(0x00010000).putInt(1).putInt(16)
                .putInt(0x00010000).putShort((short) 1).putShort((short) 16).putShort((short) 0).putShort((short) 0)
                .putInt(0x6E616D65).putInt(0).putInt(44).putInt(8)
                .putShort((short) 0).putShort((short) 0).putShort((short) 6);
        Map<String, byte[]> fonts = new LinkedHashMap<>();
        fonts.put("Foo", ttc.array());
        fonts.put("/Foo", ttc.array().clone());
        JPDFiumException failure = assertThrows(JPDFiumException.class, () -> PdfFontEmbedder.embed(input, fonts));
        assertTrue(failure.getMessage().contains("unusable"), failure.getMessage());
    }

    @Test
    void fontsSharingADescriptorEachGetTheirOwnProgram() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        byte[] input;
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage();
            pdf.addPage(page);
            COSDictionary descriptor = new COSDictionary();
            descriptor.setItem(COSName.TYPE, COSName.FONT_DESC);
            descriptor.setName(COSName.FONT_NAME, "Helvetica");
            descriptor.setInt(COSName.FLAGS, 32);
            descriptor.setDirect(false);
            COSDictionary fonts = new COSDictionary();
            for (String key : new String[] {"F1", "F2"}) {
                COSDictionary font = new COSDictionary();
                font.setItem(COSName.TYPE, COSName.FONT);
                font.setItem(COSName.SUBTYPE, COSName.TYPE1);
                font.setName(COSName.BASE_FONT, "Helvetica");
                font.setItem(COSName.FONT_DESC, descriptor);
                if ("F2".equals(key)) {
                    COSDictionary encoding = new COSDictionary();
                    COSArray differences = new COSArray();
                    differences.add(COSInteger.get(65));
                    differences.add(COSName.getPDFName("ccedilla"));
                    encoding.setItem(COSName.DIFFERENCES, differences);
                    font.setItem(COSName.ENCODING, encoding);
                } else {
                    font.setItem(COSName.ENCODING, COSName.WIN_ANSI_ENCODING);
                }
                fonts.setItem(key, font);
            }
            COSDictionary resources = new COSDictionary();
            resources.setItem(COSName.FONT, fonts);
            page.setResources(new PDResources(resources));
            page.setContents(new PDStream(pdf, new ByteArrayInputStream(
                    "BT /F1 12 Tf 40 700 Td (Hello) Tj /F2 12 Tf (A) Tj ET".getBytes(
                            StandardCharsets.US_ASCII))));
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            input = out.toByteArray();
        }
        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input);
        assumeTrue(result.embedded().contains("Helvetica"), "no Helvetica substitute installed");
        try (PDDocument pdf = Loader.loadPDF(result.pdf())) {
            PDResources resources = pdf.getPage(0).getResources();
            COSDictionary first = resources.getFont(COSName.getPDFName("F1")).getFontDescriptor().getCOSObject();
            COSDictionary second = resources.getFont(COSName.getPDFName("F2")).getFontDescriptor().getCOSObject();
            assertTrue(first != second, "fonts with different encodings must not share a subset descriptor");
            for (COSDictionary descriptor : List.of(first, second)) {
                assertTrue(descriptor.containsKey(COSName.FONT_FILE2) || descriptor.containsKey(COSName.FONT_FILE3)
                        || descriptor.containsKey(COSName.FONT_FILE), "each font carries a program");
            }
        }
    }

    @Test
    void adobeGlyphNamesResolveThroughTheUnicodeCmap(@TempDir Path empty) throws Exception {
        assertTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        String[][] names = {
                {"F1", "eacute"},
                {"F2", "definitelynotaglyphname"},
                {"F3", "uni0041"},
                {"F4", "uni41Z1"},
                {"F5", "u110000"},
                {"F6", "u0041"},
                {"F7", ".notdef"},
                {"F8", "u004a"},
                {"F9", "afii10017"},
        };
        byte[] input;
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage();
            pdf.addPage(page);
            COSDictionary fonts = new COSDictionary();
            StringBuilder content = new StringBuilder("BT ");
            for (int i = 0; i < names.length; i++) {
                fonts.setItem(names[i][0], differencesFont(names[i][1]));
                content.append('/').append(names[i][0]).append(" 12 Tf 40 ")
                        .append(700 - 14 * i).append(" Td (X) Tj ");
            }
            content.append("ET");
            COSDictionary resources = new COSDictionary();
            resources.setItem(COSName.FONT, fonts);
            page.setResources(new PDResources(resources));
            page.setContents(new PDStream(pdf, new ByteArrayInputStream(
                    content.toString().getBytes(StandardCharsets.US_ASCII))));
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            input = out.toByteArray();
        }
        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input, empty);
        assertTrue(result.embedded().contains("Helvetica"),
                "Helvetica substitute must be installed: " + result.unresolved());
        try (PDDocument pdf = Loader.loadPDF(result.pdf())) {
            PDResources resources = pdf.getPage(0).getResources();
            float eacute = resources.getFont(COSName.getPDFName("F1")).getWidth(0xE9);
            float unknown = resources.getFont(COSName.getPDFName("F2")).getWidth(0xE9);
            float uniA = resources.getFont(COSName.getPDFName("F3")).getWidth(0xE9);
            float badUni = resources.getFont(COSName.getPDFName("F4")).getWidth(0xE9);
            float outOfRange = resources.getFont(COSName.getPDFName("F5")).getWidth(0xE9);
            float codeA = resources.getFont(COSName.getPDFName("F6")).getWidth(0xE9);
            float notdef = resources.getFont(COSName.getPDFName("F7")).getWidth(0xE9);
            float lowercase = resources.getFont(COSName.getPDFName("F8")).getWidth(0xE9);
            float legacy = resources.getFont(COSName.getPDFName("F9")).getWidth(0xE9);
            assertTrue(eacute > 0, "resolved eacute must have a positive width");
            assertNotEquals(eacute, unknown,
                    "Adobe glyph names must resolve through Unicode, not fall back to .notdef");
            assertTrue(uniA > 0, "uni0041 must resolve to A");
            assertEquals(uniA, codeA, "u0041 must resolve the same glyph as uni0041");
            assertEquals(notdef, badUni, "uni41Z1 is not a valid glyph name");
            assertEquals(notdef, outOfRange, "u110000 is outside Unicode");
            assertEquals(notdef, lowercase, "the uXXXX form requires uppercase hex digits");
            assertNotEquals(notdef, legacy, "legacy AGL name afii10017 must resolve to U+0410");
            assertNotEquals(uniA, badUni);
            assertNotEquals(codeA, outOfRange);
        }
    }

    @Test
    void cidSubstituteIsRemappedToTheProgramGlyphOrder() throws Exception {
        assertCidRemap("<0001> <0041>");
    }

    @Test
    void cidRemapDecodesWhitespaceInsideHexStrings() throws Exception {
        assertCidRemap("<00 01> <00 41>");
    }

    @Test
    void cidRemapSkipsCmapComments() throws Exception {
        assertCidRemap("1 beginbfchar\n% inherits nothing\n<0001> <0041>\nendbfchar");
    }

    @Test
    void inheritedToUnicodeLeavesCidFontUnresolved() throws Exception {
        assertCidSubstituteUnresolved("""
                1 beginbfchar
                <0001> <0041>
                endbfchar
                /Adobe-Identity-UCS usecmap
                """);
    }

    @Test
    void explicitEmbeddingGeneratesToUnicodeFromDonorGlyphs() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        FontProgram source = findEmbeddedFont(
                Files.readAllBytes(Path.of(PdfFontEmbedderTest.class
                        .getResource("/pdfs/general/basic-text.pdf").toURI())), "ArialMT");
        assertNotNull(source, "fixture must contain ArialMT");
        byte[] input = identityCidPdf(source.baseName(), null);
        byte[] out = PdfFontEmbedder.embed(input, Map.of(source.baseName(), source.data()));
        try (PDDocument pdf = Loader.loadPDF(out)) {
            COSDictionary type0 = pdf.getPage(0)
                    .getResources()
                    .getFont(COSName.getPDFName("F1"))
                    .getCOSObject();
            assertTrue(type0.getDictionaryObject(COSName.TO_UNICODE) instanceof COSStream,
                    "explicit embedding must generate a /ToUnicode CMap");
        }
    }

    @Test
    void cidRemapWorksWhenAnotherFontIsListedFirst() throws Exception {
        assertCidRemap("<0001> <0041>", pdf -> drawing(pdf,
                "BT /F0 12 Tf 72 720 Td (Hi) Tj /F1 12 Tf 72 700 Td <0001> Tj ET", true));
    }

    @Test
    void undrawnCidWithoutDonorGlyphDoesNotBlockTheRemap() throws Exception {
        assertCidRemap("<0001> <0041>\n<0002> <FFFF>", pdf -> pdf);
    }

    @Test
    void drawnCidWithoutDonorGlyphLeavesCidFontUnresolved() throws Exception {
        assertCidSubstituteUnresolved("<0001> <0041>\n<0002> <FFFF>",
                pdf -> drawing(pdf, "BT /F1 12 Tf 72 700 Td <00010002> Tj ET", false));
    }

    @Test
    void drawnCidMissingFromToUnicodeLeavesCidFontUnresolved() throws Exception {
        assertCidSubstituteUnresolved("<0001> <0041>",
                pdf -> drawing(pdf, "BT /F1 12 Tf 72 700 Td [<0001> 20 <0003>] TJ ET", false));
    }

    @Test
    void excessiveToUnicodeExpansionLeavesCidFontUnresolved() throws Exception {
        assertCidSubstituteUnresolved("17 beginbfrange\n" + "<0000> <FFFF> <0041>\n".repeat(17)
                + "endbfrange", pdf -> pdf);
    }

    @Test
    void sharedCidDescendantLeavesCidFontUnresolved() throws Exception {
        assertCidSubstituteUnresolved("<0001> <0041>", PdfFontEmbedderTest::sharingDescendant);
    }

    @Test
    void supplementaryPlaneToUnicodeEmbedsTheCidFont(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        Path dir = Files.createDirectories(temp.resolve("fonts"));
        Files.write(dir.resolve("DejaVuSans.ttf"),
                PdfFontEmbedder.bundledProgram("DejaVuSans.ttf.xz"));
        // Surrogate pairs for U+1D538, U+1D53B and U+1D53C, which DejaVu Sans covers.
        String toUnicode = """
                1 beginbfchar
                <0001> <D835DD38>
                endbfchar
                1 beginbfrange
                <0002> <0003> <D835DD3B>
                endbfrange
                """;
        byte[] input = drawing(identityCidPdf("DejaVuSans", toUnicode),
                "BT /F1 12 Tf 72 700 Td <000100020003> Tj ET", false);

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input, dir);

        assertTrue(result.embedded().contains("DejaVuSans"), result.statuses().toString());
        try (PDDocument pdf = Loader.loadPDF(result.pdf())) {
            COSBase mapping = identityCidDescendant(pdf).getDictionaryObject(COSName.CID_TO_GID_MAP);
            assertTrue(mapping instanceof COSStream, "supplementary CIDs need a /CIDToGIDMap");
            byte[] bytes;
            try (var in = ((COSStream) mapping).createInputStream()) {
                bytes = in.readAllBytes();
            }
            assertEquals(8, bytes.length, "CIDs 0 to 3 need two-byte glyph entries");
            Set<Integer> gids = new HashSet<>();
            for (int cid = 1; cid <= 3; cid++) {
                int gid = ((bytes[2 * cid] & 0xFF) << 8) | (bytes[2 * cid + 1] & 0xFF);
                assertNotEquals(0, gid, "CID " + cid + " must reach a real glyph");
                gids.add(gid);
            }
            assertEquals(3, gids.size(), "each supplementary scalar has its own glyph");
        }
    }

    @Test
    void identityFallbackMarksEveryProgramGlyphInCidSet(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        byte[] donor;
        try (InputStream in = liberationSansStream()) {
            // fsType 0x0100 forbids subsetting, so the full program is installed.
            donor = withFsType(in.readAllBytes(), 0x0100);
        }
        int glyphA;
        int glyphB;
        try (TrueTypeFont ttf = new TTFParser().parse(new RandomAccessReadBuffer(donor))) {
            glyphA = ttf.getUnicodeCmapLookup().getGlyphId('A');
            glyphB = ttf.getUnicodeCmapLookup().getGlyphId('B');
        }
        assertTrue(glyphA > 0 && glyphB > 0 && glyphA != glyphB);
        Path dir = Files.createDirectories(temp.resolve("fonts"));
        Files.write(dir.resolve("LiberationSans.ttf"), donor);
        // CID equals the donor glyph id, so the program keeps an Identity mapping.
        String cid = "%04X".formatted(glyphA);
        byte[] input = drawing(identityCidPdf("LiberationSans", "<%s> <0041>".formatted(cid)),
                "BT /F1 12 Tf 72 700 Td <" + cid + "> Tj ET", false);

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input, dir);

        assertTrue(result.embedded().contains("LiberationSans"), result.statuses().toString());
        try (PDDocument pdf = Loader.loadPDF(result.pdf())) {
            COSDictionary descendant = identityCidDescendant(pdf);
            assertEquals(COSName.IDENTITY, descendant.getDictionaryObject(COSName.CID_TO_GID_MAP));
            COSBase cidSet = descendant.getCOSDictionary(COSName.FONT_DESC)
                    .getDictionaryObject(COSName.getPDFName("CIDSet"));
            assertTrue(cidSet instanceof COSStream, "the fallback must keep a /CIDSet");
            byte[] bits;
            try (var in = ((COSStream) cidSet).createInputStream()) {
                bits = in.readAllBytes();
            }
            assertTrue(bits.length > glyphB / 8, "/CIDSet must cover every program glyph");
            assertEquals(0x80 >> (glyphB & 7), bits[glyphB / 8] & (0x80 >> (glyphB & 7)),
                    "an undrawn glyph of the full program is still a live CID");
        }
    }

    @Test
    void sharedFormIsRescannedUnderDifferentInheritedResources() throws Exception {
        assertCidSubstituteUnresolved("<0001> <0041>",
                PdfFontEmbedderTest::sharedFormUnderTwoResourceDicts);
    }

    // The form has no /Resources: /FX is Helvetica on page 1 and the CID font on page 2,
    // so a memo keyed only by the form would miss the unmapped CID 2 drawn on page 2.
    private static byte[] sharedFormUnderTwoResourceDicts(byte[] input) throws Exception {
        try (PDDocument pdf = Loader.loadPDF(input)) {
            COSDictionary first = pdf.getPage(0).getResources().getCOSObject();
            COSDictionary firstFonts = first.getCOSDictionary(COSName.FONT);
            COSDictionary cidFont = firstFonts.getCOSDictionary(COSName.getPDFName("F1"));
            COSDictionary helvetica = new COSDictionary();
            helvetica.setItem(COSName.TYPE, COSName.FONT);
            helvetica.setItem(COSName.SUBTYPE, COSName.TYPE1);
            helvetica.setName(COSName.BASE_FONT, "Helvetica");
            helvetica.setItem(COSName.ENCODING, COSName.WIN_ANSI_ENCODING);
            firstFonts.setItem("FX", helvetica);
            COSStream form = new COSStream();
            form.setItem(COSName.TYPE, COSName.XOBJECT);
            form.setItem(COSName.SUBTYPE, COSName.FORM);
            form.setItem(COSName.BBOX, PDRectangle.LETTER.getCOSArray());
            try (OutputStream out = form.createOutputStream()) {
                out.write("BT /FX 12 Tf 72 700 Td <0002> Tj ET"
                        .getBytes(StandardCharsets.US_ASCII));
            }
            COSDictionary firstXObjects = new COSDictionary();
            firstXObjects.setItem("X0", form);
            first.setItem(COSName.XOBJECT, firstXObjects);

            COSDictionary secondFonts = new COSDictionary();
            secondFonts.setItem("F1", cidFont);
            secondFonts.setItem("FX", cidFont);
            COSDictionary secondXObjects = new COSDictionary();
            secondXObjects.setItem("X0", form);
            COSDictionary second = new COSDictionary();
            second.setItem(COSName.FONT, secondFonts);
            second.setItem(COSName.XOBJECT, secondXObjects);
            PDPage page = new PDPage(PDRectangle.LETTER);
            page.setResources(new PDResources(second));
            pdf.addPage(page);
            for (PDPage each : pdf.getPages()) {
                each.setContents(new PDStream(pdf, new ByteArrayInputStream(
                        "/X0 Do".getBytes(StandardCharsets.US_ASCII))));
            }
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    @Test
    void sharedResourcesAcrossManyPagesDoNotExhaustTheScanBudget() throws Exception {
        assertCidRemap("<0001> <0041>", PdfFontEmbedderTest::manyPagesSharingResources);
    }

    // 60 pages re-entering 40 shared patterns and a form exceed the 2048-scan budget
    // unless repeated scans of the same stream are memoized.
    private static byte[] manyPagesSharingResources(byte[] input) throws Exception {
        try (PDDocument pdf = Loader.loadPDF(input)) {
            COSDictionary resources = pdf.getPage(0).getResources().getCOSObject();
            COSDictionary patterns = new COSDictionary();
            for (int i = 0; i < 40; i++) {
                COSStream pattern = new COSStream();
                pattern.setItem(COSName.TYPE, COSName.PATTERN);
                pattern.setInt(COSName.PATTERN_TYPE, 1);
                pattern.setInt(COSName.PAINT_TYPE, 1);
                pattern.setInt(COSName.TILING_TYPE, 1);
                pattern.setItem(COSName.BBOX, new PDRectangle(1, 1).getCOSArray());
                pattern.setInt(COSName.X_STEP, 1);
                pattern.setInt(COSName.Y_STEP, 1);
                pattern.setItem(COSName.RESOURCES, new COSDictionary());
                try (OutputStream out = pattern.createOutputStream()) {
                    out.write("0 0 1 1 re f".getBytes(StandardCharsets.US_ASCII));
                }
                patterns.setItem("P" + i, pattern);
            }
            resources.setItem(COSName.PATTERN, patterns);
            COSStream form = new COSStream();
            form.setItem(COSName.TYPE, COSName.XOBJECT);
            form.setItem(COSName.SUBTYPE, COSName.FORM);
            form.setItem(COSName.BBOX, PDRectangle.LETTER.getCOSArray());
            try (OutputStream out = form.createOutputStream()) {
                out.write("BT /F1 12 Tf 72 700 Td <0001> Tj ET"
                        .getBytes(StandardCharsets.US_ASCII));
            }
            COSDictionary xobjects = new COSDictionary();
            xobjects.setItem("X0", form);
            resources.setItem(COSName.XOBJECT, xobjects);
            for (int i = 0; i < 60; i++) {
                PDPage page = i == 0 ? pdf.getPage(0) : new PDPage(PDRectangle.LETTER);
                if (i > 0) {
                    page.setResources(new PDResources(resources));
                    pdf.addPage(page);
                }
                page.setContents(new PDStream(pdf, new ByteArrayInputStream(
                        "/X0 Do".getBytes(StandardCharsets.US_ASCII))));
            }
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    @Test
    void type1ProgramIsNotRefusedAsFsTypeRestricted(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        String name = "JpdfiumTestType";
        Path dir = Files.createDirectories(temp.resolve("type1"));
        Files.write(dir.resolve(name + ".pfa"), type1Program(name));
        byte[] input;
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            pdf.addPage(page);
            COSDictionary font = new COSDictionary();
            font.setItem(COSName.TYPE, COSName.FONT);
            font.setItem(COSName.SUBTYPE, COSName.TYPE1);
            font.setName(COSName.BASE_FONT, name);
            font.setItem(COSName.ENCODING, COSName.WIN_ANSI_ENCODING);
            COSDictionary fonts = new COSDictionary();
            fonts.setItem("F1", font);
            COSDictionary resources = new COSDictionary();
            resources.setItem(COSName.FONT, fonts);
            page.setResources(new PDResources(resources));
            page.setContents(new PDStream(pdf, new ByteArrayInputStream(
                    "BT /F1 12 Tf 72 700 Td (A) Tj ET".getBytes(StandardCharsets.US_ASCII))));
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            input = out.toByteArray();
        }

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input, dir);

        assertTrue(result.statuses().stream().noneMatch(s -> s.reason().contains("fsType")),
                "a Type 1 program has no fsType to restrict it: " + result.statuses());
        assertTrue(result.embedded().contains(name), result.statuses().toString());
    }

    /** A minimal PFA Type 1 font whose only outlined glyph is A. */
    private static byte[] type1Program(String fontName) {
        String clear = """
                %!PS-AdobeFont-1.0: NAME 001.000
                11 dict begin
                /FontInfo 2 dict dup begin
                /FullName (NAME) readonly def
                /FamilyName (NAME) readonly def
                end readonly def
                /FontName /NAME def
                /Encoding StandardEncoding def
                /PaintType 0 def
                /FontType 1 def
                /FontMatrix [0.001 0 0 0.001 0 0] readonly def
                /FontBBox {0 0 500 700} readonly def
                currentdict end
                currentfile eexec
                """.replace("NAME", fontName);
        ByteArrayOutputStream priv = new ByteArrayOutputStream();
        priv.writeBytes(new byte[4]);
        priv.writeBytes("""
                dup /Private 8 dict dup begin
                /RD{string currentfile exch readstring pop}executeonly def
                /ND{noaccess def}executeonly def
                /NP{noaccess put}executeonly def
                /lenIV 4 def
                /BlueValues [] def
                /MinFeature{16 16}def
                /password 5839 def
                2 index /CharStrings 2 dict dup begin
                """.getBytes(StandardCharsets.US_ASCII));
        writeCharString(priv, ".notdef", "0 500 hsbw endchar");
        writeCharString(priv, "A", "0 500 hsbw 100 0 rmoveto 300 0 rlineto 0 500 rlineto"
                + " -300 0 rlineto closepath endchar");
        priv.writeBytes("""
                end
                end
                readonly put
                noaccess put
                dup /FontName get exch definefont pop
                mark currentfile closefile
                """.getBytes(StandardCharsets.US_ASCII));
        byte[] cipher = type1Encrypt(priv.toByteArray(), 55665);
        StringBuilder pfa = new StringBuilder(clear);
        for (int i = 0; i < cipher.length; i++) {
            pfa.append(String.format("%02x", cipher[i] & 0xFF));
            if (i % 32 == 31) pfa.append('\n');
        }
        pfa.append('\n');
        for (int i = 0; i < 8; i++) pfa.append("0".repeat(64)).append('\n');
        pfa.append("cleartomark\n");
        return pfa.toString().getBytes(StandardCharsets.US_ASCII);
    }

    private static final Map<String, Integer> TYPE1_OPERATORS =
            Map.of("rlineto", 5, "closepath", 9, "hsbw", 13, "endchar", 14, "rmoveto", 21);

    private static void writeCharString(ByteArrayOutputStream out, String glyph, String program) {
        ByteArrayOutputStream plain = new ByteArrayOutputStream();
        plain.writeBytes(new byte[4]);
        for (String token : program.split(" ")) {
            Integer operator = TYPE1_OPERATORS.get(token);
            int v = operator == null ? Integer.parseInt(token) : 0;
            if (operator != null) {
                plain.write(operator);
            } else if (v >= -107 && v <= 107) {
                plain.write(v + 139);
            } else if (v >= 108 && v <= 1131) {
                plain.write((v - 108) / 256 + 247);
                plain.write((v - 108) % 256);
            } else {
                plain.write((-v - 108) / 256 + 251);
                plain.write((-v - 108) % 256);
            }
        }
        byte[] encrypted = type1Encrypt(plain.toByteArray(), 4330);
        out.writeBytes(("/" + glyph + " " + encrypted.length + " RD ")
                .getBytes(StandardCharsets.US_ASCII));
        out.writeBytes(encrypted);
        out.writeBytes(" ND\n".getBytes(StandardCharsets.US_ASCII));
    }

    private static byte[] type1Encrypt(byte[] plain, int r) {
        byte[] cipher = new byte[plain.length];
        for (int i = 0; i < plain.length; i++) {
            int c = (plain[i] & 0xFF) ^ (r >> 8);
            cipher[i] = (byte) c;
            r = ((c + r) * 52845 + 22719) & 0xFFFF;
        }
        return cipher;
    }

    /** Edits a generated fixture before it is embedded. */
    @FunctionalInterface
    private interface PdfEdit {
        byte[] apply(byte[] pdf) throws Exception;
    }

    private static byte[] drawing(byte[] input, String content, boolean helveticaFirst)
            throws Exception {
        try (PDDocument pdf = Loader.loadPDF(input)) {
            PDPage page = pdf.getPage(0);
            if (helveticaFirst) {
                COSDictionary helvetica = new COSDictionary();
                helvetica.setItem(COSName.TYPE, COSName.FONT);
                helvetica.setItem(COSName.SUBTYPE, COSName.TYPE1);
                helvetica.setName(COSName.BASE_FONT, "Helvetica");
                helvetica.setItem(COSName.ENCODING, COSName.WIN_ANSI_ENCODING);
                page.getResources().getCOSObject().getCOSDictionary(COSName.FONT)
                        .setItem("F0", helvetica);
            }
            page.setContents(new PDStream(pdf, new ByteArrayInputStream(
                    content.getBytes(StandardCharsets.US_ASCII))));
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    private static byte[] sharingDescendant(byte[] input) throws Exception {
        try (PDDocument pdf = Loader.loadPDF(input)) {
            PDPage page = pdf.getPage(0);
            COSDictionary fonts = page.getResources().getCOSObject().getCOSDictionary(COSName.FONT);
            COSDictionary first = fonts.getCOSDictionary(COSName.getPDFName("F1"));
            COSDictionary second = new COSDictionary(first);
            second.setItem(COSName.ENCODING, COSName.getPDFName("Identity-V"));
            fonts.setItem("F2", second);
            page.setContents(new PDStream(pdf, new ByteArrayInputStream(
                    "BT /F1 12 Tf 72 700 Td <0001> Tj /F2 12 Tf <0001> Tj ET"
                            .getBytes(StandardCharsets.US_ASCII))));
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    private static void assertCidRemap(String toUnicodeBody, int... widthCids) throws Exception {
        assertCidRemap(toUnicodeBody, pdf -> pdf, widthCids);
    }

    private static void assertCidRemap(String toUnicodeBody, PdfEdit edit, int... widthCids)
            throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        FontProgram source = findEmbeddedFont(
                Files.readAllBytes(Path.of(PdfFontEmbedderTest.class
                        .getResource("/pdfs/general/basic-text.pdf").toURI())), "ArialMT");
        assertNotNull(source, "fixture must contain ArialMT");
        Path dir = Files.createTempDirectory("jpdfium-cid-remap");
        try {
            Files.write(dir.resolve(source.baseName() + ".ttf"), source.data());
            byte[] input = edit.apply(identityCidPdf(source.baseName(), toUnicodeBody, widthCids));
            PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input, dir);
            assertTrue(result.embedded().contains(source.baseName()),
                    "CID substitute must be embedded: " + result.unresolved());
            try (PDDocument pdf = Loader.loadPDF(result.pdf())) {
                COSDictionary descendant = identityCidDescendant(pdf);
                COSDictionary descriptor =
                        descendant.getCOSDictionary(COSName.FONT_DESC);
                assertNotNull(descriptor);
                assertTrue(descriptor.containsKey(COSName.FONT_FILE2),
                        "the substitute program must be installed");
                COSBase mapping = descendant.getDictionaryObject(COSName.CID_TO_GID_MAP);
                assertTrue(mapping instanceof COSStream,
                        "a differing glyph order must produce a /CIDToGIDMap stream");
                byte[] bytes;
                try (var in = ((COSStream) mapping).createInputStream()) {
                    bytes = in.readAllBytes();
                }
                assertEquals(4, bytes.length, "CID 1 needs a two-byte glyph entry");
                int gid = ((bytes[2] & 0xFF) << 8) | (bytes[3] & 0xFF);
                assertEquals(36, gid, "CID 1 must select A in ArialMT");
                COSBase file2 = descriptor.getDictionaryObject(COSName.FONT_FILE2);
                assertTrue(file2 instanceof COSStream);
                byte[] installed;
                try (var in = ((COSStream) file2).createInputStream()) {
                    installed = in.readAllBytes();
                }
                assertTrue(installed.length < source.data().length,
                        "CID program must be subset, got " + installed.length + " of "
                                + source.data().length);

                COSBase cidSet = descriptor.getDictionaryObject(COSName.getPDFName("CIDSet"));
                assertTrue(cidSet instanceof COSStream,
                        "CID embedding must synthesize a /CIDSet stream");
                byte[] cidSetBytes;
                try (var in = ((COSStream) cidSet).createInputStream()) {
                    cidSetBytes = in.readAllBytes();
                }
                assertTrue(cidSetBytes.length > 0, "/CIDSet must not be empty");
                assertEquals(0, cidSetBytes[0] & 0x80,
                        "CID 0 (.notdef) must stay clear in /CIDSet: veraPDF treats it as "
                                + "a glyph that is not a CID");
                assertEquals(0x80 >> (1 & 7), cidSetBytes[1 / 8] & (0x80 >> (1 & 7)),
                        "CID 1 must be marked in /CIDSet");
            }
        } finally {
            try (var files = Files.list(dir)) {
                for (Path file : files.toList()) Files.deleteIfExists(file);
            }
            Files.deleteIfExists(dir);
        }
    }

    @Test
    void oversizedToUnicodeRangeLeavesCidFontUnresolved() throws Exception {
        assertCidSubstituteUnresolved("""
                1 beginbfrange
                <0000> <FFFFFFFF> <0041>
                endbfrange
                """);
    }

    @Test
    void unterminatedToUnicodeSectionLeavesCidFontUnresolved() throws Exception {
        assertCidSubstituteUnresolved("""
                1 beginbfchar
                <0001> <0041>
                """);
    }
    @Test
    void multiCharacterToUnicodeDestinationLeavesCidFontUnresolved() throws Exception {
        assertCidSubstituteUnresolved("""
                2 beginbfchar
                <0001> <0041>
                <0002> <006600660069>
                endbfchar
                """);
    }

    @Test
    void multiCharacterRangeDestinationLeavesCidFontUnresolved() throws Exception {
        assertCidSubstituteUnresolved("""
                1 beginbfrange
                <0001> <0002> [<0041> <00660069>]
                endbfrange
                """);
    }

    @Test
    void cidSubstituteAddsAUsedWidthThatWasMissing() throws Exception {
        assertCidRemap("<0001> <0041>", 1, 2);
    }

    private static void assertCidSubstituteUnresolved(
            String toUnicodeBody, int... widthCids) throws Exception {
        assertCidSubstituteUnresolved(toUnicodeBody, pdf -> pdf, widthCids);
    }

    private static void assertCidSubstituteUnresolved(
            String toUnicodeBody, PdfEdit edit, int... widthCids) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        FontProgram source = findEmbeddedFont(
                Files.readAllBytes(Path.of(PdfFontEmbedderTest.class
                        .getResource("/pdfs/general/basic-text.pdf").toURI())), "ArialMT");
        assertNotNull(source, "fixture must contain ArialMT");
        Path dir = Files.createTempDirectory("jpdfium-cid-unresolved");
        try {
            Files.write(dir.resolve(source.baseName() + ".ttf"), source.data());
            byte[] input = edit.apply(identityCidPdf(source.baseName(), toUnicodeBody, widthCids));
            PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input, dir);
            assertTrue(result.embedded().isEmpty(),
                    "an unusable mapping must not report the substitute as embedded");
            assertTrue(result.unresolved().contains(source.baseName()));
            assertArrayEquals(input, result.pdf(),
                    "a rejected substitute must leave the document untouched");
            try (PDDocument pdf = Loader.loadPDF(result.pdf())) {
                COSDictionary descriptor = identityCidDescendant(pdf)
                        .getCOSDictionary(COSName.FONT_DESC);
                assertNotNull(descriptor);
                assertFalse(descriptor.containsKey(COSName.FONT_FILE2)
                                || descriptor.containsKey(COSName.FONT_FILE3),
                        "the rejected substitute must not install a font program");
            }
        } finally {
            try (var files = Files.list(dir)) {
                for (Path file : files.toList()) Files.deleteIfExists(file);
            }
            Files.deleteIfExists(dir);
        }
    }

    @Test
    void inheritedToUnicodeBlocksCidSubstitution(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        FontProgram source = findEmbeddedFont(
                Files.readAllBytes(Path.of(PdfFontEmbedderTest.class
                        .getResource("/pdfs/general/basic-text.pdf").toURI())), "ArialMT");
        assertNotNull(source, "fixture must contain ArialMT");
        Path dir = Files.createDirectories(temp.resolve("fonts"));
        Files.write(dir.resolve(source.baseName() + ".ttf"), source.data());
        byte[] input = identityCidPdf(source.baseName(),
                "1 beginbfchar <0001> <0041> endbfchar");
        input = withInheritedToUnicode(input);

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input, dir);

        assertTrue(result.unresolved().contains(source.baseName()),
                "a /UseCMap mapping must leave the CID font unresolved: " + result);
        try (PDDocument pdf = Loader.loadPDF(result.pdf())) {
            COSDictionary font = identityCidFont(pdf);
            COSStream toUnicode = (COSStream) font.getDictionaryObject(COSName.TO_UNICODE);
            assertNotNull(toUnicode, "the inherited ToUnicode stream must be preserved");
            assertNotNull(toUnicode.getDictionaryObject(
                    COSName.getPDFName("UseCMap")), "the inherited mapping must stay intact");
        }
    }

    private static byte[] withInheritedToUnicode(byte[] pdfBytes) throws IOException {
        try (PDDocument pdf = Loader.loadPDF(pdfBytes)) {
            COSDictionary font = identityCidFont(pdf);
            COSStream toUnicode = (COSStream) font.getDictionaryObject(COSName.TO_UNICODE);
            assertNotNull(toUnicode);
            toUnicode.setItem(COSName.getPDFName("UseCMap"), COSName.getPDFName("Identity-H"));
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    @Test
    void explicitCidReplacementGeneratesToUnicode() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        FontProgram source = findEmbeddedFont(
                Files.readAllBytes(Path.of(PdfFontEmbedderTest.class
                        .getResource("/pdfs/general/basic-text.pdf").toURI())), "ArialMT");
        assertNotNull(source, "fixture must contain ArialMT");
        byte[] input = identityCidPdf(source.baseName(), null);
        byte[] output = PdfFontEmbedder.embed(input, Map.of(source.baseName(), source.data()));
        try (PDDocument pdf = Loader.loadPDF(output)) {
            COSDictionary font = identityCidFont(pdf);
            COSBase toUnicode = font.getDictionaryObject(COSName.TO_UNICODE);
            assertTrue(toUnicode instanceof COSStream,
                    "explicit replacement of a CID font without /ToUnicode must generate one");
            String cmap;
            try (var in = ((COSStream) toUnicode).createInputStream()) {
                cmap = new String(in.readAllBytes(), StandardCharsets.ISO_8859_1);
            }
            assertTrue(cmap.contains("<0024> <0041>") || cmap.contains("<0024><0041>"),
                    "glyph 36 is A in ArialMT: " + cmap);
        }
    }

    @Test
    void cidSubsettingPreservesFontSelectionAcrossPageContentStreamArray() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        String toUnicode = """
                3 beginbfchar
                <0024> <0041>
                <0025> <0042>
                <0026> <0043>
                endbfchar
                """;
        byte[] input = contentArrayCidPdf("ArialMT", toUnicode);

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input);

        assertTrue(result.embedded().contains("ArialMT"),
                "both content streams select /F1 in different text objects: " + result);
        try (PDDocument pdf = Loader.loadPDF(result.pdf())) {
            COSDictionary descendant = identityCidDescendant(pdf);
            COSBase mapping = descendant.getDictionaryObject(COSName.CID_TO_GID_MAP);
            assertTrue(mapping instanceof COSStream,
                    "a subset with an explicit glyph order needs a /CIDToGIDMap stream");
            byte[] bytes;
            try (var in = ((COSStream) mapping).createInputStream()) {
                bytes = in.readAllBytes();
            }
            assertTrue(bytes.length >= 0x26 * 2,
                    "/CIDToGIDMap must cover both drawn CIDs: " + bytes.length);
            int fromFirstStream = ((bytes[0x24 * 2] & 0xFF) << 8) | (bytes[0x24 * 2 + 1] & 0xFF);
            int fromSecondStream = ((bytes[0x25 * 2] & 0xFF) << 8) | (bytes[0x25 * 2 + 1] & 0xFF);
            assertTrue(fromFirstStream > 0,
                    "CID 0x24 drawn in the first content stream must keep its glyph");
            assertTrue(fromSecondStream > 0,
                    "CID 0x25 drawn in the second content stream must keep its glyph");
        }
    }

    @Test
    void auditAllDoesNotLetType3MaskUnembeddedFontWithSameBaseFont() throws Exception {
        assumeTrue(PdfFontAuditor.inventoryAvailable(), "native font inventory unavailable");
        byte[] input = sharedType3AndTrueTypePdf();

        try (PdfDocument doc = PdfDocument.open(input)) {
            PdfFontAuditor.AuditReport report = PdfFontAuditor.auditAll(doc);
            assertTrue(report.nonEmbeddedFonts().stream()
                            .anyMatch(font -> "SharedFont".equals(font.baseName())),
                    "an unembedded TrueType sharing a Type 3 /BaseFont must stay non-embedded: "
                            + report.nonEmbeddedFonts());
        }
    }

    @Test
    void legacyReplaceStreamLeavesProgramlessFontsAlone() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        FontProgram source = findEmbeddedFont(
                Files.readAllBytes(Path.of(PdfFontEmbedderTest.class
                        .getResource("/pdfs/general/basic-text.pdf").toURI())), "ArialMT");
        assertNotNull(source, "fixture must contain ArialMT");
        byte[] program = source.data().clone();
        program[program.length - 1] ^= 0x55;
        byte[] input = sharedBaseFontPdf(source.baseName(), source.data());
        byte[] output = QpdfLib.replaceFontStream(input, source.baseName(), program);
        try (PDDocument pdf = Loader.loadPDF(output)) {
            PDResources resources = pdf.getPage(0).getResources();
            var withStream = resources.getFont(COSName.getPDFName("F1")).getFontDescriptor();
            var withoutStream = resources.getFont(COSName.getPDFName("F2")).getFontDescriptor();
            assertNotNull(withStream);
            assertNotNull(withoutStream);
            assertTrue(withStream.getFontFile2() != null, "the existing stream must be replaced");
            assertArrayEquals(program, withStream.getFontFile2().createInputStream().readAllBytes());
            assertTrue(withoutStream.getFontFile2() == null
                            && withoutStream.getFontFile3() == null
                            && withoutStream.getFontFile() == null,
                    "the compatibility export must not embed a font that had no program");
        }
    }

    @Test
    void legacyReplaceStreamSkipsProgramlessMacExpertFont() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        FontProgram source = findEmbeddedFont(
                Files.readAllBytes(Path.of(PdfFontEmbedderTest.class
                        .getResource("/pdfs/general/basic-text.pdf").toURI())), "ArialMT");
        assertNotNull(source, "fixture must contain ArialMT");
        byte[] input;
        try (PDDocument pdf = Loader.loadPDF(sharedBaseFontPdf(source.baseName(), source.data()))) {
            pdf.getPage(0).getResources().getFont(COSName.getPDFName("F2")).getCOSObject()
                    .setItem(COSName.ENCODING, COSName.MAC_EXPERT_ENCODING);
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            input = out.toByteArray();
        }
        // The programless font is out of scope for a stream replacement, so it must not fail the call.
        byte[] output = QpdfLib.replaceFontStream(input, source.baseName(), source.data());
        try (PDDocument pdf = Loader.loadPDF(output)) {
            assertNotNull(pdf.getPage(0).getResources().getFont(COSName.getPDFName("F1"))
                    .getFontDescriptor().getFontFile2());
        }
    }

    private static byte[] identityCidPdf(String baseFont, String toUnicodeEntries, int... widthCids)
            throws Exception {
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            pdf.addPage(page);
            COSDictionary font = identityCidFont(baseFont);
            COSDictionary descendant = (COSDictionary) ((COSArray) font.getDictionaryObject(
                    COSName.DESCENDANT_FONTS)).getObject(0);
            if (widthCids.length > 0) {
                COSArray widths = new COSArray();
                for (int cid : widthCids) {
                    widths.add(COSInteger.get(cid));
                    COSArray range = new COSArray();
                    range.add(COSInteger.get(500));
                    widths.add(range);
                }
                descendant.setItem(COSName.W, widths);
            }
            if (toUnicodeEntries != null) {
                String entries = toUnicodeEntries.strip();
                String body = entries.contains("beginbfchar") || entries.contains("beginbfrange")
                        ? entries
                        : ("%d beginbfchar\n%s\nendbfchar")
                                .formatted(entries.split("\\s*\n\\s*").length, entries);
                COSStream toUnicode = new COSStream();
                try (OutputStream out = toUnicode.createOutputStream()) {
                    out.write(("""
                            /CIDInit /ProcSet findresource begin
                            12 dict begin
                            begincmap
                            /CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def
                            /CMapName /Adobe-Identity-UCS def
                            /CMapType 2 def
                            1 begincodespacerange
                            <0000> <FFFF>
                            endcodespacerange
                            %s
                            endcmap
                            CMapName currentdict /CMap defineresource pop
                            end
                            end
                            """.formatted(body)).getBytes(StandardCharsets.US_ASCII));
                }
                font.setItem(COSName.TO_UNICODE, toUnicode);
            }
            COSDictionary fonts = new COSDictionary();
            fonts.setItem("F1", font);
            COSDictionary resources = new COSDictionary();
            resources.setItem(COSName.FONT, fonts);
            page.setResources(new PDResources(resources));
            page.setContents(new PDStream(pdf, new ByteArrayInputStream(
                    "BT /F1 12 Tf 72 700 Td <0001> Tj ET"
                            .getBytes(StandardCharsets.US_ASCII))));
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    private static byte[] contentArrayCidPdf(String baseFont, String toUnicodeEntries)
            throws Exception {
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            pdf.addPage(page);
            COSDictionary font = identityCidFont(baseFont);
            COSDictionary descendant = (COSDictionary) ((COSArray) font.getDictionaryObject(
                    COSName.DESCENDANT_FONTS)).getObject(0);
            COSArray widths = new COSArray();
            for (int cid : new int[] {0x24, 0x25, 0x26}) {
                widths.add(COSInteger.get(cid));
                COSArray range = new COSArray();
                range.add(COSInteger.get(500));
                widths.add(range);
            }
            descendant.setItem(COSName.W, widths);

            String entries = toUnicodeEntries.strip();
            String body = entries.contains("beginbfchar") || entries.contains("beginbfrange")
                    ? entries
                    : ("%d beginbfchar\n%s\nendbfchar")
                            .formatted(entries.split("\\s*\n\\s*").length, entries);
            COSStream toUnicode = new COSStream();
            try (OutputStream out = toUnicode.createOutputStream()) {
                out.write(("""
                        /CIDInit /ProcSet findresource begin
                        12 dict begin
                        begincmap
                        /CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def
                        /CMapName /Adobe-Identity-UCS def
                        /CMapType 2 def
                        1 begincodespacerange
                        <0000> <FFFF>
                        endcodespacerange
                        %s
                        endcmap
                        CMapName currentdict /CMap defineresource pop
                        end
                        end
                        """.formatted(body)).getBytes(StandardCharsets.US_ASCII));
            }
            font.setItem(COSName.TO_UNICODE, toUnicode);

            COSDictionary fonts = new COSDictionary();
            fonts.setItem("F1", font);
            COSDictionary resources = new COSDictionary();
            resources.setItem(COSName.FONT, fonts);
            page.setResources(new PDResources(resources));

            COSArray contents = new COSArray();
            contents.add(new PDStream(pdf, new ByteArrayInputStream(
                    "BT /F1 12 Tf <0024> Tj".getBytes(StandardCharsets.US_ASCII))).getCOSObject());
            contents.add(new PDStream(pdf, new ByteArrayInputStream(
                    "<0025> Tj ET".getBytes(StandardCharsets.US_ASCII))).getCOSObject());
            page.getCOSObject().setItem(COSName.CONTENTS, contents);

            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    private static COSDictionary identityCidFont(String baseFont) {
        COSDictionary descriptor = new COSDictionary();
        descriptor.setItem(COSName.TYPE, COSName.FONT_DESC);
        descriptor.setName(COSName.FONT_NAME, baseFont);
        descriptor.setInt(COSName.FLAGS, 4);
        descriptor.setItem(COSName.FONT_BBOX, new COSArray());
        descriptor.setInt(COSName.ITALIC_ANGLE, 0);
        descriptor.setInt(COSName.ASCENT, 900);
        descriptor.setInt(COSName.DESCENT, -200);
        descriptor.setInt(COSName.CAP_HEIGHT, 700);
        descriptor.setInt(COSName.STEM_V, 80);
        COSDictionary cidSystemInfo = new COSDictionary();
        cidSystemInfo.setString(COSName.REGISTRY, "Adobe");
        cidSystemInfo.setString(COSName.ORDERING, "Identity");
        cidSystemInfo.setInt(COSName.SUPPLEMENT, 0);
        COSDictionary descendant = new COSDictionary();
        descendant.setItem(COSName.TYPE, COSName.FONT);
        descendant.setItem(COSName.SUBTYPE, COSName.CID_FONT_TYPE2);
        descendant.setName(COSName.BASE_FONT, baseFont);
        descendant.setItem(COSName.CIDSYSTEMINFO, cidSystemInfo);
        descendant.setInt(COSName.DW, 1000);
        descendant.setItem(COSName.FONT_DESC, descriptor);
        COSArray descendants = new COSArray();
        descendants.add(descendant);
        COSDictionary font = new COSDictionary();
        font.setItem(COSName.TYPE, COSName.FONT);
        font.setItem(COSName.SUBTYPE, COSName.TYPE0);
        font.setName(COSName.BASE_FONT, baseFont);
        font.setItem(COSName.ENCODING, COSName.IDENTITY_H);
        font.setItem(COSName.DESCENDANT_FONTS, descendants);
        return font;
    }

    private static COSDictionary identityCidFont(PDDocument pdf) {
        COSDictionary resources = pdf.getPage(0).getResources().getCOSObject();
        COSDictionary fonts = (COSDictionary) resources.getDictionaryObject(COSName.FONT);
        return (COSDictionary) fonts.getDictionaryObject(COSName.getPDFName("F1"));
    }

    private static COSDictionary identityCidDescendant(PDDocument pdf) {
        COSArray descendants = (COSArray) identityCidFont(pdf)
                .getDictionaryObject(COSName.DESCENDANT_FONTS);
        return (COSDictionary) descendants.getObject(0);
    }

    private static byte[] sharedType3AndTrueTypePdf() throws Exception {
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            pdf.addPage(page);

            COSDictionary type3 = new COSDictionary();
            type3.setItem(COSName.TYPE, COSName.FONT);
            type3.setItem(COSName.SUBTYPE, COSName.TYPE3);
            type3.setName(COSName.BASE_FONT, "SharedFont");
            type3.setItem(COSName.CHAR_PROCS, new COSDictionary());
            COSDictionary encoding = new COSDictionary();
            encoding.setItem(COSName.TYPE, COSName.ENCODING);
            encoding.setItem(COSName.DIFFERENCES, new COSArray());
            type3.setItem(COSName.ENCODING, encoding);
            type3.setInt(COSName.FIRST_CHAR, 0);
            type3.setInt(COSName.LAST_CHAR, 0);
            COSArray widths = new COSArray();
            widths.add(COSInteger.get(0));
            type3.setItem(COSName.WIDTHS, widths);
            COSArray bbox = new COSArray();
            for (int value : new int[] {0, 0, 0, 0}) bbox.add(COSInteger.get(value));
            type3.setItem(COSName.FONT_BBOX, bbox);
            COSArray matrix = new COSArray();
            matrix.add(new COSFloat(0.001f));
            matrix.add(COSInteger.get(0));
            matrix.add(COSInteger.get(0));
            matrix.add(new COSFloat(0.001f));
            matrix.add(COSInteger.get(0));
            matrix.add(COSInteger.get(0));
            type3.setItem(COSName.FONT_MATRIX, matrix);

            COSDictionary trueType = new COSDictionary();
            trueType.setItem(COSName.TYPE, COSName.FONT);
            trueType.setItem(COSName.SUBTYPE, COSName.TRUE_TYPE);
            trueType.setName(COSName.BASE_FONT, "SharedFont");
            trueType.setItem(COSName.ENCODING, COSName.WIN_ANSI_ENCODING);

            COSDictionary fonts = new COSDictionary();
            fonts.setItem(COSName.getPDFName("F1"), type3);
            fonts.setItem(COSName.getPDFName("F2"), trueType);
            COSDictionary resources = new COSDictionary();
            resources.setItem(COSName.FONT, fonts);
            page.setResources(new PDResources(resources));

            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    @Test
    void acceptsBareCffProgramMagic() {
        byte[] cff = {(byte) 0x01, 0, (byte) 0x04, (byte) 0x04, 0, 0, 0, 0};
        assertTrue(PdfFontAuditor.looksLikeFontProgram(cff),
                "bare CFF programs begin with 01 00 04 04");
    }

    @Test
    void replacesCorruptEmbeddedFontProgram() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] program;
        try (InputStream in = liberationSansStream()) {
            program = in.readAllBytes();
        }
        byte[] pdf = sharedBaseFontPdf("LiberationSans", program);
        try (PDDocument doc = Loader.loadPDF(pdf)) {
            COSDictionary font = doc.getPage(0).getResources()
                    .getFont(COSName.getPDFName("F1")).getCOSObject();
            COSDictionary descriptor =
                    (COSDictionary) font.getDictionaryObject(COSName.FONT_DESC);
            assertNotNull(descriptor);
            PDStream corrupt = new PDStream(doc, new ByteArrayInputStream(new byte[] {1, 2, 3, 4}));
            descriptor.setItem(COSName.FONT_FILE2, corrupt.getCOSObject());
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            doc.save(out);
            pdf = out.toByteArray();
        }
        assertTrue(PdfFontAuditor.corruptEmbeddedKeys(pdf).contains("LiberationSans"),
                "fixture must expose a corrupt embedded program");

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(pdf);

        assertTrue(result.embedded().contains("LiberationSans"), result.statuses().toString());
        assertTrue(result.unresolved().isEmpty(), result.unresolved().toString());
        assertTrue(PdfFontAuditor.corruptEmbeddedKeys(result.pdf()).isEmpty(),
                "corrupt program must be replaced");
        try (PdfDocument doc = PdfDocument.open(result.pdf());
                PdfPage page = doc.page(0)) {
            assertTrue(page.extractText().contains("Hello"), page.extractText());
        }
    }

    private static byte[] sharedBaseFontPdf(String baseFont, byte[] program) throws Exception {
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            pdf.addPage(page);
            COSDictionary fonts = new COSDictionary();
            for (String key : new String[] {"F1", "F2"}) {
                COSDictionary descriptor = new COSDictionary();
                descriptor.setItem(COSName.TYPE, COSName.FONT_DESC);
                descriptor.setName(COSName.FONT_NAME, baseFont);
                descriptor.setInt(COSName.FLAGS, 32);
                if ("F1".equals(key)) {
                    descriptor.setItem(COSName.FONT_FILE2,
                            new PDStream(pdf, new ByteArrayInputStream(program)).getCOSObject());
                }
                COSDictionary font = new COSDictionary();
                font.setItem(COSName.TYPE, COSName.FONT);
                font.setItem(COSName.SUBTYPE, COSName.TRUE_TYPE);
                font.setName(COSName.BASE_FONT, baseFont);
                font.setItem(COSName.ENCODING, COSName.WIN_ANSI_ENCODING);
                font.setItem(COSName.FONT_DESC, descriptor);
                fonts.setItem(key, font);
            }
            COSDictionary resources = new COSDictionary();
            resources.setItem(COSName.FONT, fonts);
            page.setResources(new PDResources(resources));
            page.setContents(new PDStream(pdf, new ByteArrayInputStream(
                    "BT /F1 12 Tf 40 700 Td (Hello) Tj /F2 12 Tf (World) Tj ET"
                            .getBytes(StandardCharsets.US_ASCII))));
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    private static COSDictionary differencesFont(String glyphName) {
        COSDictionary font = new COSDictionary();
        font.setItem(COSName.TYPE, COSName.FONT);
        font.setItem(COSName.SUBTYPE, COSName.TYPE1);
        font.setName(COSName.BASE_FONT, "Helvetica");
        COSDictionary encoding = new COSDictionary();
        COSArray differences = new COSArray();
        differences.add(COSInteger.get(0xE9));
        differences.add(COSName.getPDFName(glyphName));
        encoding.setItem(COSName.DIFFERENCES, differences);
        font.setItem(COSName.ENCODING, encoding);
        font.setItem(COSName.FONT_DESC, new COSDictionary());
        return font;
    }

    @Test
    void missingTrueTypeWithoutEncodingKeepsBuiltInMappingAndAddsToUnicode() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] input = missingSimpleTrueTypePdf("ArialMT", false);

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input);

        assertTrue(result.embedded().contains("ArialMT"), "Arial substitute must be installed: " + result);
        try (PDDocument pdf = Loader.loadPDF(result.pdf())) {
            COSDictionary font = pdf.getPage(0).getResources()
                    .getFont(COSName.getPDFName("F1")).getCOSObject();
            assertTrue(font.getDictionaryObject(COSName.TO_UNICODE) instanceof COSStream,
                    "a font without /Encoding needs a ToUnicode map");
            var encoding = font.getDictionaryObject(COSName.ENCODING);
            boolean winAnsi = COSName.WIN_ANSI_ENCODING.equals(encoding)
                    || (encoding instanceof COSDictionary dict
                            && COSName.WIN_ANSI_ENCODING.equals(
                                    dict.getDictionaryObject(COSName.BASE_ENCODING)));
            assertTrue(winAnsi,
                    "PDF/UA 7.21.6 requires WinAnsi for a non-symbolic TrueType substitute");
            COSArray widths = (COSArray) font.getDictionaryObject(COSName.WIDTHS);
            assertNotNull(widths, "missing /Widths must be synthesized");
            assertEquals(256, widths.size(), "/Widths must cover the simple-font code range");
            assertTrue(widths.getInt(0x48) > 0, "code H must have a positive advance");
        }
        try (PdfDocument pdf = PdfDocument.open(result.pdf());
                PdfPage page = pdf.page(0)) {
            assertEquals("Hello", page.extractText().strip(),
                    "built-in code mapping must preserve the text");
        }
    }

    private static byte[] missingSimpleTrueTypePdf(String baseFont, boolean withWidths)
            throws IOException {
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            pdf.addPage(page);
            COSDictionary descriptor = new COSDictionary();
            descriptor.setItem(COSName.TYPE, COSName.getPDFName("FontDescriptor"));
            descriptor.setName(COSName.FONT_NAME, baseFont);
            descriptor.setInt(COSName.FLAGS, 32);

            COSDictionary font = new COSDictionary();
            font.setItem(COSName.TYPE, COSName.FONT);
            font.setName(COSName.SUBTYPE, "TrueType");
            font.setName(COSName.BASE_FONT, baseFont);
            font.setItem(COSName.FONT_DESC, descriptor);
            if (withWidths) {
                font.setInt(COSName.FIRST_CHAR, 'H');
                font.setInt(COSName.LAST_CHAR, 'H');
                COSArray widths = new COSArray();
                widths.add(COSInteger.get(700));
                font.setItem(COSName.WIDTHS, widths);
            }

            COSDictionary fonts = new COSDictionary();
            fonts.setItem("F1", font);
            COSDictionary resources = new COSDictionary();
            resources.setItem(COSName.FONT, fonts);
            page.setResources(new PDResources(resources));
            page.setContents(new PDStream(pdf, new ByteArrayInputStream(
                    "BT /F1 12 Tf 72 700 Td (Hello) Tj ET".getBytes(StandardCharsets.US_ASCII))));
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    @Test
    void missingSimpleFontRewritesProducerWidthsFromSubstitute() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] input = missingSimpleTrueTypePdf("ArialMT", true);

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input);

        try (PDDocument pdf = Loader.loadPDF(result.pdf())) {
            COSDictionary font = pdf.getPage(0).getResources()
                    .getFont(COSName.getPDFName("F1")).getCOSObject();
            COSArray widths = (COSArray) font.getDictionaryObject(COSName.WIDTHS);
            assertNotNull(widths);
            int firstChar = font.getInt(COSName.FIRST_CHAR, 0);
            int width = widths.getInt('H' - firstChar);
            assertNotEquals(700, width,
                    "a substitute program must replace widths that do not match its advances");
            assertTrue(width > 0, "the substitute must retain a positive H advance");
        }
    }

    @Test
    void inventoryFindsFontsInsideSoftMaskGroups() throws Exception {
        assumeTrue(PdfFontAuditor.inventoryAvailable(), "native font inventory unavailable");
        byte[] input = softMaskFontPdf();
        try (PdfDocument doc = PdfDocument.open(input)) {
            assertTrue(PdfFontAuditor.inventory(doc).stream()
                            .anyMatch(font -> "ArialMT".equals(font.baseName())),
                    "a font used by a soft-mask group must be part of the inventory");
            assertTrue(PdfFontAuditor.hasNonEmbeddedFonts(doc),
                    "PDF/X and PDF/UA font checks must see soft-mask fonts");
        }
    }

    private static byte[] softMaskFontPdf() throws IOException {
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            pdf.addPage(page);

            COSDictionary font = new COSDictionary();
            font.setItem(COSName.TYPE, COSName.FONT);
            font.setName(COSName.SUBTYPE, "TrueType");
            font.setName(COSName.BASE_FONT, "ArialMT");

            COSDictionary fonts = new COSDictionary();
            fonts.setItem("F1", font);
            COSDictionary groupResources = new COSDictionary();
            groupResources.setItem(COSName.FONT, fonts);

            COSStream group = new COSStream();
            group.setItem(COSName.TYPE, COSName.XOBJECT);
            group.setItem(COSName.SUBTYPE, COSName.FORM);
            group.setItem(COSName.BBOX, new PDRectangle(0, 0, 200, 200).getCOSArray());
            group.setItem(COSName.RESOURCES, groupResources);
            try (OutputStream out = group.createOutputStream()) {
                out.write("BT /F1 12 Tf 20 100 Td (X) Tj ET".getBytes(StandardCharsets.US_ASCII));
            }

            COSDictionary smask = new COSDictionary();
            smask.setItem(COSName.S, COSName.ALPHA);
            smask.setItem(COSName.getPDFName("G"), group);
            COSDictionary gs = new COSDictionary();
            gs.setItem(COSName.getPDFName("SMask"), smask);
            COSDictionary extGStates = new COSDictionary();
            extGStates.setItem("GS1", gs);

            COSDictionary resources = new COSDictionary();
            resources.setItem(COSName.EXT_G_STATE, extGStates);
            page.setResources(new PDResources(resources));
            page.setContents(new PDStream(pdf, new ByteArrayInputStream(
                    "/GS1 gs".getBytes(StandardCharsets.US_ASCII))));

            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    @Test
    void missingFontDescriptorFailsInsteadOfReturningTheInput() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        Path source = Path.of(PdfFontEmbedderTest.class.getResource("/pdfs/general/minimal.pdf")
                .toURI());
        byte[] input = Files.readAllBytes(source);
        assertTrue(PdfFontEmbedder.isAvailable());
        assertThrows(JPDFiumException.class,
                () -> PdfFontEmbedder.embed(input,
                        Map.of("DefinitelyNotInTheDocument", new byte[] {1, 2, 3})));
    }

    @Test
    void signedDocumentIsRefused() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        byte[] signedPdf;
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage();
            pdf.addPage(page);
            var sigDict = new COSDictionary();
            sigDict.setItem(COSName.TYPE, COSName.getPDFName("Sig"));
            var byteRange = new COSArray();
            byteRange.add(COSInteger.get(0));
            byteRange.add(COSInteger.get(100));
            byteRange.add(COSInteger.get(200));
            byteRange.add(COSInteger.get(300));
            sigDict.setItem(COSName.getPDFName("ByteRange"), byteRange);
            pdf.getDocumentCatalog().getCOSObject().setItem(COSName.getPDFName("MockSig"), sigDict);
            ByteArrayOutputStream baos = new ByteArrayOutputStream();
            pdf.save(baos);
            signedPdf = baos.toByteArray();
        }
        JPDFiumException ex = assertThrows(JPDFiumException.class,
                () -> PdfFontEmbedder.embed(signedPdf, Map.of("AnyFont", new byte[] {1, 2, 3})));
        assertTrue(ex.getMessage().contains("signatures") || ex.getMessage().contains("ByteRange"), ex.getMessage());
    }

    @Test
    void signedDocumentIsEmbeddedWhenStripSignaturesTrue() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        Path source = Path.of(PdfFontEmbedderTest.class.getResource("/pdfs/general/basic-text.pdf").toURI());
        byte[] input = Files.readAllBytes(source);
        FontProgram font = findEmbeddedFont(input);
        assertNotNull(font);

        byte[] signedPdf;
        try (PDDocument pdf = Loader.loadPDF(input)) {
            var sigDict = new COSDictionary();
            sigDict.setItem(COSName.TYPE, COSName.getPDFName("Sig"));
            var byteRange = new COSArray();
            byteRange.add(COSInteger.get(0));
            byteRange.add(COSInteger.get(100));
            byteRange.add(COSInteger.get(200));
            byteRange.add(COSInteger.get(300));
            sigDict.setItem(COSName.getPDFName("ByteRange"), byteRange);
            pdf.getDocumentCatalog().getCOSObject().setItem(COSName.getPDFName("MockSig"), sigDict);
            ByteArrayOutputStream baos = new ByteArrayOutputStream();
            pdf.save(baos);
            signedPdf = baos.toByteArray();
        }

        assertThrows(JPDFiumException.class,
                () -> PdfFontEmbedder.embed(signedPdf, Map.of(font.baseName(), font.data()), false));

        byte[] out = PdfFontEmbedder.embed(signedPdf, Map.of(font.baseName(), font.data()), true);
        assertNotNull(out);
        assertFalse(new String(out, StandardCharsets.ISO_8859_1).contains("/ByteRange"));

        try (PdfDocument doc = PdfDocument.open(out)) {
            assertEquals(1, doc.pageCount());
            try (PdfPage page = doc.page(0)) {
                assertNotNull(page.renderImage());
            }
        }
    }

    @Test
    @EnabledIfSystemProperty(named = "jpdfium.safedocs.dir", matches = ".+")
    void stripsSignaturesFromSafeDocsCorpus() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        List<String> safeDocPaths = List.of(
                "pdfs/1000/1000005.pdf",
                "pdfs/2200/2200006.pdf",
                "pdfs/2800/2800000.pdf",
                "pdfs/5200/5200000.pdf",
                "pdfs/5800/5800009.pdf",
                "pdfs/6600/6600009.pdf",
                "pdfs/7800/7800004.pdf",
                "pdfs/0000/0000020.pdf");
        Path safeBase = Path.of(System.getProperty("jpdfium.safedocs.dir"));
        assumeTrue(Files.isDirectory(safeBase), "SafeDocs directory not found: " + safeBase);
        int tested = 0;
        for (String rel : safeDocPaths) {
            Path safeDoc = safeBase.resolve(rel);
            if (!Files.isRegularFile(safeDoc)) continue;
            tested++;
            byte[] safeBytes = Files.readAllBytes(safeDoc);
            assertThrows(JPDFiumException.class, () -> PdfFontEmbedder.embedMissing(safeBytes, false));
            var res = PdfFontEmbedder.embedMissing(safeBytes, true);
            assertNotNull(res.pdf());
            assertFalse(res.embedded().isEmpty());
            assertFalse(new String(res.pdf(), StandardCharsets.ISO_8859_1).contains("/ByteRange"));
            try (PdfDocument doc = PdfDocument.open(res.pdf())) {
                assertTrue(doc.pageCount() > 0);
                try (PdfPage page = doc.page(0)) {
                    assertNotNull(page.renderImage());
                }
            }
        }
        assertTrue(tested > 0, "No SafeDocs test PDFs found under " + safeBase);
    }

    @Test
    void fontDataIsAppliedOnInMemoryOverloads() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        Path source = Path.of(PdfFontEmbedderTest.class.getResource("/pdfs/general/basic-text.pdf").toURI());
        byte[] input = Files.readAllBytes(source);
        FontProgram font = findEmbeddedFont(input);
        assertNotNull(font);
        byte[] dummyFont = new byte[font.data().length];
        System.arraycopy(font.data(), 0, dummyFont, 0, font.data().length);
        dummyFont[dummyFont.length - 1] ^= 0x33;

        PdfXOptions options = PdfXOptions.builder()
                .standard(PdfXStandard.PDF_X_4)
                .useCompactCmyk()
                .title("Memory Font Data")
                .fontData(Map.of(font.baseName(), dummyFont))
                .requireEmbeddedFonts(false)
                .build();

        // 1. byte[] overload
        byte[] outBytes = PdfXConverter.applyMetadata(input, options);
        boolean verified1 = false;
        try (PDDocument pdf = Loader.loadPDF(outBytes)) {
            assertNotNull(pdf.getDocumentCatalog().getMetadata(),
                    "XMP metadata must survive font replacement");
            String xmp = new String(pdf.getDocumentCatalog().getMetadata().toByteArray(),
                    StandardCharsets.UTF_8);
            assertTrue(xmp.contains("Memory Font Data"),
                    "XMP title must survive font replacement");
            assertFalse(pdf.getDocumentCatalog().getOutputIntents().isEmpty(),
                    "output intent must survive font replacement");
            PDResources resources = pdf.getPage(0).getResources();
            for (COSName name : resources.getFontNames()) {
                PDFont f = resources.getFont(name);
                var desc = f.getFontDescriptor();
                if (desc != null && desc.getFontFile2() != null && f.getName().equals(font.baseName())) {
                    assertEquals(dummyFont.length, desc.getFontFile2().getCOSObject().getInt(COSName.LENGTH1),
                            "Length1 on byte[] path must match replacement font data");
                    verified1 = true;
                }
            }
        }
        assertTrue(verified1, "font replacement must be verified on byte[] overload");

        // 2. PdfDocument overload
        boolean verified2 = false;
        try (PdfDocument srcDoc = PdfDocument.open(input);
                PdfDocument resDoc = PdfXConverter.applyMetadata(srcDoc, options)) {
            byte[] outDocBytes = resDoc.saveBytes();
            try (PDDocument pdf = Loader.loadPDF(outDocBytes)) {
                assertNotNull(pdf.getDocumentCatalog().getMetadata(),
                        "XMP metadata must survive font replacement on PdfDocument overload");
                String xmp = new String(pdf.getDocumentCatalog().getMetadata().toByteArray(),
                        StandardCharsets.UTF_8);
                assertTrue(xmp.contains("Memory Font Data"),
                        "XMP title must survive font replacement on PdfDocument overload");
                assertFalse(pdf.getDocumentCatalog().getOutputIntents().isEmpty(),
                        "output intent must survive font replacement on PdfDocument overload");
                PDResources resources = pdf.getPage(0).getResources();
                for (COSName name : resources.getFontNames()) {
                    PDFont f = resources.getFont(name);
                    var desc = f.getFontDescriptor();
                    if (desc != null && desc.getFontFile2() != null && f.getName().equals(font.baseName())) {
                        assertEquals(dummyFont.length, desc.getFontFile2().getCOSObject().getInt(COSName.LENGTH1),
                                "Length1 on PdfDocument path must match replacement font data");
                        verified2 = true;
                    }
                }
            }
        }
        assertTrue(verified2, "font replacement must be verified on PdfDocument overload");
    }

    @Test
    void bundledFallbacksResolveKnownFamilyAliases(@TempDir Path empty) {
        PdfFontEmbedder.FontStatus calibri = PdfFontEmbedder.diagnose("Calibri", empty);
        assertTrue(calibri.resolved(), calibri.reason());
        assertTrue(calibri.source().endsWith("Carlito-Regular.ttf.xz"), calibri.source());
        assertEquals(0, calibri.fsType());

        PdfFontEmbedder.FontStatus arialItalic = PdfFontEmbedder.diagnose("Arial-ItalicMT", empty);
        assertTrue(arialItalic.resolved(), arialItalic.reason());
        assertTrue(arialItalic.source().endsWith("LiberationSans-Italic.ttf.xz"),
                arialItalic.source());

        PdfFontEmbedder.FontStatus cambria = PdfFontEmbedder.diagnose("Cambria-Bold", empty);
        assertTrue(cambria.resolved(), cambria.reason());
        assertTrue(cambria.source().endsWith("Caladea-Bold.ttf.xz"), cambria.source());

        PdfFontEmbedder.FontStatus simSun = PdfFontEmbedder.diagnose("SimSun", empty);
        assertTrue(simSun.resolved(), simSun.reason());
        assertTrue(simSun.source().endsWith("DroidSansFallbackFull.ttf.xz"), simSun.source());

        PdfFontEmbedder.FontStatus arabic = PdfFontEmbedder.diagnose("TraditionalArabic", empty);
        assertTrue(arabic.resolved(), arabic.reason());
        assertTrue(arabic.source().endsWith("NotoSansArabic-Regular.ttf.xz"), arabic.source());

        PdfFontEmbedder.FontStatus fangSong = PdfFontEmbedder.diagnose("\u00b7\u00c2\u00cb\u00ce_GB2312", empty);
        assertTrue(fangSong.resolved(), fangSong.reason());
        assertTrue(fangSong.source().endsWith("DroidSansFallbackFull.ttf.xz"), fangSong.source());

        PdfFontEmbedder.FontStatus swiss = PdfFontEmbedder.diagnose("SWISS_742_BOLD__TM_", empty);
        assertTrue(swiss.resolved(), swiss.reason());
        assertTrue(swiss.source().endsWith("LiberationSans-Bold.ttf.xz"), swiss.source());

        PdfFontEmbedder.FontStatus goNoto = PdfFontEmbedder.diagnose("AGVOXM+GoNotoCurrent-Regular-Regular", empty);
        assertTrue(goNoto.resolved(), goNoto.reason());
        assertTrue(goNoto.source().endsWith("DroidSansFallbackFull.ttf.xz"), goNoto.source());
    }

    @Test
    void safeIdentityCidFontsEmbedWithBundledFallbacks() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        byte[] input = identityCidPdf("ArialMT", "<0001> <0041>");
        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input);
        assertTrue(result.unresolved().isEmpty(), "unresolved: " + result.unresolved());
        assertTrue(result.statuses().stream().allMatch(PdfFontEmbedder.FontStatus::resolved),
                "statuses: " + result.statuses());
        assertTrue(result.embedded().contains("ArialMT"), "Arial alias must resolve: " + result);
        try (PdfDocument after = PdfDocument.open(result.pdf());
                PdfPage page = after.page(0)) {
            assertFalse(page.extractText().isBlank(),
                    "safe CID embedding must keep extractable text");
        }
    }

    private static byte[] unsupportedPredefinedCmap() throws Exception {
        byte[] input = Files.readAllBytes(Path.of(PdfFontEmbedderTest.class
                .getResource("/pdfs/general/90ms_rksj_h_sample.pdf").toURI()));
        return new String(input, StandardCharsets.ISO_8859_1)
                .replace("/90ms-RKSJ-H", "/90pv-RKSJ-H")
                .getBytes(StandardCharsets.ISO_8859_1);
    }

    @Test
    void unsafeCidFontsAreReportedInsteadOfSubstituted() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        byte[] input = unsupportedPredefinedCmap();
        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input);
        assertFalse(result.embedded().contains("HeiseiMin-W3"),
                "predefined-CMap CID fonts must not be substituted: " + result);
        assertTrue(result.statuses().stream().anyMatch(status ->
                        "HeiseiMin-W3".equals(status.baseName())
                                && status.reason().contains("CID encoding")),
                "statuses: " + result.statuses());
        try (PdfDocument doc = PdfDocument.open(result.pdf())) {
            assertTrue(PdfFontAuditor.inventory(doc).stream().anyMatch(font ->
                            "HeiseiMin-W3".equals(font.baseName()) && !font.embedded()),
                    "the unsafe CID font must remain unembedded");
        }
    }

    @Test
    void strictEmbeddingFailsOnPredefinedCmapFont() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        byte[] input = unsupportedPredefinedCmap();
        JPDFiumException error = assertThrows(JPDFiumException.class,
                () -> PdfFontEmbedder.embedMissingStrict(input));
        assertTrue(error.getMessage().contains("HeiseiMin-W3"), error.getMessage());
    }

    @Test
    void missingIdentityCidFontRewritesWidthsFromSubstitute() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] input = identityCidPdf("ArialMT", "<0001> <0041>", 1, 1);

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input);

        assertTrue(result.unresolved().isEmpty(), "unresolved: " + result.unresolved());
        try (PDDocument pdf = Loader.loadPDF(result.pdf())) {
            COSDictionary descendant = identityCidDescendant(pdf);
            COSArray widths = (COSArray) descendant.getDictionaryObject(COSName.W);
            assertNotNull(widths, "the substitute CID font needs a /W array");
            assertEquals(1, widths.getInt(0), "the used CID must stay keyed by CID");
            COSArray run = (COSArray) widths.getObject(1);
            assertNotEquals(500, run.getInt(0),
                    "the producer width must be replaced by the substitute advance");
            assertTrue(run.getInt(0) > 0, "the substitute must keep a positive advance");
        }
    }

    @Test
    void utf8NameBytesProduceDecodedLookupKey() {
        assertTrue(PdfFontEmbedder.nameKeys("Caf\u00c3\u00a9").contains("café"),
                "UTF-8 name bytes must also resolve as decoded text");
    }

    @Test
    void missingFontReportsNoCandidate() {
        PdfFontEmbedder.FontStatus status = PdfFontEmbedder.diagnose("DefinitelyNotAFontFamily");
        assertFalse(status.resolved());
        assertEquals("no matching font", status.reason());
    }

    @Test
    void normalizedKeysKeepResolverSemantics() {
        assertEquals("helvetica", PdfFontEmbedder.key("Helvetica"));
        assertEquals("helvetica", PdfFontEmbedder.key("/Helvetica"));
        assertEquals("helvetica", PdfFontEmbedder.key("ABCDEF+Helvetica"));
        assertEquals("arialbold", PdfFontEmbedder.key("Arial-BoldMT"));
        assertEquals("arialbold", PdfFontEmbedder.key("Arial-Boldmt"));
        assertEquals("arialbolditalic", PdfFontEmbedder.key("Arial-BoldItalicPS"));
        assertEquals("arialitalic", PdfFontEmbedder.key("Arial-Oblique"));
        assertEquals("timesnewroman", PdfFontEmbedder.key("TimesNewRomanPSMT"));
        assertEquals("liberationserif", PdfFontEmbedder.key("LiberationSerif-Regular"));
        assertEquals("couriernew", PdfFontEmbedder.key("CourierNew,Roman"));
    }

    @Test
    void auditAllReportsUnusedResourceFonts() throws Exception {
        assumeTrue(PdfFontAuditor.inventoryAvailable(), "native font inventory unavailable");
        Path source = Path.of(PdfFontEmbedderTest.class.getResource("/pdfs/general/irs_1099m.pdf")
                .toURI());
        byte[] input = Files.readAllBytes(source);
        try (PdfDocument doc = PdfDocument.open(input)) {
            List<PdfFontAuditor.FontResource> resources = PdfFontAuditor.inventory(doc);
            assertTrue(resources.stream().anyMatch(resource ->
                            "Helvetica".equals(resource.baseName())
                                    && resource.resourceOnly() && !resource.embedded()),
                    "unused Helvetica resource must be inventoried");
            assertTrue(resources.stream().anyMatch(resource ->
                            "ZapfDingbats".equals(resource.baseName()) && !resource.embedded()),
                    "ZapfDingbats must be inventoried even when only an appearance uses it");

            PdfFontAuditor.AuditReport report = PdfFontAuditor.auditAll(doc);
            assertTrue(report.nonEmbeddedFonts().stream().anyMatch(font ->
                            "Helvetica".equals(font.baseName()) && font.pages().isEmpty()),
                    "auditAll must report the resource-only font as non-embedded");
        }
    }

    @Test
    void embedMissingEmbedsResourceOnlyFonts() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        assumeTrue(PdfFontAuditor.inventoryAvailable(), "native font inventory unavailable");
        byte[] input;
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage();
            pdf.addPage(page);
            PDResources resources = new PDResources();
            resources.put(COSName.getPDFName("Used"), new PDType1Font(Standard14Fonts.FontName.HELVETICA));
            page.setResources(resources);
            PDAcroForm acroForm = new PDAcroForm(pdf);
            PDResources defaultResources = new PDResources();
            defaultResources.put(COSName.getPDFName("Unused"),
                    new PDType1Font(Standard14Fonts.FontName.TIMES_ROMAN));
            acroForm.setDefaultResources(defaultResources);
            pdf.getDocumentCatalog().setAcroForm(acroForm);
            try (var content = new PDPageContentStream(pdf, page)) {
                content.beginText();
                content.setFont(new PDType1Font(Standard14Fonts.FontName.HELVETICA), 12);
                content.showText("used");
                content.endText();
            }
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            input = out.toByteArray();
        }

        try (PdfDocument doc = PdfDocument.open(input)) {
            PdfFontAuditor.FontResource unused = PdfFontAuditor.inventory(doc).stream()
                    .filter(resource -> "Times-Roman".equals(resource.baseName()))
                    .findFirst().orElseThrow();
            assertTrue(unused.resourceOnly(), "Times-Roman must only exist in AcroForm /DR");
            assertFalse(unused.embedded(), "the unused resource starts without a program");
            assertTrue(PdfFontAuditor.auditAll(doc).nonEmbeddedFonts().stream()
                            .anyMatch(font -> "Times-Roman".equals(font.baseName())),
                    "the unused resource must be audited even though no page draws with it");
        }

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input);
        assumeTrue(result.embedded().contains("Helvetica"), "no Helvetica substitute installed");
        assertTrue(result.embedded().contains("Times-Roman"),
                "resource-only Times-Roman must be embedded: " + result);
        assertTrue(result.unresolved().isEmpty(), "nothing should remain unresolved: " + result);
        try (PdfDocument doc = PdfDocument.open(result.pdf())) {
            assertTrue(PdfFontAuditor.auditAll(doc).nonEmbeddedFonts().isEmpty(),
                    "every font resource must carry a program after embedding");
        }
    }

    @Test
    void pageResourcesReplacePdfiumFallbackFonts() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        assumeTrue(PdfFontAuditor.inventoryAvailable(), "native font inventory unavailable");
        Path source = Path.of(PdfFontEmbedderTest.class
                .getResource("/pdfs/general/basic_ResourceDictInheritanceDemo.pdf").toURI());
        byte[] input = Files.readAllBytes(source);
        try (PdfDocument doc = PdfDocument.open(input)) {
            List<String> names = PdfFontAuditor.inventory(doc).stream()
                    .map(PdfFontAuditor.FontResource::baseName).toList();
            assertTrue(names.contains("Times-Roman"),
                    "inventory must see the page resource font: " + names);
            assertFalse(names.contains("Courier"),
                    "shadowed page-tree resources are not reachable from the page: " + names);
            List<String> missing = PdfFontAuditor.auditAll(doc).nonEmbeddedFonts().stream()
                    .map(PdfFontAuditor.FontInfo::baseName).toList();
            assertFalse(missing.contains("Helvetica"),
                    "PDFium fallback font must not be reported as a real resource: " + missing);
        }
        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input);
        assumeTrue(result.embedded().contains("Times-Roman"), "no Times substitute installed");
        assertFalse(result.unresolved().contains("Times-Roman"),
                "inherited Times-Roman must be embedded");
    }

    @Test
    void invisibleOnlyFontIsNotSubstituted() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] input;
        try (PDDocument doc = new PDDocument()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            doc.addPage(page);
            PDType1Font visible = new PDType1Font(Standard14Fonts.FontName.HELVETICA);
            PDType1Font hidden = new PDType1Font(Standard14Fonts.FontName.TIMES_ROMAN);
            try (PDPageContentStream cs = new PDPageContentStream(doc, page)) {
                cs.beginText();
                cs.setFont(visible, 14);
                cs.newLineAtOffset(72, 700);
                cs.showText("Visible text");
                cs.endText();
                cs.beginText();
                cs.setFont(hidden, 14);
                cs.newLineAtOffset(72, 680);
                cs.setRenderingMode(
                        org.apache.pdfbox.pdmodel.graphics.state.RenderingMode.NEITHER);
                cs.showText("Hidden OCR layer");
                cs.setRenderingMode(
                        org.apache.pdfbox.pdmodel.graphics.state.RenderingMode.FILL);
                cs.endText();
            }
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            doc.save(out);
            input = out.toByteArray();
        }

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input);
        assertTrue(result.embedded().contains("Helvetica"), result.statuses().toString());
        assertFalse(result.embedded().contains("Times-Roman"),
                "invisible-only font must not be embedded: " + result.statuses());
        assertTrue(result.statuses().stream().anyMatch(s ->
                        "Times-Roman".equals(s.baseName())
                                && s.reason().contains("invisible")),
                result.statuses().toString());
    }

    @Test
    void coverageGateRejectsCodepointsMissingFromCandidateFace() throws Exception {
        try (InputStream in = liberationSansStream()) {
            byte[] program = in.readAllBytes();
            boolean[] covered = FontLib.coversText(program, new int[] {'A', 0x6F22});
            assertTrue(covered[0], "Liberation must cover Latin A");
            assertFalse(covered[1],
                    "Liberation must not claim coverage for CJK U+6F22");
        }
    }

    @Test
    void restrictedFsTypeFontIsRejected(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        Path dir = Files.createDirectories(temp.resolve("restricted"));
        Path font = dir.resolve("LiberationSans-Regular.ttf");
        try (InputStream in = liberationSansStream()) {
            Files.write(font, withFsType(in.readAllBytes(), 2));
        }

        PdfFontEmbedder.FontStatus status = PdfFontEmbedder.diagnose("LiberationSans", dir);
        assertFalse(status.resolved(), "an fsType 2 font must not be embeddable");
        assertTrue(status.reason().contains("fsType"), status.reason());
        assertTrue(status.reason().contains("2"), status.reason());

        Path input = helveticaPage(temp.resolve("input.pdf"));
        PdfFontEmbedder.Result inMemory =
                PdfFontEmbedder.embedMissing(Files.readAllBytes(input), dir);
        assertTrue(inMemory.embedded().isEmpty(), inMemory.embedded().toString());
        assertTrue(inMemory.statuses().stream().anyMatch(s ->
                        "Helvetica".equals(s.baseName()) && !s.resolved()
                                && s.reason().contains("fsType")),
                "embedMissing must report the restricted match: " + inMemory.statuses());

        Path output = temp.resolve("output.pdf");
        PdfFontEmbedder.FileResult result = PdfFontEmbedder.embedMissingTo(input, output, dir);
        assertArrayEquals(Files.readAllBytes(input), Files.readAllBytes(output));
        assertTrue(result.embedded().isEmpty(), result.embedded().toString());
        assertTrue(result.unresolved().contains("Helvetica"), result.unresolved().toString());
    }

    @Test
    void replacedFontFileRechecksEmbeddingPermission(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        Path dir = Files.createDirectories(temp.resolve("fonts"));
        Path font = dir.resolve("LiberationSans-Regular.ttf");
        try (InputStream in = liberationSansStream()) {
            Files.write(font, in.readAllBytes());
        }
        Path input = helveticaPage(temp.resolve("input.pdf"));
        PdfFontEmbedder.Result allowed =
                PdfFontEmbedder.embedMissing(Files.readAllBytes(input), dir);
        assertTrue(allowed.embedded().contains("Helvetica"), allowed.statuses().toString());

        try (InputStream in = liberationSansStream()) {
            Files.write(font, withFsType(in.readAllBytes(), 2));
        }
        PdfFontEmbedder.Result restricted =
                PdfFontEmbedder.embedMissing(Files.readAllBytes(input), dir);
        assertTrue(restricted.embedded().isEmpty(),
                "the replacement font's fsType must be rechecked: " + restricted.embedded());
        assertTrue(restricted.statuses().stream().anyMatch(s ->
                        !s.resolved() && s.reason().contains("fsType")),
                restricted.statuses().toString());
    }

    @Test
    void type1PfbProgramsAreEmbedded(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        Path ghostscript = Path.of("/opt/homebrew/share/ghostscript/fonts");
        assumeTrue(Files.isDirectory(ghostscript), "no Ghostscript Type 1 fonts");
        byte[] input = namedType1Pdf("NimbusSanL-Regu");

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input, ghostscript);

        assertTrue(result.embedded().contains("NimbusSanL-Regu"),
                "a PFB program has no OS/2 fsType and must stay embeddable: "
                        + result.statuses());
        assertTrue(result.unresolved().isEmpty(), result.unresolved().toString());
        try (PDDocument pdf = Loader.loadPDF(result.pdf())) {
            COSDictionary font = pdf.getPage(0).getResources()
                    .getFont(COSName.getPDFName("F1")).getCOSObject();
            COSDictionary descriptor =
                    (COSDictionary) font.getDictionaryObject(COSName.FONT_DESC);
            assertNotNull(descriptor);
            assertNotNull(descriptor.getDictionaryObject(COSName.FONT_FILE),
                    "the PFB program must be installed as /FontFile");
        }
    }

    @Test
    void normalizerRepairsType1ProgramLengths() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        assumeTrue(NativeRuntime.isFull(), "needs real native library");
        Path ghostscript = Path.of("/opt/homebrew/share/ghostscript/fonts");
        assumeTrue(Files.isDirectory(ghostscript), "no Ghostscript Type 1 fonts");
        PdfFontEmbedder.Result embedded =
                PdfFontEmbedder.embedMissing(namedType1Pdf("NimbusSanL-Regu"), ghostscript);
        assumeTrue(embedded.embedded().contains("NimbusSanL-Regu"), embedded.statuses().toString());

        byte[] input;
        long expected1;
        long expected2;
        long expected3;
        try (PDDocument pdf = Loader.loadPDF(embedded.pdf())) {
            COSDictionary font = pdf.getPage(0).getResources()
                    .getFont(COSName.getPDFName("F1")).getCOSObject();
            COSDictionary descriptor =
                    (COSDictionary) font.getDictionaryObject(COSName.FONT_DESC);
            COSStream program = (COSStream) descriptor.getDictionaryObject(COSName.FONT_FILE);
            expected1 = program.getInt(COSName.LENGTH1);
            expected2 = program.getInt(COSName.LENGTH2);
            expected3 = program.getInt(COSName.LENGTH3);
            program.setInt(COSName.LENGTH1, 1);
            program.setInt(COSName.LENGTH2, 1);
            program.setInt(COSName.LENGTH3, 1);
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            input = out.toByteArray();
        }

        try (PdfDocument doc = PdfDocument.open(input)) {
            FontNormalizer.normalizeAll(doc);
            try (PDDocument loaded = Loader.loadPDF(doc.saveBytes())) {
                COSDictionary font = loaded.getPage(0).getResources()
                        .getFont(COSName.getPDFName("F1")).getCOSObject();
                COSDictionary descriptor =
                        (COSDictionary) font.getDictionaryObject(COSName.FONT_DESC);
                COSStream program = (COSStream) descriptor.getDictionaryObject(COSName.FONT_FILE);
                assertEquals(expected1, program.getInt(COSName.LENGTH1), "Length1");
                assertEquals(expected2, program.getInt(COSName.LENGTH2), "Length2");
                assertEquals(expected3, program.getInt(COSName.LENGTH3), "Length3");
            }
        }
    }

    @Test
    void truncatedTrueTypeCollectionIsRejected() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] ttc = new byte[16];
        ttc[0] = 't';
        ttc[1] = 't';
        ttc[2] = 'c';
        ttc[3] = 'f';
        ttc[7] = 1;              // one face
        ttc[15] = (byte) 0xFF;   // face offset beyond the file
        byte[] input = Files.readAllBytes(Path.of(PdfFontEmbedderTest.class
                .getResource("/pdfs/general/minimal.pdf").toURI()));
        assertThrows(IllegalArgumentException.class,
                () -> PdfFontEmbedder.embed(input, Map.of("CorruptTTC", ttc)));
    }

    private static byte[] namedType1Pdf(String baseFont) throws IOException {
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            pdf.addPage(page);
            COSDictionary descriptor = new COSDictionary();
            descriptor.setItem(COSName.TYPE, COSName.FONT_DESC);
            descriptor.setName(COSName.FONT_NAME, baseFont);
            descriptor.setInt(COSName.FLAGS, 32);
            COSDictionary font = new COSDictionary();
            font.setItem(COSName.TYPE, COSName.FONT);
            font.setItem(COSName.SUBTYPE, COSName.TYPE1);
            font.setName(COSName.BASE_FONT, baseFont);
            font.setItem(COSName.FONT_DESC, descriptor);
            COSDictionary fonts = new COSDictionary();
            fonts.setItem("F1", font);
            COSDictionary resources = new COSDictionary();
            resources.setItem(COSName.FONT, fonts);
            page.setResources(new PDResources(resources));
            page.setContents(new PDStream(pdf, new ByteArrayInputStream(
                    "BT /F1 12 Tf 40 700 Td (Hello) Tj ET"
                            .getBytes(StandardCharsets.US_ASCII))));
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    @Test
    void builtInSymbolicFontsAreLeftUnresolved() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] input = Files.readAllBytes(Path.of(PdfFontEmbedderTest.class
                .getResource("/pdfs/general/pdfjs_ZapfDingbats.pdf").toURI()));

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input);

        assertFalse(result.embedded().stream()
                        .anyMatch(name -> PdfFontEmbedder.key(name).startsWith("zapfdingbats")),
                "built-in ZapfDingbats encoding must not be substituted: " + result);
        assertTrue(result.statuses().stream().anyMatch(status ->
                        "ZapfDingbats".equals(status.baseName())
                                && status.reason().contains("symbolic encoding")),
                "statuses: " + result.statuses());
    }

    @Test
    void fileBackedEmbeddingEmbedsResourceOnlyFonts(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        assumeTrue(PdfFontAuditor.inventoryAvailable(), "native font inventory unavailable");
        Path input = temp.resolve("input.pdf");
        Files.write(input, acroFormResourceOnlyPdf());
        Path output = temp.resolve("output.pdf");

        PdfFontEmbedder.FileResult result = PdfFontEmbedder.embedMissingTo(input, output);

        assertTrue(result.embedded().contains("Times-Roman"),
                "resource-only Times-Roman must be embedded: " + result);
        assertTrue(result.unresolved().isEmpty(), "nothing should remain unresolved: " + result);
        try (PdfDocument doc = PdfDocument.open(output)) {
            assertTrue(PdfFontAuditor.auditAll(doc).nonEmbeddedFonts().isEmpty(),
                    "every font resource must carry a program after embedding");
        }
    }

    @Test
    void fileBackedEmbeddingRefusesUnsafeCidFonts(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] input = unsupportedPredefinedCmap();
        Path source = temp.resolve("input.pdf");
        Files.write(source, input);
        Path output = temp.resolve("output.pdf");

        PdfFontEmbedder.FileResult result = PdfFontEmbedder.embedMissingTo(source, output);

        assertFalse(result.embedded().contains("HeiseiMin-W3"),
                "predefined-CMap CID fonts must not be substituted: " + result);
        assertTrue(result.unresolved().contains("HeiseiMin-W3"),
                "the unsafe CID font must stay unresolved: " + result);
        try (PdfDocument doc = PdfDocument.open(output)) {
            assertTrue(PdfFontAuditor.inventory(doc).stream().anyMatch(font ->
                            "HeiseiMin-W3".equals(font.baseName()) && !font.embedded()),
                    "the unsafe CID font must remain unembedded");
        }
    }

    @Test
    void cidGlyphsFromAnnotationAppearanceSurviveSubsetting(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        FontProgram source = findEmbeddedFont(
                Files.readAllBytes(Path.of(PdfFontEmbedderTest.class
                        .getResource("/pdfs/general/basic-text.pdf").toURI())), "ArialMT");
        assertNotNull(source, "fixture must contain ArialMT");
        Path dir = Files.createDirectories(temp.resolve("fonts"));
        Files.write(dir.resolve(source.baseName() + ".ttf"), source.data());
        String toUnicode = """
                2 beginbfchar
                <0001> <0041>
                <0002> <0053>
                endbfchar
                """;
        byte[] input = annotationCidPdf(source.baseName(), toUnicode, 1, 2);

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input, dir);

        assertTrue(result.embedded().contains(source.baseName()),
                "CID substitute must be embedded: embedded=" + result.embedded()
                        + " unresolved=" + result.unresolved() + " statuses=" + result.statuses());
        try (PDDocument pdf = Loader.loadPDF(result.pdf())) {
            COSDictionary descendant = identityCidDescendant(pdf);
            COSBase mapping = descendant.getDictionaryObject(COSName.CID_TO_GID_MAP);
            assertTrue(mapping instanceof COSStream,
                    "subsetting must leave an explicit /CIDToGIDMap stream");
            byte[] bytes;
            try (var in = ((COSStream) mapping).createInputStream()) {
                bytes = in.readAllBytes();
            }
            assertEquals(6, bytes.length,
                    "CIDs 1 and 2 from the page and annotation need glyph entries");
            int pageGlyph = ((bytes[2] & 0xFF) << 8) | (bytes[3] & 0xFF);
            int annotationGlyph = ((bytes[4] & 0xFF) << 8) | (bytes[5] & 0xFF);
            assertEquals(36, pageGlyph, "CID 1 must select A in ArialMT");
            assertTrue(annotationGlyph > 0 && annotationGlyph != pageGlyph,
                    "CID 2 from the annotation must retain its own glyph: " + annotationGlyph);
        }
    }

    @Test
    void toUnicodeCommentsDoNotBreakCidSubstitution(@TempDir Path temp) throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        FontProgram source = findEmbeddedFont(
                Files.readAllBytes(Path.of(PdfFontEmbedderTest.class
                        .getResource("/pdfs/general/basic-text.pdf").toURI())), "ArialMT");
        assertNotNull(source, "fixture must contain ArialMT");
        Path dir = Files.createDirectories(temp.resolve("fonts"));
        Files.write(dir.resolve(source.baseName() + ".ttf"), source.data());
        String toUnicode = """
                % beginbfchar endbfchar belong to this comment
                1 beginbfchar
                <0001> <0041>
                endbfchar
                % trailing comment with endbfchar
                """;
        byte[] input = identityCidPdf(source.baseName(), toUnicode);

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(input, dir);

        assertTrue(result.embedded().contains(source.baseName()),
                "a commented CMap must still embed: " + result.unresolved());
        try (PdfDocument doc = PdfDocument.open(result.pdf());
                PdfPage page = doc.page(0)) {
            assertTrue(page.extractText().contains("A"),
                    "the commented CMap must keep extraction working");
        }
    }

    private static InputStream liberationSansStream() {
        InputStream font = PDDocument.class.getResourceAsStream(
                "/org/apache/pdfbox/resources/ttf/LiberationSans-Regular.ttf");
        assertNotNull(font, "PDFBox no longer bundles LiberationSans");
        return font;
    }

    private static byte[] withFsType(byte[] font, int fsType) {
        byte[] copy = font.clone();
        ByteBuffer buffer = ByteBuffer.wrap(copy).order(ByteOrder.BIG_ENDIAN);
        int tables = buffer.getShort(4) & 0xFFFF;
        for (int i = 0; i < tables; i++) {
            int record = 12 + 16 * i;
            if (buffer.getInt(record) == 0x4F532F32) {
                buffer.putShort(buffer.getInt(record + 8) + 8, (short) fsType);
                return copy;
            }
        }
        throw new IllegalArgumentException("font has no OS/2 table");
    }

    private static byte[] acroFormResourceOnlyPdf() throws IOException {
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage();
            pdf.addPage(page);
            PDResources resources = new PDResources();
            resources.put(COSName.getPDFName("Used"),
                    new PDType1Font(Standard14Fonts.FontName.HELVETICA));
            page.setResources(resources);
            PDAcroForm acroForm = new PDAcroForm(pdf);
            PDResources defaultResources = new PDResources();
            defaultResources.put(COSName.getPDFName("Unused"),
                    new PDType1Font(Standard14Fonts.FontName.TIMES_ROMAN));
            acroForm.setDefaultResources(defaultResources);
            pdf.getDocumentCatalog().setAcroForm(acroForm);
            try (var content = new PDPageContentStream(pdf, page)) {
                content.beginText();
                content.setFont(new PDType1Font(Standard14Fonts.FontName.HELVETICA), 12);
                content.showText("used");
                content.endText();
            }
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    private static byte[] annotationCidPdf(
            String baseFont, String toUnicodeEntries, int pageCid, int annotationCid)
            throws Exception {
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            pdf.addPage(page);
            COSDictionary font = identityCidFont(baseFont);
            COSDictionary descendant = (COSDictionary) ((COSArray) font.getDictionaryObject(
                    COSName.DESCENDANT_FONTS)).getObject(0);
            COSArray widths = new COSArray();
            for (int cid : new int[] {pageCid, annotationCid}) {
                widths.add(COSInteger.get(cid));
                COSArray range = new COSArray();
                range.add(COSInteger.get(500));
                widths.add(range);
            }
            descendant.setItem(COSName.W, widths);
            String entries = toUnicodeEntries.strip();
            String body = entries.contains("beginbfchar") || entries.contains("beginbfrange")
                    ? entries
                    : ("%d beginbfchar\n%s\nendbfchar")
                            .formatted(entries.split("\\s*\n\\s*").length, entries);
            COSStream toUnicode = new COSStream();
            try (OutputStream out = toUnicode.createOutputStream()) {
                out.write(("""
                        /CIDInit /ProcSet findresource begin
                        12 dict begin
                        begincmap
                        /CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def
                        /CMapName /Adobe-Identity-UCS def
                        /CMapType 2 def
                        1 begincodespacerange
                        <0000> <FFFF>
                        endcodespacerange
                        %s
                        endcmap
                        CMapName currentdict /CMap defineresource pop
                        end
                        end
                        """.formatted(body)).getBytes(StandardCharsets.US_ASCII));
            }
            font.setItem(COSName.TO_UNICODE, toUnicode);
            COSDictionary fonts = new COSDictionary();
            fonts.setItem("F1", font);
            COSDictionary resources = new COSDictionary();
            resources.setItem(COSName.FONT, fonts);
            page.setResources(new PDResources(resources));
            page.setContents(new PDStream(pdf, new ByteArrayInputStream(
                    ("BT /F1 12 Tf 72 700 Td <" + String.format("%04X", pageCid) + "> Tj ET")
                            .getBytes(StandardCharsets.US_ASCII))));

            COSStream appearance = new COSStream();
            try (OutputStream out = appearance.createOutputStream()) {
                out.write(("BT /F1 12 Tf 72 100 Td <"
                        + String.format("%04X", annotationCid) + "> Tj ET")
                        .getBytes(StandardCharsets.US_ASCII));
            }
            appearance.setItem(COSName.RESOURCES, resources);
            COSDictionary ap = new COSDictionary();
            ap.setItem(COSName.getPDFName("N"), appearance);
            COSDictionary annot = new COSDictionary();
            annot.setItem(COSName.TYPE, COSName.getPDFName("Annot"));
            annot.setItem(COSName.SUBTYPE, COSName.getPDFName("Square"));
            annot.setItem(COSName.RECT, new PDRectangle(72, 72, 200, 200).getCOSObject());
            annot.setItem(COSName.getPDFName("AP"), ap);
            COSArray annots = new COSArray();
            annots.add(annot);
            page.getCOSObject().setItem(COSName.ANNOTS, annots);
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    private static Map<String, byte[]> findAllEmbeddedFonts(byte[] input) throws Exception {
        Map<String, byte[]> fonts = new HashMap<>();
        try (PDDocument pdf = Loader.loadPDF(input)) {
            for (PDPage page : pdf.getPages()) {
                PDResources resources = page.getResources();
                if (resources == null) continue;
                for (COSName name : resources.getFontNames()) {
                    PDFont font = resources.getFont(name);
                    var descriptor = font.getFontDescriptor();
                    if (descriptor == null) continue;
                    var stream = descriptor.getFontFile2() != null ? descriptor.getFontFile2()
                            : descriptor.getFontFile3() != null ? descriptor.getFontFile3()
                            : descriptor.getFontFile();
                    if (stream == null) continue;
                    ByteArrayOutputStream out = new ByteArrayOutputStream();
                    try (var in = stream.createInputStream()) {
                        in.transferTo(out);
                    }
                    fonts.put(font.getName(), out.toByteArray());
                }
            }
        }
        return fonts;
    }

    private static FontProgram findEmbeddedFont(byte[] input, String baseName) throws Exception {
        try (PDDocument pdf = Loader.loadPDF(input)) {
            for (PDPage page : pdf.getPages()) {
                PDResources resources = page.getResources();
                if (resources == null) continue;
                for (COSName name : resources.getFontNames()) {
                    PDFont font = resources.getFont(name);
                    String name1 = font.getName();
                    if (name1.length() > 7 && name1.charAt(6) == '+') name1 = name1.substring(7);
                    if (!baseName.equals(name1)) continue;
                    var descriptor = font.getFontDescriptor();
                    if (descriptor == null || descriptor.getFontFile2() == null) continue;
                    ByteArrayOutputStream out = new ByteArrayOutputStream();
                    try (var in = descriptor.getFontFile2().createInputStream()) {
                        in.transferTo(out);
                    }
                    return new FontProgram(name1, out.toByteArray());
                }
            }
        }
        return null;
    }

    @Test
    void winAnsiSymbolNamedFontKeepsUnicodeCmap() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        byte[] output = PdfFontEmbedder.embed(symbolNamedPdf(true),
                Map.of("AcmeSymbol", liberationSans()));
        List<int[]> records = cmapRecords(embeddedProgram(output));
        assertTrue(records.stream().anyMatch(r -> r[0] == 3 && r[1] == 1),
                "WinAnsi-encoded font must keep its (3,1) cmap");
    }

    @Test
    void symbolicUseRequiresSimpleFontWithoutEncoding() {
        PdfFontAuditor.FontResource bare = new PdfFontAuditor.FontResource(
                "AcmeSymbol", "TrueType", "", false, false, false, true, false, "", Set.of(), "");
        PdfFontAuditor.FontResource winAnsi = new PdfFontAuditor.FontResource(
                "WinSymbol", "TrueType", "WinAnsiEncoding", false, false, false, true, false, "",
                Set.of(), "");
        PdfFontAuditor.FontResource cid = new PdfFontAuditor.FontResource(
                "CidSymbol", "Type0", "Identity-H", false, false, true, true, true, "Identity",
                Set.of(), "");
        assertEquals(Set.of("AcmeSymbol"),
                PdfFontEmbedder.symbolicUse(List.of(bare, winAnsi, cid)));
    }

    private static byte[] liberationSans() throws IOException {
        try (InputStream font = PDDocument.class.getResourceAsStream(
                "/org/apache/pdfbox/resources/ttf/LiberationSans-Regular.ttf")) {
            assertNotNull(font, "PDFBox no longer bundles LiberationSans");
            return font.readAllBytes();
        }
    }

    private static byte[] symbolNamedPdf(boolean winAnsi) throws IOException {
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            pdf.addPage(page);
            COSDictionary descriptor = new COSDictionary();
            descriptor.setItem(COSName.TYPE, COSName.FONT_DESC);
            descriptor.setName(COSName.FONT_NAME, "AcmeSymbol");
            descriptor.setInt(COSName.FLAGS, winAnsi ? 32 : 4);
            COSDictionary font = new COSDictionary();
            font.setItem(COSName.TYPE, COSName.FONT);
            font.setItem(COSName.SUBTYPE, COSName.TRUE_TYPE);
            font.setName(COSName.BASE_FONT, "AcmeSymbol");
            if (winAnsi) font.setItem(COSName.ENCODING, COSName.WIN_ANSI_ENCODING);
            font.setItem(COSName.FONT_DESC, descriptor);
            COSDictionary fonts = new COSDictionary();
            fonts.setItem("F1", font);
            COSDictionary resources = new COSDictionary();
            resources.setItem(COSName.FONT, fonts);
            page.setResources(new PDResources(resources));
            page.setContents(new PDStream(pdf, new ByteArrayInputStream(
                    "BT /F1 12 Tf 40 700 Td (Hello) Tj ET".getBytes(StandardCharsets.US_ASCII))));
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    private static byte[] embeddedProgram(byte[] pdf) throws IOException {
        try (PDDocument doc = Loader.loadPDF(pdf)) {
            PDResources resources = doc.getPage(0).getResources();
            PDFont font = resources.getFont(COSName.getPDFName("F1"));
            assertNotNull(font.getFontDescriptor().getFontFile2(), "font must be embedded");
            try (InputStream in = font.getFontDescriptor().getFontFile2().createInputStream()) {
                return in.readAllBytes();
            }
        }
    }

    private static List<int[]> cmapRecords(byte[] sfnt) {
        ByteBuffer b = ByteBuffer.wrap(sfnt);
        int numTables = b.getShort(4) & 0xFFFF;
        for (int i = 0; i < numTables; i++) {
            int rec = 12 + i * 16;
            if (b.getInt(rec) != 0x636D6170) continue;
            int cmap = b.getInt(rec + 8);
            int count = b.getShort(cmap + 2) & 0xFFFF;
            List<int[]> records = new ArrayList<>();
            for (int j = 0; j < count; j++) {
                int sub = cmap + 4 + j * 8;
                records.add(new int[] {b.getShort(sub) & 0xFFFF, b.getShort(sub + 2) & 0xFFFF});
            }
            return records;
        }
        return List.of();
    }

    private static FontProgram findEmbeddedFont(byte[] input) throws Exception {
        try (PDDocument pdf = Loader.loadPDF(input)) {
            PDResources resources = pdf.getPage(0).getResources();
            for (COSName name : resources.getFontNames()) {
                PDFont font = resources.getFont(name);
                var descriptor = font.getFontDescriptor();
                if (descriptor == null || descriptor.getFontFile2() == null) continue;
                ByteArrayOutputStream out = new ByteArrayOutputStream();
                try (var in = descriptor.getFontFile2().createInputStream()) {
                    in.transferTo(out);
                }
                return new FontProgram(font.getName(), out.toByteArray());
            }
        }
        return null;
    }

    @Test
    void prefersExactUtf8DecodedNameOverSuffixFallback(@TempDir Path fontDir) throws Exception {
        byte[] baseTtf;
        try (InputStream in = PDDocument.class.getResourceAsStream(
                "/org/apache/pdfbox/resources/ttf/LiberationSans-Regular.ttf")) {
            assertNotNull(in);
            baseTtf = in.readAllBytes();
        }
        Files.write(fontDir.resolve("exact.ttf"), renameTtf(baseTtf, "Caf\u00E9-Bold"));
        Files.write(fontDir.resolve("fallback.ttf"), renameTtf(baseTtf, "Caf\u00C3\u00A9"));

        PdfFontEmbedder.FontStatus status = PdfFontEmbedder.diagnose("Caf\u00C3\u00A9-Bold", fontDir);
        assertTrue(status.resolved(), "UTF-8 decoded mojibake name should resolve: " + status);
        assertTrue(status.source().endsWith("exact.ttf"),
                "Exact UTF-8 decoded candidate must win over prefix/suffix fallback, got: " + status.source());
    }

    @Test
    void stripsSignaturesAcrossCyclicKidsAndSplitWidgets() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font replacement unavailable");
        byte[] signedPdf;
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            pdf.addPage(page);
            try (PDPageContentStream cs = new PDPageContentStream(pdf, page)) {
                cs.beginText();
                cs.setFont(new PDType1Font(Standard14Fonts.FontName.HELVETICA), 12);
                cs.newLineAtOffset(72, 720);
                cs.showText("Split widget test");
                cs.endText();
            }

            COSDictionary sigValue = new COSDictionary();
            sigValue.setItem(COSName.TYPE, COSName.SIG);
            sigValue.setItem(COSName.FILTER, COSName.ADOBE_PPKLITE);
            COSArray byteRange = new COSArray();
            for (int v : new int[]{0, 1, 2, 3}) byteRange.add(COSInteger.get(v));
            sigValue.setItem(COSName.BYTERANGE, byteRange);

            COSDictionary sigField = new COSDictionary();
            sigField.setItem(COSName.FT, COSName.SIG);
            sigField.setName(COSName.T, "Signature1");
            sigField.setItem(COSName.V, sigValue);

            // Split widget holds no /FT or /V itself, only /Subtype /Widget + /Parent -> sigField.
            COSDictionary splitWidget = new COSDictionary();
            splitWidget.setItem(COSName.TYPE, COSName.ANNOT);
            splitWidget.setItem(COSName.SUBTYPE, COSName.WIDGET);
            splitWidget.setItem(COSName.RECT, new PDRectangle(72, 600, 140, 40).getCOSObject());
            splitWidget.setItem(COSName.PARENT, sigField);

            COSArray sigKids = new COSArray();
            sigKids.add(splitWidget);
            sigKids.add(sigField);  // self-cycle to verify bounded cycle-safe traversal
            sigField.setItem(COSName.KIDS, sigKids);

            // Non-signature cyclic branch must also terminate without stack overflow.
            COSDictionary cyclicNonSig = new COSDictionary();
            cyclicNonSig.setName(COSName.T, "NonSigBranch");
            COSArray selfKids = new COSArray();
            selfKids.add(cyclicNonSig);
            cyclicNonSig.setItem(COSName.KIDS, selfKids);

            COSDictionary acroForm = new COSDictionary();
            COSArray fields = new COSArray();
            fields.add(sigField);
            fields.add(cyclicNonSig);
            acroForm.setItem(COSName.FIELDS, fields);
            acroForm.setInt(COSName.getPDFName("SigFlags"), 3);
            pdf.getDocumentCatalog().getCOSObject().setItem(COSName.ACRO_FORM, acroForm);

            COSArray annots = new COSArray();
            annots.add(splitWidget);
            page.getCOSObject().setItem(COSName.ANNOTS, annots);

            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            signedPdf = out.toByteArray();
        }

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(signedPdf, true);
        assertFalse(result.embedded().isEmpty());
        assertFalse(new String(result.pdf(), StandardCharsets.ISO_8859_1).contains("/ByteRange"));

        try (PDDocument reopened = Loader.loadPDF(result.pdf())) {
            assertEquals(1, reopened.getNumberOfPages());
            assertTrue(reopened.getPage(0).getAnnotations().isEmpty(),
                    "Split signature widget must be removed from page /Annots");
            COSDictionary form = reopened.getDocumentCatalog().getCOSObject()
                    .getCOSDictionary(COSName.ACRO_FORM);
            if (form != null) {
                assertNull(form.getDictionaryObject(COSName.getPDFName("SigFlags")),
                        "/SigFlags must be stripped");
                COSArray remainingFields = form.getCOSArray(COSName.FIELDS);
                if (remainingFields != null) {
                    for (COSBase item : remainingFields) {
                        COSBase resolved = item instanceof org.apache.pdfbox.cos.COSObject obj
                                ? obj.getObject() : item;
                        if (resolved instanceof COSDictionary dict) {
                            assertNotEquals(COSName.SIG, dict.getDictionaryObject(COSName.FT),
                                    "Signature field must be removed from /AcroForm /Fields");
                        }
                    }
                }
            }
        }
    }

    @Test
    void embedsVertical90msRksjVUsingVerticalCidOverride() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native qpdf font embedding unavailable");
        byte[] base = Files.readAllBytes(Path.of(PdfFontEmbedderTest.class
                .getResource("/pdfs/general/90ms_rksj_h_sample.pdf").toURI()));
        byte[] verticalInput = new String(base, StandardCharsets.ISO_8859_1)
                .replace("/90ms-RKSJ-H", "/90ms-RKSJ-V")
                .replace("<93FA967B8CEA836583588367>", "<8141>                   ")
                .getBytes(StandardCharsets.ISO_8859_1);

        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(verticalInput);
        assertTrue(result.embedded().contains("HeiseiMin-W3"),
                "90ms-RKSJ-V sample should embed with vertical CMap support: " + result);
        try (PDDocument pdf = Loader.loadPDF(result.pdf())) {
            COSDictionary descendant = null;
            for (COSName name : pdf.getPage(0).getResources().getFontNames()) {
                COSDictionary fd = pdf.getPage(0).getResources().getFont(name).getCOSObject();
                String baseFont = fd.getNameAsString(COSName.BASE_FONT);
                if (baseFont != null && ("HeiseiMin-W3".equals(baseFont)
                        || baseFont.endsWith("+HeiseiMin-W3"))) {
                    COSArray arr = fd.getCOSArray(COSName.DESCENDANT_FONTS);
                    descendant = (COSDictionary) arr.getObject(0);
                    break;
                }
            }
            assertNotNull(descendant, "Expected descendant CIDFont for HeiseiMin-W3");
            COSArray widths = descendant.getCOSArray(COSName.W);
            assertNotNull(widths, "Expected /W widths array");
            boolean hasVerticalCid7887 = false;
            boolean hasHorizontalCid633 = false;
            for (int i = 0; i < widths.size(); i++) {
                COSBase item = widths.get(i);
                if (item instanceof COSInteger cidInt) {
                    if (cidInt.intValue() == 7887) hasVerticalCid7887 = true;
                    if (cidInt.intValue() == 633) hasHorizontalCid633 = true;
                }
            }
            assertTrue(hasVerticalCid7887,
                    "90ms-RKSJ-V code 0x8141 must resolve to vertical CID 7887, /W=" + widths);
            assertFalse(hasHorizontalCid633,
                    "90ms-RKSJ-V code 0x8141 must not fall back to horizontal CID 633");
        }
        try (PdfDocument doc = PdfDocument.open(result.pdf());
                PdfPage page = doc.page(0)) {
            String extracted = page.extractText();
            assertTrue(extracted.contains("\u3001"),
                    "Extracted text must contain ideographic comma U+3001, got: " + extracted);
        }
    }

    private static byte[] renameTtf(byte[] ttf, String name) {
        byte[] utf16 = name.getBytes(StandardCharsets.UTF_16BE);
        int nameTableLen = ((6 + 2 * 12 + utf16.length) + 3) & ~3;
        int alignedBase = (ttf.length + 3) & ~3;
        byte[] out = new byte[alignedBase + nameTableLen];
        System.arraycopy(ttf, 0, out, 0, ttf.length);

        ByteBuffer buf = ByteBuffer.wrap(out).order(ByteOrder.BIG_ENDIAN);
        int numTables = buf.getShort(4) & 0xFFFF;
        for (int i = 0; i < numTables; i++) {
            int rec = 12 + 16 * i;
            if (buf.getInt(rec) == 0x6E616D65) { // 'name'
                buf.putInt(rec + 8, alignedBase);
                buf.putInt(rec + 12, 6 + 2 * 12 + utf16.length);
                break;
            }
        }
        buf.position(alignedBase);
        buf.putShort((short) 0); // format
        buf.putShort((short) 2); // count
        buf.putShort((short) (6 + 2 * 12)); // stringOffset
        for (int nameId : new int[]{4, 6}) {
            buf.putShort((short) 3); // platformID = Windows
            buf.putShort((short) 1); // encodingID = Unicode BMP
            buf.putShort((short) 0x0409); // languageID = en-US
            buf.putShort((short) nameId);
            buf.putShort((short) utf16.length);
            buf.putShort((short) 0);
        }
        buf.put(utf16);
        return out;
    }

    @Test
    void latinGothicFamilyNamesDoNotFallBackToCjk() {
        assertTrue(PdfFontEmbedder.scriptFallbackKeys("franklingothic").isEmpty());
        assertTrue(PdfFontEmbedder.scriptFallbackKeys("centurygothic").isEmpty());
        for (String name : List.of("FranklinGothic-Medium", "CenturyGothic-Bold")) {
            PdfFontEmbedder.FontStatus status = PdfFontEmbedder.diagnose(name);
            assertFalse(status.source().toLowerCase().contains("notosanssc"),
                    name + " must not resolve to the CJK fallback: " + status);
        }
    }


    private record FontProgram(String baseName, byte[] data) {
        String baseNameWithoutSubset() {
            return baseName.length() > 7 && baseName.charAt(6) == '+'
                    ? baseName.substring(7) : baseName;
        }
    }

    /**
     * Two non-embedded Type1 resources on one page: {@code f1Base} is drawn with the default
     * (visible) text render mode, {@code f2Base} only under render mode 3 (invisible). The
     * fonts must have distinct base names so the per-name visibility scan can tell them apart.
     */
    private static byte[] twoFontMixedVisibilityPdf(String f1Base, String f2Base) throws IOException {
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            pdf.addPage(page);
            COSDictionary fonts = new COSDictionary();
            fonts.setItem("F1", type1FontDict(f1Base));
            fonts.setItem("F2", type1FontDict(f2Base));
            COSDictionary resources = new COSDictionary();
            resources.setItem(COSName.FONT, fonts);
            page.setResources(new PDResources(resources));
            page.setContents(new PDStream(pdf, new ByteArrayInputStream(
                    ("BT /F1 12 Tf 40 700 Td (Hello) Tj 0 -20 Td /F2 12 Tf 3 Tr (Hidden) Tj ET")
                            .getBytes(StandardCharsets.US_ASCII))));
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    private static COSDictionary type1FontDict(String baseFont) {
        COSDictionary descriptor = new COSDictionary();
        descriptor.setItem(COSName.TYPE, COSName.FONT_DESC);
        descriptor.setName(COSName.FONT_NAME, baseFont);
        descriptor.setInt(COSName.FLAGS, 32);
        COSDictionary font = new COSDictionary();
        font.setItem(COSName.TYPE, COSName.FONT);
        font.setItem(COSName.SUBTYPE, COSName.TYPE1);
        font.setName(COSName.BASE_FONT, baseFont);
        font.setItem(COSName.FONT_DESC, descriptor);
        return font;
    }

    @Test
    void bestEffortSkipsInvisibleOnlyFontButStrictEmbedsIt() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native font replacement unavailable");
        byte[] pdf = twoFontMixedVisibilityPdf("Helvetica", "Helvetica-Bold");

        // Best-effort: the render-mode-3 font is skipped with an explicit reason.
        // It stays unembedded in the output (it is not attempted), so it is
        // reported in the unresolved list together with the Tr 3 reason.
        PdfFontEmbedder.Result bestEffort = PdfFontEmbedder.embedMissing(pdf);
        assertTrue(bestEffort.embedded().contains("Helvetica"),
                "visible font must be embedded: " + bestEffort.embedded());
        assertFalse(bestEffort.embedded().contains("Helvetica-Bold"),
                "best-effort embedding must skip the invisible-only font");
        assertTrue(bestEffort.unresolved().contains("Helvetica-Bold"),
                "the skipped font must remain in the unresolved list: "
                        + bestEffort.unresolved());
        assertTrue(bestEffort.statuses().stream().anyMatch(s -> "Helvetica-Bold".equals(s.baseName())
                        && !s.resolved() && s.reason().contains("invisible text")),
                "the skipped font must carry the Tr 3 reason: " + bestEffort.statuses());

        // Strict (PDF/A embedding): the invisible-only font must be embedded too,
        // because PDF/A-2 6.2.11.5 requires invisible-text fonts to be embedded.
        PdfFontEmbedder.Result strict = PdfFontEmbedder.embedMissingStrict(pdf);
        assertTrue(strict.unresolved().isEmpty(),
                "strict embedding must resolve every font: " + strict.unresolved());
        assertTrue(strict.embedded().contains("Helvetica")
                        && strict.embedded().contains("Helvetica-Bold"),
                "strict embedding must embed both the visible and invisible fonts: "
                        + strict.embedded());
        try (PDDocument embedded = Loader.loadPDF(strict.pdf())) {
            PDResources resources = embedded.getPage(0).getResources();
            for (COSName name : resources.getFontNames()) {
                PDFont font = resources.getFont(name);
                assertNotNull(font.getFontDescriptor(),
                        "substituted font " + font.getName() + " must carry a descriptor");
                assertNotNull(font.getFontDescriptor().getFontFile2(),
                        "substituted font " + font.getName() + " must carry an embedded program");
            }
        }
    }

    @Test
    void bestEffortEmbedsFontWhenAllTextIsInvisible() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native font replacement unavailable");
        // A document whose only text is invisible must not regress to leaving the
        // font unembedded: the visibility scan reports no visible usage at all and
        // the skip is disabled for the whole document.
        byte[] pdf = twoFontMixedVisibilityPdf("Times-Roman", "Times-Roman");
        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(pdf);
        assertTrue(result.unresolved().isEmpty(), "unresolved: " + result.unresolved());
        assertTrue(result.embedded().contains("Times-Roman"),
                "all-invisible document must still embed its font: " + result.embedded());
    }

    @Test
    void controlCodepointsDoNotBlockSubstitution() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native font replacement unavailable");
        // PDFium reports raw control codes for glyphs without a usable Unicode
        // mapping (pdfjs_TAMReview.pdf maps its CIDs to U+0002). No substitute
        // font covers C0 controls, so requiring them would reject every candidate.
        byte[] pdf = identityCidPdf("LiberationSans", "<0001> <0002>");
        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(pdf);
        assertTrue(result.unresolved().isEmpty(),
                "control codepoints must not block substitution: " + result.unresolved()
                        + " statuses=" + result.statuses());
        try (PdfDocument doc = PdfDocument.open(result.pdf())) {
            assertFalse(PdfFontAuditor.hasNonEmbeddedFonts(doc),
                    "the font must be embedded in the output");
        }
    }

    @Test
    void replacementMarkerCodepointDoesNotBlockSubstitution() throws Exception {
        assumeTrue(PdfFontEmbedder.isAvailable(), "native font replacement unavailable");
        // U+FFFD is what PDFium reports when a ToUnicode entry is missing entirely;
        // like C0/C1 controls it can never be covered by a substitute font.
        byte[] pdf = identityCidPdf("LiberationSans", "<0001> <FFFD>");
        PdfFontEmbedder.Result result = PdfFontEmbedder.embedMissing(pdf);
        assertTrue(result.unresolved().isEmpty(),
                "the replacement marker must not block substitution: " + result.unresolved()
                        + " statuses=" + result.statuses());
        try (PdfDocument doc = PdfDocument.open(result.pdf())) {
            assertFalse(PdfFontAuditor.hasNonEmbeddedFonts(doc),
                    "the font must be embedded in the output");
        }
    }
    @Test
    void scriptFallbackPrefersMatchingCjkFamily() {
        assertEquals("hiraginomincho",
                PdfFontEmbedder.scriptFallbackKeys("kozminpromediumacro").get(0));
        assertEquals("hiraginosans",
                PdfFontEmbedder.scriptFallbackKeys("msgothic").get(0));
        assertEquals("applegothic",
                PdfFontEmbedder.scriptFallbackKeys("malgungothic").get(0));
        assertEquals("pingfangtc",
                PdfFontEmbedder.scriptFallbackKeys("pmingliu").get(0));
        assertEquals("pingfangsc",
                PdfFontEmbedder.scriptFallbackKeys("simsun").get(0));
        assertTrue(PdfFontEmbedder.scriptFallbackKeys("notosanssc").contains("notosanssc"));
        assertTrue(PdfFontEmbedder.scriptFallbackKeys("helvetica").isEmpty());
    }

}
