package stirling.software.jpdfium.doc;

import org.apache.pdfbox.Loader;
import org.apache.pdfbox.cos.COSArray;
import org.apache.pdfbox.cos.COSDictionary;
import org.apache.pdfbox.cos.COSInteger;
import org.apache.pdfbox.cos.COSName;
import org.apache.pdfbox.cos.COSStream;
import org.apache.pdfbox.pdfwriter.compress.CompressParameters;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.PDResources;
import org.junit.jupiter.api.BeforeAll;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;
import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.panama.QpdfLib;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.time.Duration;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertTimeoutPreemptively;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

/** Self-referencing resource trees and tiling-pattern steps in the qpdf passes. */
@EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
class QpdfResourceCycleTest {

    private static final Duration LIMIT = Duration.ofSeconds(20);

    @BeforeAll
    static void requireFullNative() {
        assumeTrue(NativeRuntime.isFull(), "requires a full native build");
    }

    @Test
    void subsetFontsTerminatesOnSelfReferencingFormResourceXObject() throws Exception {
        assumeTrue(QpdfLib.isSubsetFontsSupported(), "font subsetting unavailable");
        byte[] pdf = selfReferencingDrXObjectPdf();
        QpdfLib.FontSubsetResult result =
                assertTimeoutPreemptively(LIMIT, () -> QpdfLib.subsetFonts(pdf));
        assertEquals(0, result.fontsSubset());
    }

    @Test
    void optimizeTerminatesOnSelfReferencingPatternResources() throws Exception {
        byte[] pdf = selfReferencingPatternPdf();
        byte[] out = assertTimeoutPreemptively(LIMIT, () -> optimize(pdf));
        assertNotNull(out);
    }

    @Test
    void optimizeClampsTilingPatternStreamStepsAndKeepsSign() throws Exception {
        byte[] out = optimize(tilingStepPdf());
        assertNotNull(out);
        try (PDDocument doc = Loader.loadPDF(out)) {
            COSDictionary patterns = doc.getPage(0).getResources().getCOSObject()
                    .getCOSDictionary(COSName.PATTERN);
            COSStream wide = (COSStream) patterns.getDictionaryObject(COSName.getPDFName("P1"));
            assertEquals(-50f, wide.getFloat(COSName.getPDFName("XStep")), 0f,
                    "a valid negative step must be kept");
            assertEquals(32767f, wide.getFloat(COSName.getPDFName("YStep")), 0f);
            COSStream zero = (COSStream) patterns.getDictionaryObject(COSName.getPDFName("P2"));
            assertEquals(1f, zero.getFloat(COSName.getPDFName("XStep")), 0f);
            assertEquals(-32767f, zero.getFloat(COSName.getPDFName("YStep")), 0f,
                    "an oversized negative step keeps its sign");
        }
    }

    private static byte[] optimize(byte[] pdf) {
        return PdfOptimizer.optimize(pdf, 0, PdfOptimizer.DEFAULT,
                PdfOptimizer.OBJECT_STREAMS_DISABLE, PdfOptimizer.STREAM_DATA_PRESERVE,
                PdfOptimizer.DEFAULT);
    }

    private static byte[] selfReferencingDrXObjectPdf() throws IOException {
        try (PDDocument doc = new PDDocument()) {
            doc.addPage(new PDPage());
            COSStream form = formStream(doc);
            COSDictionary xobjects = new COSDictionary();
            xobjects.setItem(COSName.getPDFName("X"), form);
            COSDictionary formResources = new COSDictionary();
            formResources.setItem(COSName.XOBJECT, xobjects);
            // Direct dictionaries: only the form stream itself closes the cycle.
            xobjects.setDirect(true);
            formResources.setDirect(true);
            form.setItem(COSName.RESOURCES, formResources);

            COSDictionary drXObjects = new COSDictionary();
            drXObjects.setItem(COSName.getPDFName("X"), form);
            COSDictionary dr = new COSDictionary();
            dr.setItem(COSName.XOBJECT, drXObjects);
            COSDictionary acroForm = new COSDictionary();
            acroForm.setItem(COSName.FIELDS, new COSArray());
            acroForm.setItem(COSName.DR, dr);
            doc.getDocumentCatalog().getCOSObject().setItem(COSName.ACRO_FORM, acroForm);
            return save(doc);
        }
    }

    private static byte[] selfReferencingPatternPdf() throws IOException {
        try (PDDocument doc = new PDDocument()) {
            PDPage page = new PDPage();
            doc.addPage(page);
            COSStream pattern = tilingPattern(doc, 10, 10);
            COSDictionary inner = new COSDictionary();
            inner.setItem(COSName.getPDFName("A"), pattern);
            inner.setItem(COSName.getPDFName("B"), pattern);
            COSDictionary patternResources = new COSDictionary();
            patternResources.setItem(COSName.PATTERN, inner);
            inner.setDirect(true);
            patternResources.setDirect(true);
            pattern.setItem(COSName.RESOURCES, patternResources);

            COSDictionary patterns = new COSDictionary();
            patterns.setItem(COSName.getPDFName("P"), pattern);
            COSDictionary resources = new COSDictionary();
            resources.setItem(COSName.PATTERN, patterns);
            page.setResources(new PDResources(resources));
            return save(doc);
        }
    }

    private static byte[] tilingStepPdf() throws IOException {
        try (PDDocument doc = new PDDocument()) {
            PDPage page = new PDPage();
            doc.addPage(page);
            COSDictionary patterns = new COSDictionary();
            patterns.setItem(COSName.getPDFName("P1"), tilingPattern(doc, -50, 100000));
            patterns.setItem(COSName.getPDFName("P2"), tilingPattern(doc, 0, -70000));
            COSDictionary resources = new COSDictionary();
            resources.setItem(COSName.PATTERN, patterns);
            page.setResources(new PDResources(resources));
            return save(doc);
        }
    }

    private static COSStream tilingPattern(PDDocument doc, int xStep, int yStep)
            throws IOException {
        COSStream pattern = doc.getDocument().createCOSStream();
        pattern.setItem(COSName.TYPE, COSName.PATTERN);
        pattern.setInt(COSName.getPDFName("PatternType"), 1);
        pattern.setInt(COSName.getPDFName("PaintType"), 1);
        pattern.setInt(COSName.getPDFName("TilingType"), 1);
        pattern.setItem(COSName.BBOX, box());
        pattern.setInt(COSName.getPDFName("XStep"), xStep);
        pattern.setInt(COSName.getPDFName("YStep"), yStep);
        pattern.setItem(COSName.RESOURCES, new COSDictionary());
        write(pattern, "0 0 5 5 re f");
        return pattern;
    }

    private static COSStream formStream(PDDocument doc) throws IOException {
        COSStream form = doc.getDocument().createCOSStream();
        form.setItem(COSName.TYPE, COSName.XOBJECT);
        form.setItem(COSName.SUBTYPE, COSName.FORM);
        form.setItem(COSName.BBOX, box());
        write(form, "");
        return form;
    }

    private static COSArray box() {
        COSArray box = new COSArray();
        for (int v : new int[] {0, 0, 10, 10}) box.add(COSInteger.get(v));
        return box;
    }

    private static void write(COSStream stream, String content) throws IOException {
        try (OutputStream out = stream.createOutputStream()) {
            out.write(content.getBytes(StandardCharsets.US_ASCII));
        }
    }

    private static byte[] save(PDDocument doc) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        doc.save(out, CompressParameters.NO_COMPRESSION);
        return out.toByteArray();
    }
}
