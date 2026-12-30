package stirling.software.jpdfium;

import java.awt.image.BufferedImage;
import java.io.ByteArrayOutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.stream.Collectors;

import org.apache.pdfbox.Loader;
import org.apache.pdfbox.cos.COSDictionary;
import org.apache.pdfbox.cos.COSName;
import org.apache.pdfbox.cos.COSObject;
import org.apache.pdfbox.cos.COSStream;
import org.apache.pdfbox.cos.COSString;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDDocumentCatalog;
import org.apache.pdfbox.pdmodel.PDDestinationNameTreeNode;
import org.apache.pdfbox.pdmodel.PDDocumentNameDictionary;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.PDPageContentStream;
import org.apache.pdfbox.pdmodel.PDResources;
import org.apache.pdfbox.pdmodel.common.PDMetadata;
import org.apache.pdfbox.pdmodel.common.PDPageLabelRange;
import org.apache.pdfbox.pdmodel.common.PDPageLabels;
import org.apache.pdfbox.pdmodel.common.PDRectangle;
import org.apache.pdfbox.pdmodel.font.PDType1Font;
import org.apache.pdfbox.pdmodel.font.Standard14Fonts;
import org.apache.pdfbox.pdmodel.interactive.annotation.PDAnnotationWidget;
import org.apache.pdfbox.pdmodel.interactive.documentnavigation.destination.PDPageDestination;
import org.apache.pdfbox.pdmodel.interactive.documentnavigation.destination.PDPageFitDestination;
import org.apache.pdfbox.pdmodel.interactive.form.PDAcroForm;
import org.apache.pdfbox.pdmodel.interactive.form.PDField;
import org.apache.pdfbox.pdmodel.interactive.form.PDTextField;
import org.apache.pdfbox.pdmodel.interactive.viewerpreferences.PDViewerPreferences;
import org.apache.pdfbox.rendering.PDFRenderer;
import org.apache.pdfbox.text.PDFTextStripper;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

import stirling.software.jpdfium.doc.ActionType;
import stirling.software.jpdfium.doc.Bookmark;
import stirling.software.jpdfium.doc.PdfBookmarkEditor;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.exception.RedactIncompleteException;
import stirling.software.jpdfium.exception.UncommittedMarksException;
import stirling.software.jpdfium.model.Rect;
import stirling.software.jpdfium.model.StorageOptions;
import stirling.software.jpdfium.panama.JpdfiumLib;
import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.panama.QpdfLib;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertInstanceOf;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

/**
 * Merge/split must treat forms, bookmarks and annotations the same on the
 * file-backed and bytes paths, and keep the document-level data a qpdf merge
 * or extract used to drop: form fields, page labels, named destinations,
 * viewer preferences and the document language.
 */
class PdfMergeSplitPreservationTest {

    private static final StorageOptions FILE_ONLY = StorageOptions.builder().file().build();
    private static final StorageOptions MEMORY_ONLY = StorageOptions.builder().memory().build();

    private static Path fixture(String name) {
        return Path.of("src/test/resources/pdfs/general", name);
    }

    private static int formFieldCount(byte[] pdf) throws Exception {
        try (PDDocument doc = Loader.loadPDF(pdf)) {
            PDAcroForm form = doc.getDocumentCatalog().getAcroForm();
            return form == null ? 0 : form.getFields().size();
        }
    }

    private static int annotCount(byte[] pdf) throws Exception {
        int total = 0;
        try (PdfDocument doc = PdfDocument.open(pdf)) {
            for (int i = 0; i < doc.pageCount(); i++) {
                try (PdfPage page = doc.page(i)) {
                    total += page.annotations().size();
                }
            }
        }
        return total;
    }

    @Test
    void mergeKeepsAnnotsAndMatchesFormsOnBothPaths(@TempDir Path tmp) throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        assumeTrue(QpdfLib.isMergeFilesSupported(), "needs file-backed qpdf merge symbol");
        Path forms = fixture("all_form_fields.pdf");
        Path text = tmp.resolve("text.pdf");
        Files.write(text, SyntheticPdfFactory.createDiverse(2));

        Path fileOut = tmp.resolve("merged-file.pdf");
        PdfMerge.mergeFilesToFile(List.of(forms, text), fileOut);
        byte[] fileBytes = Files.readAllBytes(fileOut);

        byte[] bytesPath;
        try (PdfDocument merged = PdfMerge.mergeFiles(List.of(forms, text))) {
            bytesPath = merged.saveBytes();
        }

        int annots = annotCount(bytesPath);
        assertTrue(annots > 0, "merged output must carry annotations");
        assertEquals(annots, annotCount(fileBytes),
                "annotation count must agree between merge paths");
        assertEquals(formFieldCount(Files.readAllBytes(forms)), formFieldCount(fileBytes),
                "merged output must keep the source's form fields");
        assertEquals(formFieldCount(bytesPath), formFieldCount(fileBytes),
                "form field count must agree between merge paths");
    }

    @Test
    void splitKeepsAnnotsAndMatchesFormsOnBothPaths(@TempDir Path tmp) throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        assumeTrue(QpdfLib.isExtractFileSupported(), "needs file-backed qpdf extract symbol");
        Path forms = fixture("all_form_fields.pdf");

        Path fileOut = tmp.resolve("part-file.pdf");
        PdfSplit.extractPageRangeToFile(forms, 0, 0, fileOut);
        byte[] fileBytes = Files.readAllBytes(fileOut);

        byte[] bytesPath;
        try (PdfDocument doc = PdfDocument.open(forms);
             PdfDocument part = PdfSplit.extractPageRange(doc, 0, 0)) {
            bytesPath = part.saveBytes();
        }

        int annots = annotCount(bytesPath);
        assertTrue(annots > 0, "split output must carry annotations");
        assertEquals(annots, annotCount(fileBytes),
                "annotation count must agree between split paths");
        assertEquals(formFieldCount(Files.readAllBytes(forms)), formFieldCount(fileBytes),
                "the only page's part must keep every form field");
        assertEquals(formFieldCount(bytesPath), formFieldCount(fileBytes),
                "form field count must agree between split paths");
    }

    @Test
    void mergeKeepsFieldsFromEveryInputAndTheFirstInputsCatalog(@TempDir Path tmp) throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        assumeTrue(QpdfLib.isMergeFilesSupported(), "needs file-backed qpdf merge symbol");
        assumeTrue(QpdfLib.isMergeSupported(), "needs in-memory qpdf merge symbol");
        Path a = tmp.resolve("a.pdf");
        Path b = tmp.resolve("b.pdf");
        Files.write(a, catalogRichPdf(4, "A"));
        Files.write(b, catalogRichPdf(3, "B"));

        Path fileOut = tmp.resolve("merged.pdf");
        PdfMerge.mergeFilesToFile(List.of(a, b), fileOut, FILE_ONLY);
        byte[] bytesPath;
        try (PdfDocument merged = PdfMerge.mergeFiles(List.of(a, b), MEMORY_ONLY)) {
            bytesPath = merged.saveBytes();
        }

        for (byte[] merged : List.of(Files.readAllBytes(fileOut), bytesPath)) {
            try (PDDocument doc = Loader.loadPDF(merged)) {
                PDDocumentCatalog catalog = doc.getDocumentCatalog();
                assertEquals(7, doc.getNumberOfPages());
                assertEquals(Map.of("Name", "A value", "Name+1", "B value"),
                        fieldValues(catalog.getAcroForm()),
                        "both inputs' fields and values survive, the clashing name renamed");
                assertArrayEquals(new String[] {"i", "ii", "1", "2", "i", "ii", "1"},
                        catalog.getPageLabels().getLabelsByPageIndices(),
                        "each input's page labels restart where its pages land");
                assertEquals("en-GB", catalog.getLanguage());
                assertTrue(catalog.getViewerPreferences().displayDocTitle());
                PDPageDestination destination = catalog.getNames().getDests().getValue("A-last");
                assertNotNull(destination, "the first input's named destinations survive");
                assertEquals(3, destination.retrievePageNumber(),
                        "A-last resolves to the first input's last output page");
            }
        }
    }

    @Test
    void extractKeepsOnlyTheFieldsOfItsPagesAndRenumbersLabels(@TempDir Path tmp) throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        assumeTrue(QpdfLib.isExtractFileSupported(), "needs file-backed qpdf extract symbol");
        assumeTrue(QpdfLib.isExtractSupported(), "needs in-memory qpdf extract symbol");
        Path source = tmp.resolve("source.pdf");
        Files.write(source, catalogRichPdf(4, "A"));

        Path withField = tmp.resolve("with-field.pdf");
        PdfSplit.extractPageRangeToFile(source, 1, 2, withField, FILE_ONLY);
        byte[] memoryPart;
        try (PdfDocument doc = PdfDocument.open(source);
             PdfDocument part = PdfSplit.extractPageRange(doc, 1, 2, MEMORY_ONLY)) {
            memoryPart = part.saveBytes();
        }
        for (byte[] part : List.of(Files.readAllBytes(withField), memoryPart)) {
            try (PDDocument doc = Loader.loadPDF(part)) {
                PDDocumentCatalog catalog = doc.getDocumentCatalog();
                assertEquals(Map.of("Name", "A value"), fieldValues(catalog.getAcroForm()));
                assertArrayEquals(new String[] {"ii", "1"}, catalog.getPageLabels().getLabelsByPageIndices());
                assertEquals("en-GB", catalog.getLanguage());
            }
        }

        Path withoutField = tmp.resolve("without-field.pdf");
        PdfSplit.extractPageRangeToFile(source, 3, 3, withoutField, FILE_ONLY);
        try (PDDocument doc = Loader.loadPDF(withoutField.toFile())) {
            assertNull(doc.getDocumentCatalog().getAcroForm(),
                    "a part with no field pages has no form");
            assertArrayEquals(new String[] {"2"},
                    doc.getDocumentCatalog().getPageLabels().getLabelsByPageIndices());
        }
    }

    @Test
    void autoFallbackPreservesCatalogEntries(@TempDir Path tmp) throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        assumeTrue(QpdfLib.isExtractFileSupported(), "needs file-backed qpdf extract symbol");
        Path source = tmp.resolve("catalog-fallback.pdf");
        Files.write(source, catalogRichPdf(4, "A"));

        var helper = PdfSplit.class.getDeclaredMethod("extractPageRange",
                PdfDocument.class, int.class, int.class, StorageOptions.class, boolean.class);
        helper.setAccessible(true);

        byte[] fallbackBytes;
        try (PdfDocument doc = PdfDocument.open(source);
             PdfDocument part = (PdfDocument) helper.invoke(
                     null, doc, 1, 2, StorageOptions.defaults(), false)) {
            fallbackBytes = part.saveBytes();
        }
        try (PDDocument doc = Loader.loadPDF(fallbackBytes)) {
            PDDocumentCatalog catalog = doc.getDocumentCatalog();
            assertEquals(Map.of("Name", "A value"), fieldValues(catalog.getAcroForm()));
            assertArrayEquals(new String[] {"ii", "1"},
                    catalog.getPageLabels().getLabelsByPageIndices());
            assertEquals("en-GB", catalog.getLanguage());
        }
    }

    @Test
    void manyRangesKeepRemappedBookmarks(@TempDir Path tmp) throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        assumeTrue(QpdfLib.isExtractRangesFilesSupported(), "needs the multi-range qpdf extract symbol");
        Path plain = tmp.resolve("plain.pdf");
        Files.write(plain, SyntheticPdfFactory.createDiverse(6));
        Path source = tmp.resolve("bookmarked.pdf");
        try (PdfDocument doc = PdfDocument.open(plain)) {
            PdfBookmarkEditor.setBookmarks(doc, List.of(
                    new Bookmark("First", 0, List.of(), ActionType.GOTO,
                            Optional.empty(), Optional.empty()),
                    new Bookmark("Fourth", 3, List.of(), ActionType.GOTO,
                            Optional.empty(), Optional.empty())), source);
        }
        List<int[]> ranges = List.of(new int[] {0, 1}, new int[] {2, 3});
        List<Path> outputs = List.of(tmp.resolve("part0.pdf"), tmp.resolve("part1.pdf"));

        PdfSplit.extractPageRangesToFiles(source, ranges, outputs, StorageOptions.defaults());

        try (PdfDocument part0 = PdfDocument.open(outputs.get(0));
             PdfDocument part1 = PdfDocument.open(outputs.get(1))) {
            assertEquals(2, part0.pageCount());
            assertEquals(2, part1.pageCount());
            Bookmark first = part0.bookmarks().getFirst();
            assertEquals("First", first.title());
            assertEquals(0, first.pageIndex(), "bookmark must stay on the first page of its part");
            Bookmark fourth = part1.bookmarks().getFirst();
            assertEquals("Fourth", fourth.title());
            assertEquals(1, fourth.pageIndex(), "bookmark must be remapped into its part");
        }
    }

    @Test
    void extractingManyRangesInOnePassMatchesOneRangeAtATime(@TempDir Path tmp) throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        assumeTrue(QpdfLib.isExtractRangesFilesSupported(), "needs the multi-range qpdf extract symbol");
        Path source = tmp.resolve("source.pdf");
        try (PDDocument doc = Loader.loadPDF(catalogRichPdf(4, "A"))) {
            doc.getDocumentCatalog().getPageLabels().getPageLabelRange(2).getCOSObject()
                    .setItem(COSName.P, new COSObject(new COSString("A-")));
            doc.save(source.toFile());
        }
        try (PDDocument saved = Loader.loadPDF(source.toFile())) {
            assertInstanceOf(COSObject.class, saved.getDocumentCatalog().getPageLabels()
                    .getPageLabelRange(2).getCOSObject().getItem(COSName.P));
        }
        List<int[]> ranges = List.of(new int[] {0, 0}, new int[] {1, 2}, new int[] {3, 3});
        List<Path> together = List.of(tmp.resolve("t0.pdf"), tmp.resolve("t1.pdf"), tmp.resolve("t2.pdf"));

        int[] firsts = ranges.stream().mapToInt(r -> r[0]).toArray();
        int[] lasts = ranges.stream().mapToInt(r -> r[1]).toArray();
        assertEquals(ranges.size(), QpdfLib.extractRangesToFiles(source, firsts, lasts, together, false));

        for (int i = 0; i < ranges.size(); i++) {
            Path single = tmp.resolve("s" + i + ".pdf");
            PdfSplit.extractPageRangeToFile(source, ranges.get(i)[0], ranges.get(i)[1], single, FILE_ONLY);
            try (PDDocument expected = Loader.loadPDF(single.toFile());
                 PDDocument actual = Loader.loadPDF(together.get(i).toFile())) {
                PDDocumentCatalog e = expected.getDocumentCatalog();
                PDDocumentCatalog a = actual.getDocumentCatalog();
                assertEquals(expected.getNumberOfPages(), actual.getNumberOfPages());
                assertEquals(fieldValues(e.getAcroForm()), fieldValues(a.getAcroForm()));
                assertArrayEquals(e.getPageLabels().getLabelsByPageIndices(),
                        a.getPageLabels().getLabelsByPageIndices());
                assertEquals(e.getLanguage(), a.getLanguage());
                assertEquals(e.getViewerPreferences().displayDocTitle(),
                        a.getViewerPreferences().displayDocTitle());
                assertEquals(e.getNames().getDests().getNames().keySet(),
                        a.getNames().getDests().getNames().keySet());
                assertEquals(new PDFTextStripper().getText(expected), new PDFTextStripper().getText(actual));
                PDFRenderer expectedPages = new PDFRenderer(expected);
                PDFRenderer actualPages = new PDFRenderer(actual);
                for (int page = 0; page < expected.getNumberOfPages(); page++) {
                    assertArrayEquals(pixels(expectedPages.renderImage(page, 0.5f)),
                            pixels(actualPages.renderImage(page, 0.5f)));
                }
            }
        }
        try (PDDocument last = Loader.loadPDF(together.get(2).toFile())) {
            PDPageDestination target = last.getDocumentCatalog().getNames().getDests().getValue("A-last");
            assertEquals(0, target.retrievePageNumber());
            assertTrue(new PDFTextStripper().getText(last).contains("A page 4"));
            assertArrayEquals(new String[] {"A-2"},
                    last.getDocumentCatalog().getPageLabels().getLabelsByPageIndices());
        }
    }

    @Test
    void manyRangesRejectSharedOrSourceOutputs(@TempDir Path tmp) throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        Path source = tmp.resolve("source.pdf");
        byte[] original = catalogRichPdf(2, "A");
        Files.write(source, original);
        List<int[]> ranges = List.of(new int[] {0, 0}, new int[] {1, 1});
        Path out = tmp.resolve("out.pdf");

        assertThrows(IllegalArgumentException.class,
                () -> PdfSplit.extractPageRangesToFiles(source, ranges, List.of(out, out), FILE_ONLY));
        assertThrows(IllegalArgumentException.class, () -> PdfSplit.extractPageRangesToFiles(
                source, ranges, List.of(source, out), StorageOptions.builder().memory().build()));
        assertFalse(Files.exists(out));
        assertArrayEquals(original, Files.readAllBytes(source));
    }

    @Test
    void manyRangesRejectOutputsThatMeetThroughSymlinks(@TempDir Path tmp) throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        Path source = tmp.resolve("source.pdf");
        Files.write(source, catalogRichPdf(2, "A"));
        Path real = Files.createDirectory(tmp.resolve("real"));
        Path alias = Files.createSymbolicLink(tmp.resolve("alias"), real);
        Path dangling = Files.createSymbolicLink(tmp.resolve("dangling.pdf"), real.resolve("out.pdf"));
        List<int[]> ranges = List.of(new int[] {0, 0}, new int[] {1, 1});

        for (StorageOptions options : List.of(FILE_ONLY, StorageOptions.builder().memory().build())) {
            assertThrows(IllegalArgumentException.class, () -> PdfSplit.extractPageRangesToFiles(
                    source, ranges, List.of(alias.resolve("out.pdf"), real.resolve("out.pdf")), options));
            assertThrows(IllegalArgumentException.class, () -> PdfSplit.extractPageRangesToFiles(
                    source, ranges, List.of(dangling, real.resolve("out.pdf")), options));
        }
        assertFalse(Files.exists(real.resolve("out.pdf")));
    }

    @Test
    void manyRangesRejectAnOutputSymlinkLoop(@TempDir Path tmp) throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        Path source = tmp.resolve("source.pdf");
        Files.write(source, catalogRichPdf(2, "A"));
        Path a = tmp.resolve("a.pdf");
        Path b = tmp.resolve("b.pdf");
        Files.createSymbolicLink(a, b);
        Files.createSymbolicLink(b, a);

        assertThrows(IllegalArgumentException.class, () -> PdfSplit.extractPageRangesToFiles(source,
                List.of(new int[] {0, 0}, new int[] {1, 1}), List.of(a, tmp.resolve("c.pdf")), FILE_ONLY));
        assertFalse(Files.exists(tmp.resolve("c.pdf")));
    }

    private static int[] pixels(BufferedImage image) {
        return image.getRGB(0, 0, image.getWidth(), image.getHeight(), null, 0, image.getWidth());
    }

    @Test
    void manyRangesRejectARangePastTheLastPage(@TempDir Path tmp) throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        Path source = tmp.resolve("source.pdf");
        Files.write(source, catalogRichPdf(2, "A"));
        Path out = tmp.resolve("out.pdf");

        assertThrows(IllegalArgumentException.class, () -> PdfSplit.extractPageRangesToFiles(
                source, List.of(new int[] {1, 2}), List.of(out), FILE_ONLY));
        assertFalse(Files.exists(out));
    }

    private static Map<String, String> fieldValues(PDAcroForm form) {
        return form == null ? Map.of() : form.getFields().stream()
                .collect(Collectors.toMap(PDField::getFullyQualifiedName, PDField::getValueAsString));
    }

    /**
     * Pages labelled i, ii, 1, 2..., a text field named "Name" on the second
     * page, a named destination "{tag}-last", a document language and viewer
     * preferences.
     */
    private static byte[] catalogRichPdf(int pages, String tag) throws Exception {
        try (PDDocument doc = new PDDocument()) {
            PDType1Font body = new PDType1Font(Standard14Fonts.FontName.HELVETICA);
            for (int i = 0; i < pages; i++) {
                PDPage page = new PDPage(PDRectangle.A4);
                doc.addPage(page);
                try (PDPageContentStream content = new PDPageContentStream(doc, page)) {
                    content.beginText();
                    content.setFont(body, 24);
                    content.newLineAtOffset(72, 720);
                    content.showText(tag + " page " + (i + 1));
                    content.endText();
                    content.addRect(72, 300 + 40 * i, 100, 30);
                    content.fill();
                }
            }
            PDDocumentCatalog catalog = doc.getDocumentCatalog();
            catalog.setLanguage("en-GB");
            catalog.setViewerPreferences(new PDViewerPreferences(new COSDictionary()));
            catalog.getViewerPreferences().setDisplayDocTitle(true);

            PDPageLabels labels = new PDPageLabels(doc);
            PDPageLabelRange roman = new PDPageLabelRange();
            roman.setStyle(PDPageLabelRange.STYLE_ROMAN_LOWER);
            labels.setLabelItem(0, roman);
            PDPageLabelRange decimal = new PDPageLabelRange();
            decimal.setStyle(PDPageLabelRange.STYLE_DECIMAL);
            labels.setLabelItem(2, decimal);
            catalog.setPageLabels(labels);

            PDPageFitDestination last = new PDPageFitDestination();
            last.setPage(doc.getPage(pages - 1));
            PDDestinationNameTreeNode dests = new PDDestinationNameTreeNode();
            dests.setNames(Map.<String, PDPageDestination>of(tag + "-last", last));
            PDDocumentNameDictionary names = new PDDocumentNameDictionary(catalog);
            names.setDests(dests);
            catalog.setNames(names);

            PDAcroForm form = new PDAcroForm(doc);
            catalog.setAcroForm(form);
            form.setDefaultResources(new PDResources());
            form.getDefaultResources().put(COSName.getPDFName("Helv"),
                    new PDType1Font(Standard14Fonts.FontName.HELVETICA));
            form.setDefaultAppearance("/Helv 10 Tf 0 g");
            PDTextField field = new PDTextField(form);
            field.setPartialName("Name");
            form.getFields().add(field);
            PDAnnotationWidget widget = field.getWidgets().getFirst();
            widget.setRectangle(new PDRectangle(72, 600, 200, 20));
            widget.setPage(doc.getPage(1));
            doc.getPage(1).getAnnotations().add(widget);
            field.setValue(tag + " value");

            ByteArrayOutputStream out = new ByteArrayOutputStream();
            doc.save(out);
            return out.toByteArray();
        }
    }

    @Test
    void mergeKeepsBookmarksOnFileBackedDocs(@TempDir Path tmp) throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        assumeTrue(QpdfLib.isMergeFilesSupported(), "needs file-backed qpdf merge symbol");
        Path a = tmp.resolve("a.pdf");
        Path b = tmp.resolve("b.pdf");
        Files.write(a, SyntheticPdfFactory.createDiverse(2));
        Files.write(b, SyntheticPdfFactory.createDiverse(2));

        int fileBookmarks;
        try (PdfDocument doc1 = PdfDocument.open(a);
             PdfDocument doc2 = PdfDocument.open(b);
             PdfDocument merged = PdfMerge.merge(List.of(doc1, doc2))) {
            fileBookmarks = merged.bookmarks().size();
        }

        byte[] bytesPath;
        try (PdfDocument merged = PdfMerge.mergeFiles(List.of(a, b))) {
            bytesPath = merged.saveBytes();
        }
        int bytesBookmarks;
        try (PdfDocument check = PdfDocument.open(bytesPath)) {
            bytesBookmarks = check.bookmarks().size();
        }
        assertEquals(bytesBookmarks, fileBookmarks, "bookmark count must agree between merge paths");
    }

    @Test
    void extractPageRangeRefusesIncompleteAndUncommittedRedactionsInAutoAndMemory() throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        byte[] src = SyntheticPdfFactory.createDiverse(2);

        try (PdfDocument uncommitted = PdfDocument.open(src)) {
            try (PdfPage page = uncommitted.page(0)) {
                page.markRedactRegion(Rect.of(50, 700, 120, 24), 0xFF000000);
            }
            assertThrows(UncommittedMarksException.class,
                    () -> PdfSplit.extractPageRange(uncommitted, 0, 0, StorageOptions.defaults()),
                    "AUTO extract must propagate uncommitted-marks save refusal");
            assertThrows(UncommittedMarksException.class,
                    () -> PdfSplit.extractPageRange(uncommitted, 0, 0, MEMORY_ONLY),
                    "MEMORY extract must propagate uncommitted-marks save refusal");
        }

        try (PdfDocument incomplete = PdfDocument.open(src)) {
            try (PdfPage page = incomplete.page(0)) {
                page.markRedactionIncomplete();
            }
            assertThrows(RedactIncompleteException.class,
                    () -> PdfSplit.extractPageRange(incomplete, 0, 0, StorageOptions.defaults()),
                    "AUTO extract must propagate incomplete-redaction save refusal");
            assertThrows(RedactIncompleteException.class,
                    () -> PdfSplit.extractPageRange(incomplete, 0, 0, MEMORY_ONLY),
                    "MEMORY extract must propagate incomplete-redaction save refusal");
        }
    }

    @Test
    void extractPageRangeRefusesUnverifiableRedactionInAutoAndMemory() throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        Path redactPdf = Path.of("src/test/resources/pdfs/redact/redact-test-sanitize-remnants.pdf");
        byte[] input;
        try (PDDocument doc = Loader.loadPDF(redactPdf.toFile());
             ByteArrayOutputStream baos = new ByteArrayOutputStream()) {
            COSStream undecodable = new COSStream();
            undecodable.setItem(COSName.FILTER, COSName.FLATE_DECODE);
            try (var out = undecodable.createRawOutputStream()) {
                out.write("this is not zlib data".getBytes(StandardCharsets.US_ASCII));
            }
            doc.getDocumentCatalog().setMetadata(new PDMetadata(undecodable));
            doc.save(baos);
            input = baos.toByteArray();
        }

        try (PdfDocument doc = PdfDocument.open(input)) {
            doc.setSanitizeOnSave(true);
            try (PdfPage page = doc.page(0)) {
                int n = page.redactWordsEx(new String[]{"SECRET"}, 0xFF000000, 0f,
                        false, false, true, false);
                assertTrue(n >= 1, "SECRET must match on the page");
            }
            JPDFiumException autoEx = assertThrows(JPDFiumException.class,
                    () -> PdfSplit.extractPageRange(doc, 0, 0, StorageOptions.defaults()),
                    "AUTO extract must propagate REDACT_UNVERIFIABLE refusal");
            assertEquals(JpdfiumLib.ERR_REDACT_UNVERIFIABLE, autoEx.nativeCode(),
                    "AUTO extract refusal must keep native code -8");
            JPDFiumException memEx = assertThrows(JPDFiumException.class,
                    () -> PdfSplit.extractPageRange(doc, 0, 0, MEMORY_ONLY),
                    "MEMORY extract must propagate REDACT_UNVERIFIABLE refusal");
            assertEquals(JpdfiumLib.ERR_REDACT_UNVERIFIABLE, memEx.nativeCode(),
                    "MEMORY extract refusal must keep native code -8");
        }
    }
}
