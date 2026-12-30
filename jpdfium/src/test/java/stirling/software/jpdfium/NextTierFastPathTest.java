package stirling.software.jpdfium;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertInstanceOf;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;
import java.util.zip.Deflater;

import org.apache.pdfbox.Loader;
import org.apache.pdfbox.cos.COSDictionary;
import org.apache.pdfbox.cos.COSName;
import org.apache.pdfbox.cos.COSStream;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.PDPageContentStream;
import org.apache.pdfbox.pdmodel.common.PDRectangle;
import org.apache.pdfbox.pdmodel.documentinterchange.logicalstructure.PDMarkInfo;
import org.apache.pdfbox.pdmodel.documentinterchange.logicalstructure.PDStructureElement;
import org.apache.pdfbox.pdmodel.documentinterchange.logicalstructure.PDStructureTreeRoot;
import org.apache.pdfbox.pdmodel.encryption.AccessPermission;
import org.apache.pdfbox.pdmodel.encryption.StandardProtectionPolicy;
import org.apache.pdfbox.pdmodel.font.PDType1Font;
import org.apache.pdfbox.pdmodel.font.Standard14Fonts;
import org.apache.pdfbox.pdmodel.interactive.documentnavigation.destination.PDPageFitDestination;
import org.apache.pdfbox.pdmodel.interactive.documentnavigation.outline.PDDocumentOutline;
import org.apache.pdfbox.pdmodel.interactive.documentnavigation.outline.PDOutlineItem;
import org.apache.pdfbox.text.PDFTextStripper;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

import stirling.software.jpdfium.doc.PdfOptimizer;
import stirling.software.jpdfium.doc.PdfPageReorder;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.model.Rect;
import stirling.software.jpdfium.model.SaveOptions;
import stirling.software.jpdfium.panama.JpdfiumLib;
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
            // Apply a non-redaction edit so both incremental saves must persist
            // the edit alongside the retained original page text.
            try (PdfPage page = doc.page(0)) {
                page.setMediaBox(Rect.of(0, 0, 500, 700));
            }

            byte[] incBytes = doc.saveIncrementalBytes();
            assertTrue(incBytes.length > 0);
            doc.saveIncremental(outPath);
            assertTrue(Files.size(outPath) > 0);

            for (byte[] saved : List.of(incBytes, Files.readAllBytes(outPath))) {
                try (PDDocument pd = Loader.loadPDF(saved)) {
                    assertEquals(3, pd.getNumberOfPages());
                    PDRectangle box = pd.getPage(0).getMediaBox();
                    assertEquals(500f, box.getWidth(), 0.5f,
                            "incremental save must persist edited MediaBox width");
                    assertEquals(700f, box.getHeight(), 0.5f,
                            "incremental save must persist edited MediaBox height");
                    PDFTextStripper stripper = new PDFTextStripper();
                    for (int p = 1; p <= 3; p++) {
                        stripper.setStartPage(p);
                        stripper.setEndPage(p);
                        assertTrue(stripper.getText(pd).contains("MARKER_PAGE_" + p),
                                "incremental save must retain page " + p + " content");
                    }
                }
            }

            // Streaming incremental save enforces maxOutputBytes before publishing
            // and preserves the native ERR_TOO_LARGE status code.
            Path cappedOut = tempDir.resolve("inc-capped.pdf");
            JPDFiumException cappedEx = assertThrows(JPDFiumException.class,
                    () -> doc.saveIncremental(cappedOut, SaveOptions.maxOutputBytes(64)));
            assertEquals(JpdfiumLib.ERR_TOO_LARGE, cappedEx.nativeCode(),
                    "capped incremental save must preserve ERR_TOO_LARGE");
            assertFalse(Files.exists(cappedOut), "capped incremental save must not publish");

            try (PdfPage page = doc.page(0)) {
                page.redactRegion(new Rect(40, 700, 200, 80), 0xFF000000, true);
            }
            assertThrows(JPDFiumException.class, doc::saveIncrementalBytes);
            assertThrows(JPDFiumException.class,
                    () -> doc.saveIncremental(tempDir.resolve("refused.pdf")));
        }
    }

    @Test
    void reorderPreservesOutlinesTaggingAndEncryption(@TempDir Path tempDir) throws IOException {
        assumeTrue(!NativeRuntime.isStub() && QpdfLib.isSupported(), "requires real QPDF bridge");
        byte[] richBytes;
        try (PDDocument pd = new PDDocument()) {
            PDType1Font font = new PDType1Font(Standard14Fonts.FontName.HELVETICA);
            PDDocumentOutline outline = new PDDocumentOutline();
            pd.getDocumentCatalog().setDocumentOutline(outline);
            PDMarkInfo markInfo = new PDMarkInfo();
            markInfo.setMarked(true);
            pd.getDocumentCatalog().setMarkInfo(markInfo);
            PDStructureTreeRoot structRoot = new PDStructureTreeRoot();
            pd.getDocumentCatalog().setStructureTreeRoot(structRoot);

            for (int i = 0; i < 3; i++) {
                PDPage page = new PDPage(PDRectangle.A4);
                pd.addPage(page);
                try (PDPageContentStream cs = new PDPageContentStream(pd, page)) {
                    cs.beginText();
                    cs.setFont(font, 12);
                    cs.newLineAtOffset(50, 750);
                    cs.showText("RICH_PAGE_" + (i + 1));
                    cs.endText();
                }
                PDOutlineItem item = new PDOutlineItem();
                item.setTitle("Chapter " + (i + 1));
                PDPageFitDestination dest = new PDPageFitDestination();
                dest.setPage(page);
                item.setDestination(dest);
                outline.addLast(item);
                if (i == 0) {
                    PDStructureElement para = new PDStructureElement("P", structRoot);
                    para.setPage(page);
                    structRoot.appendKid(para);
                }
            }
            // Empty user password with owner password -> encrypted PDF readable by default probe.
            AccessPermission ap = new AccessPermission();
            StandardProtectionPolicy spp = new StandardProtectionPolicy("owner-secret", "", ap);
            spp.setEncryptionKeyLength(128);
            pd.protect(spp);

            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pd.save(out);
            richBytes = out.toByteArray();
        }

        Path inPath = tempDir.resolve("rich-enc.pdf");
        Path outPath = tempDir.resolve("rich-reordered.pdf");
        Files.write(inPath, richBytes);

        PdfPageReorder.reorder(inPath, outPath, List.of(2, 0, 1));
        byte[] reorderedFile = Files.readAllBytes(outPath);
        byte[] reorderedMem = PdfPageReorder.reorder(richBytes, List.of(2, 0, 1));

        for (byte[] result : List.of(reorderedFile, reorderedMem)) {
            try (PDDocument pd = Loader.loadPDF(result, "")) {
                assertEquals(3, pd.getNumberOfPages());
                assertTrue(pd.isEncrypted(), "reorder must preserve document encryption");
                COSDictionary catalog = pd.getDocumentCatalog().getCOSObject();
                assertTrue(catalog.containsKey(COSName.OUTLINES), "reorder must preserve /Outlines");
                assertTrue(catalog.containsKey(COSName.STRUCT_TREE_ROOT),
                        "reorder must preserve /StructTreeRoot");
                assertTrue(catalog.containsKey(COSName.MARK_INFO),
                        "reorder must preserve /MarkInfo");
                // Verify bookmark destinations follow the moved page objects:
                // original [0, 1, 2] -> reordered [2, 0, 1], so Chapter 3 -> 0,
                // Chapter 1 -> 1, Chapter 2 -> 2.
                PDDocumentOutline outOutline = pd.getDocumentCatalog().getDocumentOutline();
                assertNotNull(outOutline, "reorder must preserve outline root");
                int seenItems = 0;
                for (PDOutlineItem item : outOutline.children()) {
                    PDPage target = item.findDestinationPage(pd);
                    assertNotNull(target, "outline destination must resolve: " + item.getTitle());
                    int targetIdx = pd.getPages().indexOf(target);
                    int expectedIdx = switch (item.getTitle()) {
                        case "Chapter 3" -> 0;
                        case "Chapter 1" -> 1;
                        case "Chapter 2" -> 2;
                        default -> -1;
                    };
                    assertEquals(expectedIdx, targetIdx,
                            "bookmark " + item.getTitle() + " must follow its page");
                    seenItems++;
                }
                assertEquals(3, seenItems);
                // Verify the populated structure element's /Pg reference still
                // points to original page 0 (now at index 1).
                PDStructureTreeRoot outStruct = pd.getDocumentCatalog().getStructureTreeRoot();
                assertNotNull(outStruct, "reorder must preserve structure tree root");
                assertFalse(outStruct.getKids().isEmpty());
                PDStructureElement firstKid =
                        assertInstanceOf(PDStructureElement.class, outStruct.getKids().getFirst());
                PDPage structPage = firstKid.getPage();
                assertNotNull(structPage, "structure element /Pg must resolve");
                assertEquals(1, pd.getPages().indexOf(structPage),
                        "structure element must follow original page 0 to index 1");
                PDFTextStripper stripper = new PDFTextStripper();
                stripper.setStartPage(1);
                stripper.setEndPage(1);
                assertTrue(stripper.getText(pd).contains("RICH_PAGE_3"));
                stripper.setStartPage(2);
                stripper.setEndPage(2);
                assertTrue(stripper.getText(pd).contains("RICH_PAGE_1"));
                stripper.setStartPage(3);
                stripper.setEndPage(3);
                assertTrue(stripper.getText(pd).contains("RICH_PAGE_2"));
            }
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

    @Test
    void optimizeHonorsDecodeLevelNoneBeforeLibdeflateRecompress() throws IOException {
        assumeTrue(!NativeRuntime.isStub() && QpdfLib.isSupported(), "requires real QPDF bridge");
        // Build a PDF with a valid stored (level-0) Flate stream containing highly
        // compressible repeated text. When decodeLevel=0 (DECODE_LEVEL_NONE), QPDF
        // must not decode or replace the existing filtered stream bytes even if
        // RECOMPRESS_FLATE is set.
        byte[] plain = ("BT /F1 12 Tf 50 750 Td (" + "A".repeat(4096) + ") Tj ET\n")
                .getBytes(StandardCharsets.US_ASCII);
        Deflater deflater = new Deflater(Deflater.NO_COMPRESSION);
        byte[] level0Flate;
        try {
            deflater.setInput(plain);
            deflater.finish();
            ByteArrayOutputStream zout = new ByteArrayOutputStream();
            byte[] buf = new byte[1024];
            while (!deflater.finished()) {
                int n = deflater.deflate(buf);
                zout.write(buf, 0, n);
            }
            level0Flate = zout.toByteArray();
        } finally {
            deflater.end();
        }

        byte[] inputPdf;
        try (PDDocument pd = new PDDocument(); ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            PDPage page = new PDPage(PDRectangle.A4);
            pd.addPage(page);
            COSStream stream = pd.getDocument().createCOSStream();
            stream.setItem(COSName.FILTER, COSName.FLATE_DECODE);
            try (OutputStream os = stream.createRawOutputStream()) {
                os.write(level0Flate);
            }
            page.getCOSObject().setItem(COSName.CONTENTS, stream);
            pd.save(out);
            inputPdf = out.toByteArray();
        }

        // decodeLevel = 0 corresponds to qpdf_dl_none (DECODE_LEVEL_NONE).
        byte[] optimized = QpdfLib.optimize(inputPdf, PdfOptimizer.RECOMPRESS_FLATE, 9, -1, -1, 0);
        assertNotNull(optimized);
        try (PDDocument pd = Loader.loadPDF(optimized)) {
            COSStream outStream =
                    assertInstanceOf(COSStream.class,
                            pd.getPage(0).getCOSObject().getDictionaryObject(COSName.CONTENTS));
            byte[] outRaw;
            try (var is = outStream.createRawInputStream()) {
                outRaw = is.readAllBytes();
            }
            assertArrayEquals(level0Flate, outRaw,
                    "DECODE_LEVEL_NONE must preserve existing Flate stream raw bytes");
        }
    }
}
