package stirling.software.jpdfium.doc;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

import java.awt.Color;
import java.awt.Graphics2D;
import java.awt.image.BufferedImage;
import java.io.ByteArrayOutputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Base64;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import javax.imageio.ImageIO;
import org.apache.pdfbox.Loader;
import org.apache.pdfbox.cos.COSBase;
import org.apache.pdfbox.cos.COSDictionary;
import org.apache.pdfbox.cos.COSName;
import org.apache.pdfbox.cos.COSObject;
import org.apache.pdfbox.cos.COSObjectKey;
import org.apache.pdfbox.cos.COSStream;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.PDPageContentStream;
import org.apache.pdfbox.pdmodel.PDResources;
import org.apache.pdfbox.pdmodel.common.PDRectangle;
import org.apache.pdfbox.pdmodel.font.PDType1Font;
import org.apache.pdfbox.pdmodel.font.Standard14Fonts;
import org.apache.pdfbox.pdmodel.graphics.image.PDImageXObject;
import org.apache.pdfbox.pdmodel.interactive.annotation.PDAnnotationUnknown;
import org.junit.jupiter.api.BeforeAll;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;
import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.model.Rect;
import stirling.software.jpdfium.panama.JpdfiumLib;
import stirling.software.jpdfium.panama.NativeLoader;
import stirling.software.jpdfium.panama.NativeRuntime;

class MergeFastPathTest {

    @BeforeAll
    static void init() {
        NativeLoader.ensureLoaded();
        assumeTrue(NativeRuntime.isFull(), "merge fast path tests require real PDFium natives");
        assumeTrue(PdfMerger.isSupported(), "merge fast path tests require qpdf merge support");
    }

    private static void assertSameMergedDocument(byte[] expected, byte[] actual) throws Exception {
        assertNotNull(actual);
        try (PdfDocument expDoc = PdfDocument.open(expected);
                PdfDocument actDoc = PdfDocument.open(actual)) {
            assertEquals(expDoc.pageCount(), actDoc.pageCount(), "page count mismatch");
            for (int i = 0; i < expDoc.pageCount(); i++) {
                try (PdfPage ep = expDoc.page(i);
                        PdfPage ap = actDoc.page(i)) {
                    assertEquals(ep.extractText(), ap.extractText(), "page " + i + " text mismatch");
                    assertEquals(ep.getMediaBox().width(), ap.getMediaBox().width(), 0.01f);
                    assertEquals(ep.getMediaBox().height(), ap.getMediaBox().height(), 0.01f);
                }
            }
        }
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
            assertSameMergedDocument(expected, PdfMerger.mergeDocuments(bytesA, bytesB));
            assertSameMergedDocument(expected, PdfMerger.mergeDocuments(fileA, fileB));
            assertSameMergedDocument(expected, PdfMerger.mergeDocuments(bytesA, fileB));
        }
    }

    @Test
    void fileBackedMergeIgnoresOnDiskReplacementAfterOpen(@TempDir Path tempDir) throws Exception {
        Path pathA = tempDir.resolve("live-a.pdf");
        Files.write(pathA, singlePagePdf("OriginalSnapshot"));
        try (PdfDocument openA = PdfDocument.open(pathA)) {
            // Overwrite the path on disk after open; merge must still serialize
            // the opened handle's snapshot rather than re-reading the replaced file.
            Files.write(pathA, singlePagePdf("ReplacedOnDisk"));
            byte[] merged = PdfMerger.mergeDocuments(openA);
            assertNotNull(merged);
            try (PdfDocument reopened = PdfDocument.open(merged);
                    PdfPage page = reopened.page(0)) {
                assertTrue(page.extractText().contains("OriginalSnapshot"),
                        "merge must use opened snapshot, not replaced disk file");
            }
        }
    }

    @Test
    void mergePreservesNativeSaveRefusalAfterIncompleteRedaction() throws Exception {
        byte[] pdfA = singlePagePdf("Confidential");
        try (PdfDocument doc = PdfDocument.open(pdfA)) {
            try (PdfPage page = doc.page(0)) {
                // Simulate an incomplete native redaction failure while ensuring
                // the document cannot bypass native save refusal via raw sourceBytes.
                JpdfiumLib.pageMarkRedactionIncomplete(page.nativeHandle());
                doc.markContentModified();
            }
            assertThrows(JPDFiumException.class, () -> PdfMerger.mergeDocuments(doc));
        }
    }

    @Test
    void applyRedactionMethodsInvalidateSourceBytesBeforeMerge() throws Exception {
        // Pre-bake a REDACT annotation into the input PDF so PdfDocument.open(bytes)
        // starts at contentGeneration == 0 with retained sourceBytes and no prior
        // rawHandle() calls masking mutation tracking.
        byte[] withRedactAnnot = pdfWithExistingRedactAnnotation("TOP_SECRET_TOKEN");

        try (PdfDocument docSingle = PdfDocument.open(withRedactAnnot)) {
            assertEquals(0, docSingle.contentGeneration());
            try (PdfPage page = docSingle.page(0)) {
                page.applyRedaction(0);
            }
            assertTrue(docSingle.contentGeneration() > 0,
                    "applyRedaction must invalidate original sourceBytes");
            byte[] merged = PdfMerger.mergeDocuments(docSingle);
            assertNotNull(merged);
            try (PdfDocument reopened = PdfDocument.open(merged);
                    PdfPage page = reopened.page(0)) {
                assertFalse(page.extractText().contains("TOP_SECRET_TOKEN"),
                        "merge must not restore redacted text after applyRedaction");
            }
        }

        try (PdfDocument docAll = PdfDocument.open(withRedactAnnot)) {
            assertEquals(0, docAll.contentGeneration());
            try (PdfPage page = docAll.page(0)) {
                assertTrue(page.applyRedactions());
            }
            assertTrue(docAll.contentGeneration() > 0,
                    "applyRedactions must invalidate original sourceBytes");
            byte[] merged = PdfMerger.mergeDocuments(docAll);
            assertNotNull(merged);
            try (PdfDocument reopened = PdfDocument.open(merged);
                    PdfPage page = reopened.page(0)) {
                assertFalse(page.extractText().contains("TOP_SECRET_TOKEN"),
                        "merge must not restore redacted text after applyRedactions");
            }
        }
    }

    @Test
    void imageDeduplicationDoesNotCollideOnDelimiterKeys() throws Exception {
        // Construct two image XObjects with identical raw bytes whose decoded
        // dictionary keys would produce the exact same unescaped "k=v;" string:
        //   A: /W=0, /Width=1, /Width=2;/Z=3
        //   B: /W=0;/Width=1, /Width=2, /Z=3
        byte[] raw = new byte[] {0x10, 0x20};
        byte[] pdfA = collidingImagePdf(1, raw, true);
        byte[] pdfB = collidingImagePdf(2, raw, false);

        byte[] merged = PdfMerger.mergeBytes(List.of(pdfA, pdfB));
        assertNotNull(merged);
        try (PDDocument pd = Loader.loadPDF(merged)) {
            assertEquals(2, pd.getNumberOfPages());
            COSObjectKey key0 = null;
            COSObjectKey key1 = null;
            int width0 = -1;
            int width1 = -1;
            for (int p = 0; p < 2; p++) {
                PDPage page = pd.getPage(p);
                COSDictionary xobjs = page.getResources().getCOSObject()
                        .getCOSDictionary(COSName.XOBJECT);
                assertNotNull(xobjs);
                COSName name = xobjs.keySet().iterator().next();
                COSBase rawItem = xobjs.getItem(name);
                COSObjectKey key = rawItem instanceof COSObject obj ? obj.getKey() : null;
                var xobj = page.getResources().getXObject(name);
                assertTrue(xobj instanceof PDImageXObject);
                int w = ((PDImageXObject) xobj).getWidth();
                if (p == 0) {
                    key0 = key;
                    width0 = w;
                } else {
                    key1 = key;
                    width1 = w;
                }
            }
            assertEquals(1, width0, "first image must keep /Width 1");
            assertEquals(2, width1, "second image must keep /Width 2");
            assertNotNull(key0);
            assertNotNull(key1);
            assertFalse(key0.equals(key1),
                    "images with distinct dimensions must never deduplicate onto one object");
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
            // Verify every page retains the 256x256 image XObject and all four
            // pages reference a single deduplicated indirect object.
            try (PDDocument pd = Loader.loadPDF(merged)) {
                assertEquals(4, pd.getNumberOfPages());
                Set<COSObjectKey> imageObjectKeys = new HashSet<>();
                for (int i = 0; i < 4; i++) {
                    PDPage page = pd.getPage(i);
                    COSDictionary xobjs = page.getResources().getCOSObject()
                            .getCOSDictionary(COSName.XOBJECT);
                    assertNotNull(xobjs, "page " + i + " must keep XObject resources");
                    int pageImages = 0;
                    for (COSName name : xobjs.keySet()) {
                        COSBase raw = xobjs.getItem(name);
                        if (raw instanceof COSObject obj && obj.getKey() != null) {
                            imageObjectKeys.add(obj.getKey());
                        }
                        var xobj = page.getResources().getXObject(name);
                        if (xobj instanceof PDImageXObject img) {
                            assertEquals(256, img.getWidth());
                            assertEquals(256, img.getHeight());
                            pageImages++;
                        }
                    }
                    assertEquals(1, pageImages, "page " + i + " must retain its image XObject");
                }
                assertEquals(1, imageObjectKeys.size(),
                        "all four pages should share one deduplicated image object");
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

    private static byte[] pdfWithExistingRedactAnnotation(String secret) throws Exception {
        try (PDDocument doc = new PDDocument();
                ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            doc.addPage(page);
            writeTextPage(doc, page, secret);
            COSDictionary annotDict = new COSDictionary();
            annotDict.setName(COSName.TYPE, "Annot");
            annotDict.setName(COSName.SUBTYPE, "Redact");
            PDAnnotationUnknown redactAnnot = new PDAnnotationUnknown(annotDict);
            redactAnnot.setRectangle(new PDRectangle(60, 690, 260, 30));
            page.getAnnotations().add(redactAnnot);
            doc.save(out);
            return out.toByteArray();
        }
    }

    private static byte[] collidingImagePdf(int width, byte[] rawPixels, boolean variantA)
            throws Exception {
        try (PDDocument doc = new PDDocument();
                ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            doc.addPage(page);
            COSStream imgStream = doc.getDocument().createCOSStream();
            imgStream.setName(COSName.TYPE, "XObject");
            imgStream.setName(COSName.SUBTYPE, "Image");
            imgStream.setInt(COSName.WIDTH, width);
            imgStream.setInt(COSName.HEIGHT, 1);
            imgStream.setInt(COSName.BITS_PER_COMPONENT, 8);
            imgStream.setName(COSName.COLORSPACE, "DeviceGray");
            if (variantA) {
                imgStream.setInt(COSName.getPDFName("W"), 0);
                imgStream.setInt(COSName.getPDFName("Width=2;/Z"), 3);
            } else {
                imgStream.setInt(COSName.getPDFName("W=0;/Width"), 1);
                imgStream.setInt(COSName.getPDFName("Z"), 3);
            }
            try (OutputStream os = imgStream.createRawOutputStream()) {
                os.write(rawPixels);
            }
            PDResources resources = new PDResources();
            COSDictionary xobjs = new COSDictionary();
            xobjs.setItem(COSName.getPDFName("Im0"), imgStream);
            resources.getCOSObject().setItem(COSName.XOBJECT, xobjs);
            page.setResources(resources);
            doc.save(out);
            return out.toByteArray();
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
