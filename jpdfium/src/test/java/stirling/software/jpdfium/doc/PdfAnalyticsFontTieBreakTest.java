package stirling.software.jpdfium.doc;

import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.PDPageContentStream;
import org.apache.pdfbox.pdmodel.common.PDRectangle;
import org.apache.pdfbox.pdmodel.font.PDType1Font;
import org.apache.pdfbox.pdmodel.font.Standard14Fonts;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;
import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.doc.PdfAnalytics.DocumentStats;
import stirling.software.jpdfium.doc.PdfAnalytics.FontUsage;

import java.io.ByteArrayOutputStream;
import java.util.Comparator;
import java.util.List;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertTrue;

@EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
class PdfAnalyticsFontTieBreakTest {

    @Test
    void fontsWithEqualCharCountAreSortedByName() throws Exception {
        byte[] pdf;
        try (PDDocument doc = new PDDocument()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            doc.addPage(page);
            try (PDPageContentStream cs = new PDPageContentStream(doc, page)) {
                cs.beginText();
                cs.setFont(new PDType1Font(Standard14Fonts.FontName.HELVETICA_BOLD), 12);
                cs.newLineAtOffset(72, 700);
                cs.showText("AB");
                cs.endText();
                cs.beginText();
                cs.setFont(new PDType1Font(Standard14Fonts.FontName.TIMES_ROMAN), 12);
                cs.newLineAtOffset(72, 650);
                cs.showText("CD");
                cs.endText();
            }
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            doc.save(out);
            pdf = out.toByteArray();
        }

        try (PdfDocument doc = PdfDocument.open(pdf)) {
            DocumentStats stats = PdfAnalytics.analyze(doc);
            List<FontUsage> fonts = stats.fonts();
            assertTrue(fonts.size() >= 2, "fixture must report at least two fonts: " + fonts);
            boolean hasTie = false;
            for (int i = 1; i < fonts.size(); i++) {
                if (fonts.get(i - 1).charCount() == fonts.get(i).charCount()) {
                    hasTie = true;
                }
                int cmp = Integer.compare(fonts.get(i - 1).charCount(), fonts.get(i).charCount());
                if (cmp == 0) {
                    assertTrue(fonts.get(i - 1).fontName().compareTo(fonts.get(i).fontName()) <= 0,
                            "tied fonts must be ordered by name: " + fonts);
                }
            }
            assertTrue(hasTie, "fixture must produce a char-count tie: " + fonts);
            List<FontUsage> expected = fonts.stream()
                    .sorted(Comparator.comparingInt(FontUsage::charCount).reversed()
                            .thenComparing(FontUsage::fontName))
                    .toList();
            assertEquals(expected, fonts);
        }
    }
}
