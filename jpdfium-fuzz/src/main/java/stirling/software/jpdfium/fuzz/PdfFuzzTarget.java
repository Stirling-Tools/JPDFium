package stirling.software.jpdfium.fuzz;

import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.exception.JPDFiumException;

import java.awt.image.BufferedImage;

/**
 * Jazzer target for the PDF open, page enumeration, metadata, and render path.
 *
 * <p>Malformed PDFs are expected to fail; only unexpected runtime failures
 * escape the target and become findings.
 */
public final class PdfFuzzTarget {

    private PdfFuzzTarget() {}

    public static void fuzzerTestOneInput(byte[] data) {
        FuzzResources.initializeBaseline();
        if (data.length < 8) {
            return;
        }

        try (PdfDocument document = PdfDocument.open(data)) {
            int pages = document.pageCount();
            if (pages > 0 && pages <= 8) {
                try (PdfPage page = document.page(0)) {
                    BufferedImage image = page.renderImage(36);
                    if (image != null) {
                        image.flush();
                    }
                }
            }
            document.metadata();
            // Saved bytes must re-open. A save that cannot be parsed back
            // is a finding even without a crash.
            if (pages > 0) {
                byte[] saved = document.saveBytes();
                try (PdfDocument reopened = PdfDocument.open(saved)) {
                    reopened.pageCount();
                } catch (JPDFiumException | IllegalArgumentException reopenFailed) {
                    // The input document opened fine, so saved bytes that do
                    // not re-open are a finding, not malformed input. Without
                    // this conversion the outer catch would swallow it.
                    throw new AssertionError("saved bytes must re-open", reopenFailed);
                }
            }
        } catch (JPDFiumException | IllegalArgumentException expected) {
            // Malformed input and invalid documents take this path.
        } finally {
            FuzzResources.assertNoLeak();
        }
    }
}
