package stirling.software.jpdfium.doc;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.awt.Color;
import java.awt.image.BufferedImage;
import java.io.ByteArrayOutputStream;
import org.apache.pdfbox.cos.COSArray;
import org.apache.pdfbox.cos.COSDictionary;
import org.apache.pdfbox.cos.COSFloat;
import org.apache.pdfbox.cos.COSInteger;
import org.apache.pdfbox.cos.COSName;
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

    @Test
    void identicalStreamsWithDifferentDecodeArraysAreNotDuplicates() throws Exception {
        byte[] pdf = buildTwoImagePdfWithSecondMutation(Mutation.DECODE);
        try (PdfDocument doc = PdfDocument.open(pdf)) {
            PdfResourceDedup.DedupReport report = PdfResourceDedup.analyze(doc);
            assertEquals(2, report.totalImages());
            assertEquals(2, report.uniqueImages());
            assertEquals(0, report.totalDuplicates());
            assertTrue(report.groups().isEmpty());
        }
    }

    @Test
    void identicalStreamsWithDifferentColorSpacesAreNotDuplicates() throws Exception {
        byte[] pdf = buildTwoImagePdfWithSecondMutation(Mutation.COLOR_SPACE);
        try (PdfDocument doc = PdfDocument.open(pdf)) {
            PdfResourceDedup.DedupReport report = PdfResourceDedup.analyze(doc);
            assertEquals(2, report.totalImages());
            assertEquals(2, report.uniqueImages());
            assertEquals(0, report.totalDuplicates());
            assertTrue(report.groups().isEmpty());
        }
    }

    private enum Mutation {
        DECODE,
        COLOR_SPACE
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

    private static byte[] buildTwoImagePdfWithSecondMutation(Mutation mutation) throws Exception {
        BufferedImage img = solidImage(16, 16, Color.RED);
        try (PDDocument doc = new PDDocument();
                ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            PDPage p1 = new PDPage();
            PDPage p2 = new PDPage();
            doc.addPage(p1);
            doc.addPage(p2);
            PDImageXObject x1 = LosslessFactory.createFromImage(doc, img);
            PDImageXObject x2 = LosslessFactory.createFromImage(doc, img);
            switch (mutation) {
                case DECODE -> x2.getCOSObject().setItem(COSName.getPDFName("Decode"), decodeArray(true));
                case COLOR_SPACE ->
                        x2.getCOSObject()
                                .setItem(COSName.getPDFName("ColorSpace"), gammaCalRgb());
            }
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

    private static COSArray decodeArray(boolean inverted) {
        COSArray decode = new COSArray();
        for (int i = 0; i < 6; i++) {
            boolean zero = (i % 2 == 0) ^ inverted;
            decode.add(COSInteger.get(zero ? 0 : 1));
        }
        return decode;
    }

    private static COSArray gammaCalRgb() {
        COSDictionary calRgb = new COSDictionary();
        COSArray whitePoint = new COSArray();
        whitePoint.add(new COSFloat(0.9505f));
        whitePoint.add(new COSFloat(1f));
        whitePoint.add(new COSFloat(1.089f));
        calRgb.setItem(COSName.getPDFName("WhitePoint"), whitePoint);
        COSArray gamma = new COSArray();
        gamma.add(new COSFloat(2.2f));
        gamma.add(new COSFloat(2.2f));
        gamma.add(new COSFloat(2.2f));
        calRgb.setItem(COSName.getPDFName("Gamma"), gamma);
        COSArray colorSpace = new COSArray();
        colorSpace.add(COSName.getPDFName("CalRGB"));
        colorSpace.add(calRgb);
        return colorSpace;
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
