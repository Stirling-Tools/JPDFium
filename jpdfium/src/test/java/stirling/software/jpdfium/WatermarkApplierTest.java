package stirling.software.jpdfium;

import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;

import java.awt.image.BufferedImage;
import java.util.Set;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertTrue;

class WatermarkApplierTest {

    @Test
    void emptyPageSelectionDoesNotPrepareImage() throws Exception {
        CountingImage image = new CountingImage(8, 8);
        Watermark watermark = Watermark.image(image).opacity(0.5f).build();
        try (PdfDocument doc = PdfDocument.open(SyntheticPdfFactory.singlePageWithText("Test"))) {
            WatermarkApplier.apply(doc, watermark, Set.of());
        }
        assertEquals(0, image.widthReads, "image must not be prepared when no pages are selected");
    }

    @Test
    void outOfRangePageSelectionDoesNotPrepareImage() throws Exception {
        CountingImage image = new CountingImage(8, 8);
        Watermark watermark = Watermark.image(image).opacity(0.5f).build();
        try (PdfDocument doc = PdfDocument.open(SyntheticPdfFactory.singlePageWithText("Test"))) {
            WatermarkApplier.apply(doc, watermark, Set.of(-1, 5, 99));
        }
        assertEquals(0, image.widthReads, "image must not be prepared for out-of-range pages");
    }

    @Test
    @EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
    void eligiblePagePreparesImageLazily() throws Exception {
        CountingImage image = new CountingImage(8, 8);
        Watermark watermark = Watermark.image(image).opacity(0.5f).build();
        try (PdfDocument doc = PdfDocument.open(SyntheticPdfFactory.singlePageWithText("Test"))) {
            WatermarkApplier.apply(doc, watermark, Set.of(0));
        }
        assertTrue(image.widthReads > 0, "image must be prepared when an eligible page is selected");
    }

    private static final class CountingImage extends BufferedImage {
        int widthReads;

        CountingImage(int width, int height) {
            super(width, height, TYPE_INT_ARGB);
        }

        @Override
        public int getWidth() {
            widthReads++;
            return super.getWidth();
        }

        @Override
        public int getHeight() {
            widthReads++;
            return super.getHeight();
        }
    }
}
