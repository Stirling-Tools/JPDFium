package stirling.software.jpdfium.fuzz;

import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.exception.JPDFiumException;

import java.awt.image.BufferedImage;

/**
 * Jazzer target for the text, annotation, link, structure, and attachment
 * inspection paths.
 *
 * <p>Malformed PDFs are expected to fail; only unexpected runtime failures
 * escape the target and become findings.
 */
public final class PdfTextFuzzTarget {

    private PdfTextFuzzTarget() {}

    public static void fuzzerTestOneInput(byte[] data) {
        FuzzResources.initializeBaseline();
        if (data.length < 8) {
            return;
        }

        try (PdfDocument document = PdfDocument.open(data)) {
            document.metadata();
            document.bookmarks();
            document.attachments();

            int pages = Math.min(document.pageCount(), 2);
            for (int i = 0; i < pages; i++) {
                try (PdfPage page = document.page(i)) {
                    page.extractText();
                    page.extractTextJson();
                    page.extractCharPositionsJson();
                    page.findTextJson("a");
                    page.annotations();
                    page.links();
                    page.structureTree();
                    page.thumbnailImage().ifPresent(BufferedImage::flush);
                }
            }
        } catch (JPDFiumException | IllegalArgumentException expected) {
            // Malformed input and invalid documents take this path.
        } finally {
            FuzzResources.assertNoLeak();
        }
    }
}
