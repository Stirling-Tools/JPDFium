package stirling.software.jpdfium.doc;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.awt.Color;
import java.awt.image.BufferedImage;
import java.io.ByteArrayOutputStream;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.PDPageContentStream;
import org.apache.pdfbox.pdmodel.graphics.image.LosslessFactory;
import org.apache.pdfbox.pdmodel.graphics.image.PDImageXObject;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;
import stirling.software.jpdfium.PdfDocument;

@EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
class PdfResourceDedupTest {

    @Test
    void sameDimensionsWithDifferentPixelsAreNotDuplicates() throws Exception {
        byte[] pdf = buildTwoImagePdf(false);
        try (PdfDocument doc = PdfDocument.open(pdf)) {
            PdfResourceDedup.DedupReport report = PdfResourceDedup.analyze(doc);
            assertEquals(2, report.totalImages());
            assertEquals(2, report.uniqueImages());
            assertEquals(0, report.totalDuplicates());
            assertTrue(report.groups().isEmpty());
        }
    }

    @Test
    void identicalImagesAcrossPagesAreGroupedAsDuplicates() throws Exception {
        byte[] pdf = buildTwoImagePdf(true);
        try (PdfDocument doc = PdfDocument.open(pdf)) {
            PdfResourceDedup.DedupReport report = PdfResourceDedup.analyze(doc);
            assertEquals(2, report.totalImages());
            assertEquals(1, report.uniqueImages());
            assertEquals(2, report.totalDuplicates());
            assertEquals(1, report.groups().size());
            assertEquals(64, report.groups().getFirst().fingerprint().length());
        }
    }

    private static byte[] buildTwoImagePdf(boolean identical) throws Exception {
        BufferedImage imgA = solidImage(16, 16, Color.RED);
        BufferedImage imgB = identical ? imgA : solidImage(16, 16, Color.BLUE);
        try (PDDocument doc = new PDDocument();
                ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            PDPage p1 = new PDPage();
            PDPage p2 = new PDPage();
            doc.addPage(p1);
            doc.addPage(p2);
            PDImageXObject x1 = LosslessFactory.createFromImage(doc, imgA);
            PDImageXObject x2 = LosslessFactory.createFromImage(doc, imgB);
            try (PDPageContentStream cs = new PDPageContentStream(doc, p1)) {
                cs.drawImage(x1, 10, 10, 16, 16);
            }
            try (PDPageContentStream cs = new PDPageContentStream(doc, p2)) {
                cs.drawImage(x2, 10, 10, 16, 16);
            }
            doc.save(out);
            return out.toByteArray();
        }
    }

    private static BufferedImage solidImage(int w, int h, Color color) {
        BufferedImage img = new BufferedImage(w, h, BufferedImage.TYPE_INT_RGB);
        int rgb = color.getRGB();
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                img.setRGB(x, y, rgb);
            }
        }
        return img;
    }
}
