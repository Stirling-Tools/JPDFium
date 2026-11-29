package stirling.software.jpdfium.crop;

import org.apache.pdfbox.Loader;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.text.PDFTextStripper;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;
import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.model.Rect;
import stirling.software.jpdfium.transform.PdfPageGeometry;

import java.awt.image.BufferedImage;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertTrue;

/**
 * Form-nested fission regression guard: the removed text must not survive in
 * the saved form stream, and the survivors must keep their paint order.
 *
 * <p>A form stream only regenerates when a child is removed from it, so the
 * single surviving run is detached from the form, promoted to the page and
 * edited in place. An existing object serializes at its page list position,
 * so the survivors stay under content drawn after the form.
 */
@EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
class CropFormZOrderTest {

    private static final Rect LEFT_HALF = new Rect(0, 0, 306, 792);
    /** PDF-space region covered by the opaque rect, clipped to the crop (x 270-306). */
    private static final int RX = 270;
    private int RY = 690;
    private int RW = 36;
    private int RH = 30;

    /**
     * A single surviving run is promoted from its form and reinserted right
     * after the form's page position, so it stays under content drawn after
     * the form (here: the opaque rect). Fails if fission reinserts survivors
     * above later content.
     */
    @Test
    void straddlingFormTextStaysUnderContentDrawnAfterTheForm() throws Exception {
        byte[] output;
        try (PdfDocument doc = PdfDocument.open(CropTestPdfGenerator.formStraddleUnderRectPdf())) {
            PdfPageGeometry.cropAndRemoveContent(doc, 0, LEFT_HALF);
            output = doc.saveBytes();
        }

        // The straddling word is preserved whole: glyphs outside the crop stay
        // in the text layer (the page box clips them), and they must not be
        // split or dropped.
        try (PDDocument doc = Loader.loadPDF(output)) {
            String text = new PDFTextStripper().getText(doc);
            assertTrue(text.contains("EDGE_WORD"),
                    "straddling word must be preserved whole: " + text);
        }

        // Visual truth: no dark (text) pixels may appear inside the rect that
        // was drawn AFTER the form - the fissioned glyphs must stay under it.
        try (PdfDocument doc = PdfDocument.open(output); PdfPage page = doc.page(0)) {
            BufferedImage img = page.renderAt(72).toBufferedImage();
            int dark = 0;
            for (int px = RX; px < RX + RW; px++) {
                for (int py = RY; py < RY + RH; py++) {
                    int iy = img.getHeight() - 1 - py;  // PDF y-up -> image y-down
                    if (px < 0 || px >= img.getWidth() || iy < 0 || iy >= img.getHeight()) {
                        continue;
                    }
                    int rgb = img.getRGB(px, iy);
                    double lum = 0.299 * ((rgb >> 16) & 0xFF) + 0.587 * ((rgb >> 8) & 0xFF)
                            + 0.114 * (rgb & 0xFF);
                    if (lum < 128) dark++;
                }
            }
            assertEquals(0, dark, "straddling text painted on top of content drawn after the form: "
                + dark + " dark pixels in the rect region");
        }
    }
}
