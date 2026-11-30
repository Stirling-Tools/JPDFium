package stirling.software.jpdfium.crop;

import org.apache.pdfbox.pdmodel.interactive.action.PDActionURI;
import org.apache.pdfbox.pdmodel.common.PDRectangle;
import org.apache.pdfbox.pdmodel.interactive.annotation.PDAnnotationSquare;
import java.io.ByteArrayOutputStream;
import java.awt.image.BufferedImage;
import java.util.regex.Pattern;

import org.apache.pdfbox.Loader;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.cos.COSArray;
import org.apache.pdfbox.cos.COSBase;
import org.apache.pdfbox.cos.COSDictionary;
import org.apache.pdfbox.cos.COSName;
import org.apache.pdfbox.cos.COSObject;
import org.apache.pdfbox.cos.COSStream;
import org.apache.pdfbox.cos.COSString;
import org.apache.pdfbox.pdmodel.interactive.annotation.PDAnnotation;
import org.apache.pdfbox.pdmodel.interactive.annotation.PDAnnotationLink;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;
import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.model.Rect;
import stirling.software.jpdfium.transform.PdfPageGeometry;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotEquals;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

/**
 * Annotation contract for hard crop: outside annotations are removed,
 * straddling ones are clipped, inside ones are untouched, and the result stays
 * valid under qpdf and Ghostscript.
 */
@EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
class CropAnnotationTest {

    private static final Rect LEFT_HALF = new Rect(0, 0, 306, 792);

    @Test
    void outsideAnnotationsRemovedStraddlerClippedInsideKept() throws Exception {
        byte[] output = crop(CropTestPdfGenerator.annotationsPdf(), LEFT_HALF);
        try (PDDocument doc = Loader.loadPDF(output)) {
            List<PDAnnotation> annots = doc.getPage(0).getAnnotations();

            List<PDAnnotationLink> links = new ArrayList<>();
            for (PDAnnotation a : annots) {
                if (a instanceof PDAnnotationLink link) links.add(link);
            }
            assertEquals(2, links.size(), "outside link must be removed, the other two kept");

            boolean inside = false;
            boolean straddle = false;
            for (PDAnnotationLink link : links) {
                String uri = link.getAction() instanceof
                        PDActionURI u ? u.getURI() : "";
                assertFalse(uri.contains("outside.example"), "outside link target still present");
                assertFalse(uri.contains("SECRET_NOTE"), "note text still present");
                if (uri.contains("inside.example")) {
                    inside = true;
                    assertRect(link, 100, 600, 100, 20, "inside link must be untouched");
                }
                if (uri.contains("straddle.example")) {
                    straddle = true;
                    // 280..340 clipped at the crop edge x=306 -> width 26.
                    assertRect(link, 280, 500, 26, 20, "straddling link must be clipped");
                }
            }
            assertTrue(inside, "fully-inside link must survive");
            assertTrue(straddle, "straddling link must survive");

            for (PDAnnotation a : annots) {
                if (a.getContents() != null) {
                    assertFalse(a.getContents().contains("SECRET_NOTE"),
                            "outside note text must be removed");
                }
            }
        }
    }

    @Test
    void annotationClippingKeepsDocumentStructurallyValid() throws Exception {
        Path out = produce(CropTestPdfGenerator.annotationsPdf(), LEFT_HALF);
        assertQpdfClean(out);
        assertGhostscriptRenders(out);
    }

    @Test
    void straddlingAppearanceAnnotationKeepsRectAndRendersUndistorted() throws Exception {
        byte[] input = CropTestPdfGenerator.squareAnnotWithAppearancePdf();
        var inputRect = squareRect(input);
        byte[] output = crop(input, LEFT_HALF);
        var outputRect = squareRect(output);
        assertNotNull(outputRect, "straddling square must survive");
        assertEquals(inputRect.getLowerLeftX(), outputRect.getLowerLeftX(), 0.01f,
                "appearance-bearing annotation must not be rescaled");
        assertEquals(inputRect.getWidth(), outputRect.getWidth(), 0.01f,
                "appearance-bearing annotation must not be rescaled");
        assertInsideMatchesClipOnlyCrop(input, output, LEFT_HALF);
    }

    @Test
    void outsideWidgetValueIsClearedFromTheForm() throws Exception {
        byte[] output = crop(CropTestPdfGenerator.valuedFormFieldsPdf(), LEFT_HALF);
        try (PDDocument doc = Loader.loadPDF(output)) {
            var form = doc.getDocumentCatalog().getAcroForm();
            assertNotNull(form, "AcroForm must survive the crop");
            var inside = form.getField("inside");
            assertNotNull(inside, "inside field must survive");
            assertEquals("INSIDE_VALUE", inside.getValueAsString(),
                    "inside field value must survive");
            var outside = form.getField("outside");
            if (outside != null) {
                assertEquals("", outside.getValueAsString(),
                        "unplaced outside field value must be cleared");
            }
            assertNoDecodedValue(output, "OUTSIDE_VALUE");
            int widgets = 0;
            for (PDAnnotation a : doc.getPage(0).getAnnotations()) {
                if (!"Widget".equals(a.getSubtype())) continue;
                widgets++;
                assertTrue(a.getRectangle().getLowerLeftX() < LEFT_HALF.width(),
                        "outside widget must be removed");
            }
            assertEquals(1, widgets, "only the inside widget may remain");
        }
    }

    @Test
    void repeatedFieldIsClearedAfterAllItsWidgetsAreCropped() throws Exception {
        // One field, one valued widget per page: the removal set must span the
        // whole crop operation or the second pass sees the first widget as
        // "still placed" and keeps the value.
        byte[] output;
        try (PdfDocument doc = PdfDocument.open(CropTestPdfGenerator.twoPageRepeatedFieldPdf())) {
            PdfPageGeometry.cropAndRemoveContent(doc, 0, doc.pageCount() - 1, LEFT_HALF);
            output = doc.saveBytes();
        }
        try (PDDocument doc = Loader.loadPDF(output)) {
            var form = doc.getDocumentCatalog().getAcroForm();
            assertNotNull(form, "AcroForm must survive the crop");
            var field = form.getField("shared");
            if (field != null) {
                assertEquals("", field.getValueAsString(),
                        "repeated field must be cleared once all widgets are cropped");
            }
            assertNoDecodedValue(output, "SHARED_VALUE");
            for (var page : doc.getPages()) {
                for (PDAnnotation a : page.getAnnotations()) {
                    assertNotEquals("Widget", a.getSubtype(), "outside widgets must be removed");
                }
            }
        }
    }

    @Test
    void signatureWidgetOutsideCropIsRemovedAndDocumentStaysValid() throws Exception {
        Path out = produce(CropTestPdfGenerator.signatureWidgetPdf(), LEFT_HALF);
        try (PDDocument doc = Loader.loadPDF(out.toFile())) {
            List<PDAnnotation> annots = doc.getPage(0).getAnnotations();
            for (PDAnnotation a : annots) {
                assertNotEquals("Widget", a.getSubtype(), "signature widget outside the crop must be removed");
            }
        }
        assertQpdfClean(out);
        assertGhostscriptRenders(out);
    }

    @Test
    void signatureWidgetInsideCropSurvives() throws Exception {
        // The crop window contains the whole widget rectangle, so it survives.
        Path out = produce(CropTestPdfGenerator.signatureWidgetPdf(), new Rect(350, 550, 250, 200));
        try (PDDocument doc = Loader.loadPDF(out.toFile())) {
            boolean found = false;
            for (PDAnnotation a : doc.getPage(0).getAnnotations()) {
                if ("Widget".equals(a.getSubtype())) found = true;
            }
            assertTrue(found, "fully-inside signature widget must survive");
        }
        assertQpdfClean(out);
    }

    @Test
    void checkboxWidgetOutsideCropDoesNotFailTheCrop() throws Exception {
        byte[] output = crop(CropTestPdfGenerator.checkboxWidgetPdf(), LEFT_HALF);
        try (PDDocument doc = Loader.loadPDF(output)) {
            for (PDAnnotation a : doc.getPage(0).getAnnotations()) {
                assertNotEquals("Widget", a.getSubtype(),
                        "outside checkbox widget must be removed");
            }
            var form = doc.getDocumentCatalog().getAcroForm();
            assertNotNull(form, "AcroForm must survive the crop");
            var field = form.getField("Checkbox1");
            if (field != null) {
                assertTrue(field.getValueAsString().isEmpty()
                                || "Off".equals(field.getValueAsString()),
                        "checkbox value must be cleared when its only widget is cropped");
            }
        }
    }

    @Test
    void pushButtonWidgetOutsideCropDoesNotFailTheCrop() throws Exception {
        byte[] output = crop(CropTestPdfGenerator.pushButtonWidgetPdf(), LEFT_HALF);
        try (PDDocument doc = Loader.loadPDF(output)) {
            for (PDAnnotation a : doc.getPage(0).getAnnotations()) {
                assertNotEquals("Widget", a.getSubtype(),
                        "outside push-button widget must be removed");
            }
        }
    }

    // helpers

    /**
     * Asserts that {@code value} occurs nowhere in the document: neither as a
     * decoded string object nor, for streams PDFBox cannot decode, in the raw
     * stream bytes (an unsupported filter can still hide ASCII text).
     */
    private static void assertNoDecodedValue(byte[] pdf, String value) throws IOException {
        try (PDDocument doc = Loader.loadPDF(pdf)) {
            StringBuilder sb = new StringBuilder();
            Set<COSBase> seen = new HashSet<>();
            for (var key : doc.getDocument().getXrefTable().keySet()) {
                COSBase base;
                try {
                    base = doc.getDocument().getObjectFromPool(key).getObject();
                } catch (Exception _) {
                    continue;
                }
                collectStrings(base, sb, seen);
            }
            assertFalse(sb.toString().contains(value),
                    "removed value still present in the document: " + value);
        }
    }

    private static void collectStrings(COSBase base, StringBuilder sb,
            Set<COSBase> seen) throws IOException {
        if (base == null || !seen.add(base)) return;
        if (base instanceof COSObject obj) {
            collectStrings(obj.getObject(), sb, seen);
        } else if (base instanceof COSString s) {
            sb.append(s.getString());
        } else if (base instanceof COSArray arr) {
            for (int i = 0; i < arr.size(); i++) collectStrings(arr.get(i), sb, seen);
        } else if (base instanceof COSStream stream) {
            for (COSName key : stream.keySet()) {
                collectStrings(stream.getDictionaryObject(key), sb, seen);
            }
            try (var in = stream.createInputStream()) {
                sb.append(new String(in.readAllBytes(), StandardCharsets.ISO_8859_1));
            } catch (IOException undecodable) {
                try (var raw = stream.createRawInputStream()) {
                    sb.append(new String(raw.readAllBytes(), StandardCharsets.ISO_8859_1));
                }
            }
        } else if (base instanceof COSDictionary dict) {
            for (COSName key : dict.keySet()) {
                collectStrings(dict.getDictionaryObject(key), sb, seen);
            }
        }
    }

    private static byte[] crop(byte[] input, Rect rect) {
        try (PdfDocument doc = PdfDocument.open(input)) {
            PdfPageGeometry.cropAndRemoveContent(doc, 0, rect);
            return doc.saveBytes();
        }
    }

    private static Path produce(byte[] input, Rect rect) throws IOException {
        Path dir = Files.createTempDirectory("crop-annot");
        Path out = dir.resolve("out.pdf");
        try (PdfDocument doc = PdfDocument.open(input)) {
            PdfPageGeometry.cropAndRemoveContent(doc, 0, rect);
            doc.save(out);
        }
        return out;
    }

    private static PDRectangle squareRect(byte[] pdf)
            throws IOException {
        try (PDDocument doc = Loader.loadPDF(pdf)) {
            for (PDAnnotation a : doc.getPage(0).getAnnotations()) {
                if (a instanceof PDAnnotationSquare) {
                    return a.getRectangle();
                }
            }
            return null;
        }
    }

    /** Pixels inside the crop must match a clip-only crop (no appearance rescale). */
    private static void assertInsideMatchesClipOnlyCrop(byte[] input, byte[] output, Rect crop)
            throws Exception {
        byte[] reference;
        try (PDDocument doc = Loader.loadPDF(input)) {
            PDPage page = doc.getPage(0);
            var box = new PDRectangle(
                    crop.x(), crop.y(), crop.width(), crop.height());
            page.setMediaBox(box);
            page.setCropBox(box);
            try (var baos = new ByteArrayOutputStream()) {
                doc.save(baos);
                reference = baos.toByteArray();
            }
        }
        var ref = render(reference);
        var act = render(output);
        assertEquals(ref.getWidth(), act.getWidth());
        assertEquals(ref.getHeight(), act.getHeight());
        int border = 6;
        long diff = 0;
        long count = 0;
        for (int y = border; y < ref.getHeight() - border; y++) {
            for (int x = border; x < ref.getWidth() - border; x++) {
                int a = ref.getRGB(x, y);
                int b = act.getRGB(x, y);
                diff += Math.abs(((a >> 16) & 0xFF) - ((b >> 16) & 0xFF))
                        + Math.abs(((a >> 8) & 0xFF) - ((b >> 8) & 0xFF))
                        + Math.abs((a & 0xFF) - (b & 0xFF));
                count++;
            }
        }
        double mean = (double) diff / Math.max(1, count);
        assertTrue(mean < 3.0, "annotation crop changed visible pixels (mean diff " + mean + ")");
    }

    private static BufferedImage render(byte[] pdf) {
        try (PdfDocument doc = PdfDocument.open(pdf);
             PdfPage page = doc.page(0)) {
            return page.renderAt(96).toBufferedImage();
        }
    }

    private static void assertRect(PDAnnotation annot, float x, float y, float w, float h,
                                   String ctx) {
        var r = annot.getRectangle();
        assertNotNull(r);
        assertEquals(x, r.getLowerLeftX(), 0.5f, ctx + " x");
        assertEquals(y, r.getLowerLeftY(), 0.5f, ctx + " y");
        assertEquals(w, r.getWidth(), 0.5f, ctx + " width");
        assertEquals(h, r.getHeight(), 0.5f, ctx + " height");
    }

    private static void assertQpdfClean(Path pdf) throws Exception {
        assumeTrue(isOnPath("qpdf"), "qpdf not installed - skipping structural gate");
        Process p = new ProcessBuilder("qpdf", "--check", pdf.toString())
                .redirectErrorStream(true).start();
        String out = new String(p.getInputStream().readAllBytes(), StandardCharsets.UTF_8);
        assertEquals(0, p.waitFor(), "qpdf --check failed:\n" + out);
        assertTrue(out.contains("No syntax or stream encoding errors found"), out);
        assertFalse(Pattern.compile("(?m)^(WARNING|ERROR):").matcher(out).find(), out);
    }

    private static void assertGhostscriptRenders(Path pdf) throws Exception {
        assumeTrue(isOnPath("gs"), "ghostscript not installed - skipping render gate");
        Process p = new ProcessBuilder("gs", "-q", "-dNOPAUSE", "-dBATCH",
                "-sDEVICE=nullpage", pdf.toString()).redirectErrorStream(true).start();
        String out = new String(p.getInputStream().readAllBytes(), StandardCharsets.UTF_8);
        assertEquals(0, p.waitFor(), "gs -sDEVICE=nullpage failed:\n" + out);
    }

    private static boolean isOnPath(String tool) throws Exception {
        Process p = new ProcessBuilder("which", tool).redirectErrorStream(true).start();
        p.waitFor();
        return p.exitValue() == 0;
    }
}
