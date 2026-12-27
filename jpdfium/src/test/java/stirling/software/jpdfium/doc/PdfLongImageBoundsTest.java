package stirling.software.jpdfium.doc;

import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import org.junit.jupiter.api.Test;

import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.SyntheticPdfFactory;
import stirling.software.jpdfium.exception.JPDFiumException;

class PdfLongImageBoundsTest {

    @Test
    void combinedHeightOverflowIsRejectedBeforeAllocation() throws Exception {
        byte[] pdf = SyntheticPdfFactory.createDiverse(2);
        try (PdfDocument doc = PdfDocument.open(pdf)) {
            JPDFiumException thrown = assertThrows(JPDFiumException.class,
                    () -> PdfLongImage.render(doc, Integer.MAX_VALUE, true));

            assertTrue(thrown.getMessage().contains("Combined image too large"),
                    "overflow must be rejected by the combined-size guard: "
                            + thrown.getMessage());
        }
    }
}
