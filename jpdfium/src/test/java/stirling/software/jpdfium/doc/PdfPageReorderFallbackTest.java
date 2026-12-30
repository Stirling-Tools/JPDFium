package stirling.software.jpdfium.doc;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNotNull;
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
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.panama.NativeRuntime;

/** Verifies PDFium reorder fallback preserves bookmark targets and refuses lossy fallbacks. */
class PdfPageReorderFallbackTest {

    private static byte[] buildPdf(boolean withOutlines, boolean withStructTree,
                                   boolean withEncryption) throws IOException {
        try (PDDocument pd = new PDDocument();
             ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            PDType1Font font = new PDType1Font(Standard14Fonts.FontName.HELVETICA);
            PDDocumentOutline outline = withOutlines ? new PDDocumentOutline() : null;
            if (outline != null) {
                pd.getDocumentCatalog().setDocumentOutline(outline);
            }
            PDStructureTreeRoot structRoot = withStructTree ? new PDStructureTreeRoot() : null;
            if (structRoot != null) {
                PDMarkInfo markInfo = new PDMarkInfo();
                markInfo.setMarked(true);
                pd.getDocumentCatalog().setMarkInfo(markInfo);
                pd.getDocumentCatalog().setStructureTreeRoot(structRoot);
            }
            for (int i = 0; i < 3; i++) {
                PDPage page = new PDPage(PDRectangle.A4);
                pd.addPage(page);
                try (PDPageContentStream cs = new PDPageContentStream(pd, page)) {
                    cs.beginText();
                    cs.setFont(font, 12);
                    cs.newLineAtOffset(50, 750);
                    cs.showText("FALLBACK_PAGE_" + (i + 1));
                    cs.endText();
                }
                if (outline != null) {
                    PDOutlineItem item = new PDOutlineItem();
                    item.setTitle("Chapter " + (i + 1));
                    PDPageFitDestination dest = new PDPageFitDestination();
                    dest.setPage(page);
                    item.setDestination(dest);
                    outline.addLast(item);
                }
                if (structRoot != null && i == 0) {
                    PDStructureElement para = new PDStructureElement("P", structRoot);
                    para.setPage(page);
                    structRoot.appendKid(para);
                }
            }
            if (withEncryption) {
                StandardProtectionPolicy spp =
                        new StandardProtectionPolicy("owner-secret", "", new AccessPermission());
                spp.setEncryptionKeyLength(128);
                pd.protect(spp);
            }
            pd.save(out);
            return out.toByteArray();
        }
    }

    @Test
    void pdfiumFallbackRemapsBookmarkDestinationsOnFileAndBytes(@TempDir Path tempDir)
            throws IOException {
        assumeTrue(!NativeRuntime.isStub(), "requires real PDFium native bridge");
        byte[] src = buildPdf(true, false, false);
        Path inPath = tempDir.resolve("bookmarked.pdf");
        Path outPath = tempDir.resolve("reordered.pdf");
        Files.write(inPath, src);

        List<Integer> order = List.of(2, 0, 1);
        PdfPageReorder.reorderWithPdfiumFallback(inPath, outPath, order);
        byte[] fileResult = Files.readAllBytes(outPath);
        byte[] byteResult = PdfPageReorder.reorderBytesWithPdfiumFallback(src, order);

        for (byte[] result : List.of(fileResult, byteResult)) {
            try (PDDocument pd = Loader.loadPDF(result)) {
                assertEquals(3, pd.getNumberOfPages());
                PDDocumentOutline outOutline = pd.getDocumentCatalog().getDocumentOutline();
                assertNotNull(outOutline, "PDFium fallback must preserve bookmarks");
                int seen = 0;
                for (PDOutlineItem item : outOutline.children()) {
                    PDPage target = item.findDestinationPage(pd);
                    assertNotNull(target, "bookmark destination must resolve: " + item.getTitle());
                    int targetIdx = pd.getPages().indexOf(target);
                    int expectedIdx = switch (item.getTitle()) {
                        case "Chapter 3" -> 0;
                        case "Chapter 1" -> 1;
                        case "Chapter 2" -> 2;
                        default -> -1;
                    };
                    assertEquals(expectedIdx, targetIdx,
                            "fallback bookmark " + item.getTitle() + " must resolve to moved page");
                    seen++;
                }
                assertEquals(3, seen);

                PDFTextStripper stripper = new PDFTextStripper();
                stripper.setStartPage(1);
                stripper.setEndPage(1);
                assertTrue(stripper.getText(pd).contains("FALLBACK_PAGE_3"));
                stripper.setStartPage(2);
                stripper.setEndPage(2);
                assertTrue(stripper.getText(pd).contains("FALLBACK_PAGE_1"));
                stripper.setStartPage(3);
                stripper.setEndPage(3);
                assertTrue(stripper.getText(pd).contains("FALLBACK_PAGE_2"));
            }
        }
    }

    @Test
    void pdfiumFallbackRefusesTaggedAndEncryptedDocuments(@TempDir Path tempDir) throws IOException {
        assumeTrue(!NativeRuntime.isStub(), "requires real PDFium native bridge");
        byte[] tagged = buildPdf(true, true, false);
        Path taggedIn = tempDir.resolve("tagged.pdf");
        Path taggedOut = tempDir.resolve("tagged-out.pdf");
        Files.write(taggedIn, tagged);
        assertThrows(JPDFiumException.class,
                () -> PdfPageReorder.reorderWithPdfiumFallback(taggedIn, taggedOut, List.of(2, 0, 1)),
                "PDFium fallback must refuse tagged PDF instead of breaking /StructTreeRoot");
        assertThrows(JPDFiumException.class,
                () -> PdfPageReorder.reorderBytesWithPdfiumFallback(tagged, List.of(2, 0, 1)));

        byte[] encrypted = buildPdf(true, false, true);
        Path encIn = tempDir.resolve("enc.pdf");
        Path encOut = tempDir.resolve("enc-out.pdf");
        Files.write(encIn, encrypted);
        assertThrows(JPDFiumException.class,
                () -> PdfPageReorder.reorderWithPdfiumFallback(encIn, encOut, List.of(2, 0, 1)),
                "PDFium fallback must refuse encrypted PDF instead of stripping encryption");
        assertThrows(JPDFiumException.class,
                () -> PdfPageReorder.reorderBytesWithPdfiumFallback(encrypted, List.of(2, 0, 1)));
    }
}
