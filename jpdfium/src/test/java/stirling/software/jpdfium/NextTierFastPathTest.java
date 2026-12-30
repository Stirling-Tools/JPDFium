package stirling.software.jpdfium;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;

import org.apache.pdfbox.Loader;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.PDPageContentStream;
import org.apache.pdfbox.pdmodel.common.PDRectangle;
import org.apache.pdfbox.pdmodel.font.PDType1Font;
import org.apache.pdfbox.pdmodel.font.Standard14Fonts;
import org.apache.pdfbox.text.PDFTextStripper;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

import stirling.software.jpdfium.doc.PdfOptimizer;
import stirling.software.jpdfium.doc.PdfPageReorder;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.model.Rect;
import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.panama.QpdfLib;

/** Tests incremental saves, QPDF-backed page reordering, and parallel libdeflate optimization. */
class NextTierFastPathTest {

    private static byte[] multiPagePdf(int pages, int linesPerPage, boolean compress)
            throws IOException {
        try (PDDocument doc = new PDDocument()) {
            PDType1Font font = new PDType1Font(Standard14Fonts.FontName.HELVETICA);
            for (int i = 0; i < pages; i++) {
                PDPage page = new PDPage(PDRectangle.A4);
                doc.addPage(page);
                try (PDPageContentStream cs = new PDPageContentStream(
                        doc, page, PDPageContentStream.AppendMode.OVERWRITE, compress)) {
                    cs.beginText();
                    cs.setFont(font, 12);
                    cs.newLineAtOffset(50, 760);
                    cs.showText("MARKER_PAGE_" + (i + 1));
                    for (int l = 0; l < linesPerPage; l++) {
                        cs.newLineAtOffset(0, -14);
                        cs.showText("Repeated line " + l + " on page " + (i + 1)
                                + " for parallel libdeflate stream testing 0123456789");
                    }
                    cs.endText();
                }
            }
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            doc.save(out);
            return out.toByteArray();
        }
    }

    private static String pageText(byte[] pdfBytes, int oneBasedPage) throws IOException {
        try (PDDocument doc = Loader.loadPDF(pdfBytes)) {
            PDFTextStripper stripper = new PDFTextStripper();
            stripper.setStartPage(oneBasedPage);
            stripper.setEndPage(oneBasedPage);
            return stripper.getText(doc);
        }
    }

    @Test
    void saveIncrementalPreservesUnredactedDocAndRefusesAfterRedaction(@TempDir Path tempDir)
            throws IOException {
        assumeTrue(!NativeRuntime.isStub(), "requires real PDFium native bridge");
        byte[] src = multiPagePdf(3, 5, true);
        Path outPath = tempDir.resolve("inc.pdf");

        try (PdfDocument doc = PdfDocument.open(src)) {
            byte[] incBytes = doc.saveIncrementalBytes();
            assertTrue(incBytes.length > 0);
            try (PdfDocument reopened = PdfDocument.open(incBytes)) {
                assertEquals(3, reopened.pageCount());
            }

            doc.saveIncremental(outPath);
            assertTrue(Files.size(outPath) > 0);
            try (PdfDocument reopened = PdfDocument.open(outPath)) {
                assertEquals(3, reopened.pageCount());
            }

            try (PdfPage page = doc.page(0)) {
                page.redactRegion(new Rect(40, 700, 200, 80), 0xFF000000, true);
            }
            assertThrows(JPDFiumException.class, doc::saveIncrementalBytes);
            assertThrows(JPDFiumException.class,
                    () -> doc.saveIncremental(tempDir.resolve("refused.pdf")));
        }
    }

    @Test
    void reorderFastPathMatchesPageOrderFileAndBytes(@TempDir Path tempDir) throws IOException {
        assumeTrue(!NativeRuntime.isStub(), "requires real PDFium/QPDF native bridge");
        byte[] src = multiPagePdf(5, 2, true);
        Path inFile = tempDir.resolve("in.pdf");
        Files.write(inFile, src);

        Path reorderedFile = tempDir.resolve("reordered.pdf");
        PdfPageReorder.reorder(inFile, reorderedFile, List.of(4, 2, 0, 3, 1));
        byte[] reorderedDisk = Files.readAllBytes(reorderedFile);
        assertTrue(pageText(reorderedDisk, 1).contains("MARKER_PAGE_5"));
        assertTrue(pageText(reorderedDisk, 2).contains("MARKER_PAGE_3"));
        assertTrue(pageText(reorderedDisk, 3).contains("MARKER_PAGE_1"));
        assertTrue(pageText(reorderedDisk, 4).contains("MARKER_PAGE_4"));
        assertTrue(pageText(reorderedDisk, 5).contains("MARKER_PAGE_2"));

        byte[] reversedMem = PdfPageReorder.reverse(src);
        assertTrue(pageText(reversedMem, 1).contains("MARKER_PAGE_5"));
        assertTrue(pageText(reversedMem, 5).contains("MARKER_PAGE_1"));

        Path swappedFile = tempDir.resolve("swapped.pdf");
        PdfPageReorder.swapPages(inFile, swappedFile, 0, 4);
        byte[] swappedDisk = Files.readAllBytes(swappedFile);
        assertTrue(pageText(swappedDisk, 1).contains("MARKER_PAGE_5"));
        assertTrue(pageText(swappedDisk, 5).contains("MARKER_PAGE_1"));

        Path movedFile = tempDir.resolve("moved.pdf");
        PdfPageReorder.movePage(inFile, movedFile, 4, 0);
        byte[] movedDisk = Files.readAllBytes(movedFile);
        assertTrue(pageText(movedDisk, 1).contains("MARKER_PAGE_5"));
        assertTrue(pageText(movedDisk, 2).contains("MARKER_PAGE_1"));

        assertThrows(IllegalArgumentException.class,
                () -> PdfPageReorder.reorder(src, List.of(0, 1, 2)));
        assertThrows(IllegalArgumentException.class,
                () -> PdfPageReorder.reorder(src, List.of(0, 0, 2, 3, 4)));
    }

    @Test
    void parallelLibdeflateRecompressAndCompressStreams(@TempDir Path tempDir) throws IOException {
        assumeTrue(!NativeRuntime.isStub() && QpdfLib.isSupported(), "requires real QPDF bridge");
        // 24 pages with ~200 KB of streams to cross the parallel libdeflate threshold (>= 8 jobs & >= 128 KiB).
        byte[] flateSrc = multiPagePdf(24, 180, true);
        Path flateIn = tempDir.resolve("flate-in.pdf");
        Path flateOut = tempDir.resolve("flate-out.pdf");
        Files.write(flateIn, flateSrc);

        int flags = PdfOptimizer.RECOMPRESS_FLATE | PdfOptimizer.COMPRESS_STREAMS;
        assertTrue(QpdfLib.optimizeFile(flateIn, flateOut, flags, 6, -1, -1, -1, -1));
        byte[] optFlate = Files.readAllBytes(flateOut);
        assertTrue(optFlate.length > 0 && optFlate.length <= flateSrc.length);
        assertTrue(pageText(optFlate, 1).contains("MARKER_PAGE_1"));
        assertTrue(pageText(optFlate, 24).contains("MARKER_PAGE_24"));

        // Uncompressed streams path (compress_streams without recompress_flate)
        byte[] rawSrc = multiPagePdf(16, 180, false);
        Path rawIn = tempDir.resolve("raw-in.pdf");
        Path rawOut = tempDir.resolve("raw-out.pdf");
        Files.write(rawIn, rawSrc);
        assertTrue(QpdfLib.optimizeFile(
                rawIn, rawOut, PdfOptimizer.COMPRESS_STREAMS, 6, -1, -1, -1, -1));
        byte[] optRaw = Files.readAllBytes(rawOut);
        assertTrue(optRaw.length > 0 && optRaw.length < rawSrc.length / 2);
        assertTrue(pageText(optRaw, 1).contains("MARKER_PAGE_1"));
        assertTrue(pageText(optRaw, 16).contains("MARKER_PAGE_16"));
    }
}
