package stirling.software.jpdfium;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.stream.Collectors;

import org.apache.pdfbox.Loader;
import org.apache.pdfbox.cos.COSArray;
import org.apache.pdfbox.cos.COSBase;
import org.apache.pdfbox.cos.COSName;
import org.apache.pdfbox.cos.COSNull;
import org.apache.pdfbox.pdmodel.PDDestinationNameTreeNode;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDDocumentCatalog;
import org.apache.pdfbox.pdmodel.PDDocumentNameDictionary;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.PDPageContentStream;
import org.apache.pdfbox.pdmodel.PDResources;
import org.apache.pdfbox.pdmodel.common.PDRectangle;
import org.apache.pdfbox.pdmodel.font.PDType1Font;
import org.apache.pdfbox.pdmodel.font.Standard14Fonts;
import org.apache.pdfbox.pdmodel.interactive.annotation.PDAnnotation;
import org.apache.pdfbox.pdmodel.interactive.annotation.PDAnnotationLink;
import org.apache.pdfbox.pdmodel.interactive.annotation.PDAnnotationWidget;
import org.apache.pdfbox.pdmodel.interactive.documentnavigation.destination.PDPageFitDestination;
import org.apache.pdfbox.pdmodel.interactive.form.PDAcroForm;
import org.apache.pdfbox.pdmodel.interactive.form.PDField;
import org.apache.pdfbox.pdmodel.interactive.form.PDTextField;
import org.apache.pdfbox.text.PDFTextStripper;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.panama.QpdfLib;

/** Fast-path split coverage: parallel ranges, forms, cross-page cleanup and rollback. */
class SplitFastPathTest {

    private static byte[] textPdf(int pages) throws IOException {
        try (PDDocument doc = new PDDocument()) {
            PDType1Font font = new PDType1Font(Standard14Fonts.FontName.HELVETICA);
            for (int i = 0; i < pages; i++) {
                PDPage page = new PDPage(PDRectangle.A4);
                doc.addPage(page);
                try (PDPageContentStream content = new PDPageContentStream(doc, page)) {
                    content.beginText();
                    content.setFont(font, 24);
                    content.newLineAtOffset(72, 720);
                    content.showText("Page " + (i + 1));
                    content.endText();
                }
            }
            return save(doc);
        }
    }

    private static byte[] formPdf(int pages) throws IOException {
        try (PDDocument doc = new PDDocument()) {
            PDType1Font font = new PDType1Font(Standard14Fonts.FontName.HELVETICA);
            for (int i = 0; i < pages; i++) {
                PDPage page = new PDPage(PDRectangle.A4);
                doc.addPage(page);
                try (PDPageContentStream content = new PDPageContentStream(doc, page)) {
                    content.beginText();
                    content.setFont(font, 24);
                    content.newLineAtOffset(72, 720);
                    content.showText("Page " + (i + 1));
                    content.endText();
                }
            }
            PDDocumentCatalog catalog = doc.getDocumentCatalog();
            PDAcroForm form = new PDAcroForm(doc);
            catalog.setAcroForm(form);
            form.setDefaultResources(new PDResources());
            form.getDefaultResources()
                    .put(COSName.getPDFName("Helv"),
                            new PDType1Font(Standard14Fonts.FontName.HELVETICA));
            form.setDefaultAppearance("/Helv 10 Tf 0 g");
            PDTextField field = new PDTextField(form);
            field.setPartialName("Name");
            form.getFields().add(field);
            PDAnnotationWidget widget = field.getWidgets().get(0);
            widget.setRectangle(new PDRectangle(72, 600, 200, 20));
            widget.setPage(doc.getPage(1));
            doc.getPage(1).getAnnotations().add(widget);
            field.setValue("value");
            return save(doc);
        }
    }

    private static byte[] catalogRefsPdf() throws IOException {
        try (PDDocument doc = new PDDocument()) {
            PDType1Font font = new PDType1Font(Standard14Fonts.FontName.HELVETICA);
            for (int i = 0; i < 4; i++) {
                PDPage page = new PDPage(PDRectangle.A4);
                doc.addPage(page);
                try (PDPageContentStream content = new PDPageContentStream(doc, page)) {
                    content.beginText();
                    content.setFont(font, 24);
                    content.newLineAtOffset(72, 720);
                    content.showText("Page " + (i + 1));
                    content.endText();
                }
            }
            PDPage last = doc.getPage(3);
            PDAnnotationLink link = new PDAnnotationLink();
            link.setRectangle(new PDRectangle(72, 500, 200, 20));
            PDPageFitDestination linkDestination = new PDPageFitDestination();
            linkDestination.setPage(last);
            link.setDestination(linkDestination);
            doc.getPage(0).getAnnotations().add(link);

            PDDocumentNameDictionary names =
                    new PDDocumentNameDictionary(doc.getDocumentCatalog());
            PDDestinationNameTreeNode destinations = new PDDestinationNameTreeNode();
            PDPageFitDestination named = new PDPageFitDestination();
            named.setPage(last);
            destinations.setNames(Map.of("last", named));
            names.setDests(destinations);
            doc.getDocumentCatalog().setNames(names);
            return save(doc);
        }
    }

    private static byte[] save(PDDocument doc) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        doc.save(out);
        return out.toByteArray();
    }

    private static Map<String, String> fieldValues(PDAcroForm form) {
        return form == null
                ? Map.of()
                : form.getFields().stream()
                        .collect(Collectors.toMap(PDField::getFullyQualifiedName,
                                PDField::getValueAsString));
    }

    private static int countPageObjects(PDDocument doc) {
        return doc.getDocument().getObjectsByType(COSName.PAGE).size();
    }

    @Test
    void parallelSplitWritesEightIndependentRanges(@TempDir Path tmp) throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        assumeTrue(QpdfLib.isExtractRangesFilesSupported(), "needs multi-range qpdf extract symbol");
        Path source = tmp.resolve("source.pdf");
        Files.write(source, textPdf(16));

        int count = 8;
        int[] firstPages = new int[count];
        int[] lastPages = new int[count];
        List<Path> outputs = new ArrayList<>(count);
        for (int i = 0; i < count; i++) {
            firstPages[i] = i * 2;
            lastPages[i] = i * 2 + 1;
            outputs.add(tmp.resolve("part-" + i + ".pdf"));
        }

        assertEquals(count, QpdfLib.extractRangesToFiles(source, firstPages, lastPages, outputs,
                false));
        for (int i = 0; i < count; i++) {
            assertTrue(Files.exists(outputs.get(i)), "range " + i + " must be written");
            try (PDDocument doc = Loader.loadPDF(outputs.get(i).toFile())) {
                assertEquals(2, doc.getNumberOfPages());
                PDFTextStripper stripper = new PDFTextStripper();
                stripper.setStartPage(1);
                stripper.setEndPage(1);
                assertEquals("Page " + (firstPages[i] + 1), stripper.getText(doc).trim(),
                        "first page of range " + i);
                stripper.setStartPage(2);
                stripper.setEndPage(2);
                assertEquals("Page " + (lastPages[i] + 1), stripper.getText(doc).trim(),
                        "last page of range " + i);
                assertNull(doc.getDocumentCatalog().getAcroForm(),
                        "form-free ranges must not acquire an AcroForm");
            }
        }
    }

    @Test
    void formRangesKeepOnlyFieldsOnSelectedPages(@TempDir Path tmp) throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        assumeTrue(QpdfLib.isExtractRangesFilesSupported(), "needs multi-range qpdf extract symbol");
        Path source = tmp.resolve("forms.pdf");
        Files.write(source, formPdf(16));

        int count = 8;
        int[] firstPages = new int[count];
        int[] lastPages = new int[count];
        List<Path> outputs = new ArrayList<>(count);
        for (int i = 0; i < count; i++) {
            firstPages[i] = i * 2;
            lastPages[i] = i * 2 + 1;
            outputs.add(tmp.resolve("form-part-" + i + ".pdf"));
        }

        assertEquals(count, QpdfLib.extractRangesToFiles(source, firstPages, lastPages, outputs,
                false));
        try (PDDocument fieldPart = Loader.loadPDF(outputs.get(0).toFile());
                PDDocument plainPart = Loader.loadPDF(outputs.get(4).toFile())) {
            assertEquals(Map.of("Name", "value"),
                    fieldValues(fieldPart.getDocumentCatalog().getAcroForm()),
                    "range containing the widget must keep its form field");
            assertNull(plainPart.getDocumentCatalog().getAcroForm(),
                    "range with no widget must drop the AcroForm");
        }

        Path noFormSource = tmp.resolve("plain.pdf");
        Files.write(noFormSource, textPdf(4));
        Path noFormPart = tmp.resolve("plain-range.pdf");
        assertEquals(1, QpdfLib.extractRangesToFiles(noFormSource, new int[] {0},
                new int[] {0}, List.of(noFormPart), false));
        try (PDDocument doc = Loader.loadPDF(noFormPart.toFile())) {
            assertNull(doc.getDocumentCatalog().getAcroForm(),
                    "form-free source must never fabricate an AcroForm");
            assertEquals(1, doc.getNumberOfPages());
        }
    }

    @Test
    void crossPageCatalogRefsAndAnnotationsNullUnplacedPages(@TempDir Path tmp) throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        assumeTrue(QpdfLib.isExtractRangesFilesSupported(), "needs multi-range qpdf extract symbol");
        Path source = tmp.resolve("catalog-refs.pdf");
        Files.write(source, catalogRefsPdf());
        Path output = tmp.resolve("first-page.pdf");

        assertEquals(1, QpdfLib.extractRangesToFiles(source, new int[] {0}, new int[] {0},
                List.of(output), false));
        try (PDDocument doc = Loader.loadPDF(output.toFile())) {
            assertEquals(1, doc.getNumberOfPages());
            assertEquals(1, countPageObjects(doc),
                    "unplaced /Page objects reached through /Dests or /Annots must be nulled");
            String text = new PDFTextStripper().getText(doc);
            assertTrue(text.contains("Page 1"));
            assertFalse(text.contains("Page 4"));

            PDDocumentCatalog catalog = doc.getDocumentCatalog();
            assertNotNull(catalog.getNames().getDests().getValue("last"),
                    "catalog /Names is preserved as a document-level key");

            PDAnnotationLink outLink = null;
            for (PDAnnotation annotation : doc.getPage(0).getAnnotations()) {
                if (annotation instanceof PDAnnotationLink candidate) {
                    outLink = candidate;
                    break;
                }
            }
            assertNotNull(outLink, "page annotation survives the split");
            COSBase destination = outLink.getCOSObject().getDictionaryObject(COSName.DEST);
            if (destination instanceof COSArray array && array.size() > 0) {
                COSBase target = array.getObject(0);
                assertTrue(target == null || target instanceof COSNull,
                        "destination pointing at a dropped page must be nulled");
            }
        }
    }

    @Test
    void parallelFailureRollsBackCreatedOutputs(@TempDir Path tmp) throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        assumeTrue(QpdfLib.isExtractRangesFilesExSupported(),
                "needs deterministic worker-controlled multi-range qpdf extract symbol");
        Path source = tmp.resolve("source.pdf");
        Files.write(source, textPdf(4));

        int count = 8;
        int[] firstPages = new int[count];
        int[] lastPages = new int[count];
        List<Path> outputs = new ArrayList<>(count);
        for (int i = 0; i < count; i++) {
            firstPages[i] = i % 4;
            lastPages[i] = i % 4;
            outputs.add(tmp.resolve("failed-" + i + ".pdf"));
        }
        firstPages[7] = 99;
        lastPages[7] = 99;
        Files.writeString(outputs.get(0), "keep");

        int written = QpdfLib.extractRangesToFiles(source, firstPages, lastPages, outputs, false, 2);
        assertEquals(-1, written, "parallel failure must return -1");
        assertEquals("keep", Files.readString(outputs.get(0)),
                "failed parallel split must not overwrite an existing output");
        for (int i = 1; i < count; i++) {
            assertFalse(Files.exists(outputs.get(i)),
                    "failed parallel split must roll back output " + i);
        }
    }

    @Test
    void serialFailureWritesValidPrefixWithoutRollback(@TempDir Path tmp) throws Exception {
        assumeTrue(NativeRuntime.isFull(), "needs real PDFium native library");
        assumeTrue(QpdfLib.isExtractRangesFilesExSupported(),
                "needs deterministic worker-controlled multi-range qpdf extract symbol");
        Path source = tmp.resolve("source.pdf");
        Files.write(source, textPdf(4));

        int count = 8;
        int[] firstPages = new int[count];
        int[] lastPages = new int[count];
        List<Path> outputs = new ArrayList<>(count);
        for (int i = 0; i < count; i++) {
            firstPages[i] = i % 4;
            lastPages[i] = i % 4;
            outputs.add(tmp.resolve("serial-" + i + ".pdf"));
        }
        firstPages[7] = 99;
        lastPages[7] = 99;

        int written = QpdfLib.extractRangesToFiles(source, firstPages, lastPages, outputs, false, 1);
        assertEquals(7, written, "serial execution writes valid prefix before failing");
        for (int i = 0; i < 7; i++) {
            assertTrue(Files.exists(outputs.get(i)), "prefix output " + i + " must exist");
            try (PDDocument part = Loader.loadPDF(outputs.get(i).toFile())) {
                assertEquals(1, part.getNumberOfPages());
            }
        }
        assertFalse(Files.exists(outputs.get(7)), "failing range must not be created");
    }
}
