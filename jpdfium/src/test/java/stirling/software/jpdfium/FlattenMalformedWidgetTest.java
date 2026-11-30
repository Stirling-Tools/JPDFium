package stirling.software.jpdfium;

import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;
import stirling.software.jpdfium.doc.PdfAnnotations;
import stirling.software.jpdfium.exception.JPDFiumException;

import java.io.InputStream;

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
}
