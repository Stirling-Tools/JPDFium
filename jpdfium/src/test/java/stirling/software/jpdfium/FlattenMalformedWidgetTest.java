package stirling.software.jpdfium;

import org.apache.pdfbox.cos.COSArray;
import org.apache.pdfbox.cos.COSDictionary;
import org.apache.pdfbox.cos.COSInteger;
import org.apache.pdfbox.cos.COSName;
import org.apache.pdfbox.cos.COSStream;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDPage;
import org.junit.jupiter.api.function.Executable;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;
import stirling.software.jpdfium.doc.PdfAnnotations;
import stirling.software.jpdfium.exception.JPDFiumException;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.List;

import static org.junit.jupiter.api.Assertions.assertDoesNotThrow;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

/**
 * Regression for a Jazzer finding: a damaged widget annotation whose /AP
 * dictionary has empty /D, /N and /R entries crashed inside PDFium's
 * FPDFPage_Flatten. Flattening must fail closed instead of dereferencing the
 * missing appearance stream.
 */
@EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
class FlattenMalformedWidgetTest {

    @Test
    void flattenFailsClosedOnMalformedWidgetAppearance() throws Exception {
        try (InputStream in = getClass().getResourceAsStream(
                "/pdfs/repair/fuzz-flatten-malformed-ap.pdf")) {
            assertNotNull(in, "fuzz regression PDF missing");
            try (PdfDocument doc = PdfDocument.open(in.readAllBytes())) {
                try (PdfPage page = doc.page(0)) {
                    assertTrue(PdfAnnotations.count(page.rawHandle()) > 0,
                            "regression PDF must contain widget annotations");
                    assertThrows(JPDFiumException.class, page::flatten);
                }
            }
        }
    }

    @Test
    void flattenAcceptsEmptyOffAppearance() throws Exception {
        try (PdfDocument doc = PdfDocument.open(uncheckedCheckbox())) {
            assertDoesNotThrow((Executable) doc::flatten);
        }
        try (PdfDocument doc = PdfDocument.open(uncheckedCheckbox());
                PdfPage page = doc.page(0)) {
            assertDoesNotThrow((Executable) page::flatten);
        }
    }

    /** An unchecked checkbox whose /Off appearance stream is empty, as many producers write it. */
    private static byte[] uncheckedCheckbox() throws Exception {
        try (PDDocument pdf = new PDDocument()) {
            PDPage page = new PDPage();
            pdf.addPage(page);
            COSDictionary states = new COSDictionary();
            states.setItem(COSName.getPDFName("Off"), stream(""));
            states.setItem(COSName.getPDFName("Yes"), stream("0 0 m 10 10 l S"));
            COSDictionary ap = new COSDictionary();
            ap.setItem(COSName.N, states);
            COSDictionary widget = new COSDictionary();
            widget.setItem(COSName.TYPE, COSName.ANNOT);
            widget.setItem(COSName.SUBTYPE, COSName.WIDGET);
            widget.setItem(COSName.FT, COSName.BTN);
            widget.setString(COSName.T, "box");
            widget.setItem(COSName.AS, COSName.getPDFName("Off"));
            widget.setItem(COSName.RECT, new COSArray(List.of(
                    COSInteger.get(10), COSInteger.get(10),
                    COSInteger.get(30), COSInteger.get(30))));
            widget.setItem(COSName.AP, ap);
            COSArray annots = new COSArray();
            annots.add(widget);
            page.getCOSObject().setItem(COSName.ANNOTS, annots);
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            pdf.save(out);
            return out.toByteArray();
        }
    }

    private static COSStream stream(String content) throws Exception {
        COSStream stream = new COSStream();
        stream.setItem(COSName.TYPE, COSName.XOBJECT);
        stream.setItem(COSName.SUBTYPE, COSName.FORM);
        stream.setItem(COSName.BBOX, new COSArray(List.of(
                COSInteger.get(0), COSInteger.get(0),
                COSInteger.get(20), COSInteger.get(20))));
        try (OutputStream out = stream.createOutputStream()) {
            out.write(content.getBytes(StandardCharsets.US_ASCII));
        }
        return stream;
    }
}
