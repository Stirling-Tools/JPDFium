package stirling.software.jpdfium.doc;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

import java.awt.Color;
import java.awt.Graphics2D;
import java.awt.image.BufferedImage;
import java.io.ByteArrayOutputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Base64;
import java.util.List;
import javax.imageio.ImageIO;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.PDPageContentStream;
import org.apache.pdfbox.pdmodel.common.PDRectangle;
import org.apache.pdfbox.pdmodel.font.PDType1Font;
import org.apache.pdfbox.pdmodel.font.Standard14Fonts;
import org.apache.pdfbox.pdmodel.graphics.image.PDImageXObject;
import org.junit.jupiter.api.BeforeAll;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;
import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.model.Rect;
import stirling.software.jpdfium.panama.NativeLoader;
import stirling.software.jpdfium.panama.NativeRuntime;

class MergeFastPathTest {

    @BeforeAll
    static void init() {
        NativeLoader.ensureLoaded();
        assumeTrue(NativeRuntime.isFull(), "merge fast path tests require real PDFium natives");
        assumeTrue(PdfMerger.isSupported(), "merge fast path tests require qpdf merge support");
    }

    @Test
    void cleanByteBackedAndFileBackedDocumentsMatchMergeBytes(@TempDir Path tempDir) throws Exception {
        byte[] pdfA = singlePagePdf("Alpha");
        byte[] pdfB = singlePagePdf("Beta");
        Path pathA = tempDir.resolve("a.pdf");
        Path pathB = tempDir.resolve("b.pdf");
        Files.write(pathA, pdfA);
        Files.write(pathB, pdfB);

        byte[] expected = PdfMerger.mergeBytes(List.of(pdfA, pdfB));
        assertNotNull(expected);

        try (PdfDocument bytesA = PdfDocument.open(pdfA);
                PdfDocument bytesB = PdfDocument.open(pdfB);
                PdfDocument fileA = PdfDocument.open(pathA);
                PdfDocument fileB = PdfDocument.open(pathB)) {
            assertEquals(0, bytesA.contentGeneration());
            assertEquals(0, fileA.contentGeneration());
            assertArrayEquals(expected, PdfMerger.mergeDocuments(bytesA, bytesB));
            assertArrayEquals(expected, PdfMerger.mergeDocuments(fileA, fileB));
            assertArrayEquals(expected, PdfMerger.mergeDocuments(bytesA, fileB));
        }
    }

    @Test
    void modifiedDocumentUsesLiveStateNotStaleSourceBytes() throws Exception {
        byte[] original = singlePagePdf("Original");
        try (PdfDocument doc = PdfDocument.open(original)) {
            assertEquals(0, doc.contentGeneration());
            try (PdfPage page = doc.page(0)) {
                page.setMediaBox(Rect.of(0, 0, 300, 300));
            }
            assertTrue(doc.contentGeneration() > 0, "mutation must bump content generation");

            byte[] merged = PdfMerger.mergeDocuments(doc);
            assertNotNull(merged);
            try (PdfDocument reopened = PdfDocument.open(merged);
                    PdfPage page = reopened.page(0)) {
                assertEquals(300f, page.getMediaBox().width(), 0.01f);
                assertEquals(300f, page.getMediaBox().height(), 0.01f);
            }
        }
    }

    @Test
    void repeatedImagesCollapseAcrossFourInputs() throws Exception {
        byte[] sharedImage = jpegBytes(256, 256);
        List<byte[]> inputs = new ArrayList<>();
        long sumLengths = 0;
        for (int i = 0; i < 4; i++) {
            byte[] pdf = imagePdf("Unique page " + i, sharedImage);
            inputs.add(pdf);
            sumLengths += pdf.length;
        }
        try (PdfDocument d0 = PdfDocument.open(inputs.get(0));
                PdfDocument d1 = PdfDocument.open(inputs.get(1));
                PdfDocument d2 = PdfDocument.open(inputs.get(2));
                PdfDocument d3 = PdfDocument.open(inputs.get(3))) {
            byte[] merged = PdfMerger.mergeDocuments(d0, d1, d2, d3);
            assertNotNull(merged);
            assertTrue(merged.length < sumLengths,
                    "merged output should be smaller than the sum of inputs");
            try (PdfDocument reopened = PdfDocument.open(merged)) {
                assertEquals(4, reopened.pageCount());
                for (int i = 0; i < 4; i++) {
                    try (PdfPage page = reopened.page(i)) {
                        assertTrue(page.extractText().contains("Unique page " + i),
                                "page " + i + " content must survive merge");
                    }
                }
            }
        }
    }

    private static void writeTextPage(PDDocument doc, PDPage page, String text) throws Exception {
        try (PDPageContentStream cs = new PDPageContentStream(doc, page)) {
            cs.beginText();
            cs.newLineAtOffset(72, 700);
            cs.setFont(new PDType1Font(Standard14Fonts.FontName.HELVETICA), 12);
            cs.showText(text);
            cs.endText();
        }
    }

    private static byte[] singlePagePdf(String text) throws Exception {
        try (PDDocument doc = new PDDocument();
                ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            doc.addPage(page);
            writeTextPage(doc, page, text);
            doc.save(out);
            return out.toByteArray();
        }
    }

    private static byte[] imagePdf(String text, byte[] imageBytes) throws Exception {
        try (PDDocument doc = new PDDocument();
                ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            doc.addPage(page);
            PDImageXObject image = PDImageXObject.createFromByteArray(doc, imageBytes, "shared.jpg");
            try (PDPageContentStream cs = new PDPageContentStream(doc, page)) {
                cs.beginText();
                cs.newLineAtOffset(72, 700);
                cs.setFont(new PDType1Font(Standard14Fonts.FontName.HELVETICA), 12);
                cs.showText(text);
                cs.endText();
                cs.drawImage(image, 72, 100, 256, 256);
            }
            doc.save(out);
            return out.toByteArray();
        }
    }

    private static byte[] jpegBytes(int width, int height) throws Exception {
        BufferedImage image = new BufferedImage(width, height, BufferedImage.TYPE_INT_RGB);
        Graphics2D g = image.createGraphics();
        try {
            for (int y = 0; y < height; y++) {
                for (int x = 0; x < width; x++) {
                    int v = ((x * 73856093) ^ (y * 19349663)) & 0xFFFFFF;
                    g.setColor(new Color(v));
                    g.fillRect(x, y, 1, 1);
                }
            }
        } finally {
            g.dispose();
        }
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        ImageIO.write(image, "jpg", out);
        return out.toByteArray();
    }

    @Test
    void mergeDocumentsPreservesPdfiumRepairedPagesOnDamagedInput() {
        assumeTrue(NativeRuntime.isFull(), "Requires full native PDFium+QPDF bridge");
        byte[] damaged = Base64.getDecoder().decode(
                "JVBERi0xLjQKJeLjz9MKMSAwIG9iago8PC9UeXBlIC9DYXRhbG9nIC9QYWdlcyAyIDAgUj4+CmVuZG9iagoyIDAgb2JqCjw8L1R5cGUgL1BhZ2VzIC9LaWRzIFszIDAgUiA4IDAgUl0gL0NvdW50IDI+PgplbmRvYmoKMyAwIG9iago8PC9UeXBlIC9QYWdlIC9QYXJlbnQgMiAwIFIgL01lZGlhQm94IFswIDAgNjEyIDc5Ml0gL1Jlc291cmNlcyA8PC9Gb250IDw8L0YxIDYgMCBSPj4+PiAvQ29udGVudHMgNyAwIFIgPj4KZW5kb2JqejQgMCBvYmoKCmVuZG9iago1IDAgb2JqCgplbmRvYmoKNiAwIG9iago8PC9UeXBlIC9Gb250IC9TdWJ0eXBlIC9UeXBlMSAvQmFzZUZvbnQgL0hlbHZldGljYT4+CmVuZG9iago0IDAgb2JqCjw8L0xlbmd0aCA0Mj4+CnN0cmVhbQpCVCAvRjEgMTIgVGYgMTAwIDcwMCBUZCAoSGVsbG9Xb3JsZCkgVGogRVQKZW5kc3RyZWFtCmVuZG9iago4IDAgb2JqCjw8L1R5cGUgL1BhZ2VzIC9QYXJlbnQgMiAwIFI+PgplbmRvYmoKeHJlZgowIDkKMDAwMDAwMDAwMCA2NTUzNSBmIAowMDAwMDAwMDE1IDAwMDAwIG4gCjAwMDAwMDAwNjIgMDAwMDAgbiAKMDAwMDAwMDEyMyAwMDAwMCBuIAowMDAwMDAwMjQ0IDAwMDAwIG4gCjAwMDAwMDAyNjAgMDAwMDAgbiAKMDAwMDAwMDI3NiAwMDAwMCBuIAowMDAwMDAwMzQ0IDAwMDAwIG4gCjAwMDAwMDA0MzQgMDAwMC0wIG4gCnRyYWlsZXIKPDwvU2l6ZSA5IC9Sb290IDEgMCBSPj4Kc3RhcnR4cmVmCjQ4MAolJUVPRgo=");
        try (PdfDocument d1 = PdfDocument.open(damaged);
                PdfDocument d2 = PdfDocument.open(damaged);
                PdfDocument d3 = PdfDocument.open(damaged)) {
            int expected = d1.pageCount() + d2.pageCount() + d3.pageCount();
            assertEquals(6, expected);
            byte[] merged = PdfMerger.mergeDocuments(d1, d2, d3);
            assertNotNull(merged);
            try (PdfDocument check = PdfDocument.open(merged)) {
                assertEquals(expected, check.pageCount());
            }
        }
    }
}
