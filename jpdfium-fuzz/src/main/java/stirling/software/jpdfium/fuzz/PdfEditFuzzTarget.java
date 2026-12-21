package stirling.software.jpdfium.fuzz;

import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.exception.JPDFiumException;

/**
 * Jazzer target for the destructive Java editing path: open, redact with
 * content removal, flatten, save, and reopen the saved bytes.
 *
 * <p>This is the path where a malformed document can leave stale native page
 * state or a partially written output. Expected parser and validation failures
 * are ignored; unexpected runtime failures and native resource leaks become
 * findings.
 */
public final class PdfEditFuzzTarget {

    private PdfEditFuzzTarget() {}

    public static void fuzzerTestOneInput(byte[] data) {
        FuzzResources.initializeBaseline();
        if (data.length < 16) {
            return;
        }

        try (PdfDocument document = PdfDocument.open(data)) {
            int pages = Math.min(document.pageCount(), 2);
            for (int i = 0; i < pages; i++) {
                try (PdfPage page = document.page(i)) {
                    page.redactWordsEx(
                            new String[] {"a"}, 0xFF000000, 0f, false, false, true, false);
                    page.flatten();
                    page.annotations();
                }
            }

            byte[] saved = document.saveBytes();
            try (PdfDocument reopened = reopen(saved, "saved bytes after edit")) {
                reopened.metadata();
                if (reopened.pageCount() > 0) {
                    try (PdfPage page = reopened.page(0)) {
                        page.extractText();
                    }
                }
            }
        } catch (JPDFiumException | IllegalArgumentException expected) {
            // Malformed input and invalid documents take this path.
        } finally {
            FuzzResources.assertNoLeak();
        }
    }

    // Only a failed re-open is a bug; later page or text errors stay expected.
    static PdfDocument reopen(byte[] bytes, String what) {
        try {
            return PdfDocument.open(bytes);
        } catch (JPDFiumException | IllegalArgumentException reopenFailed) {
            throw new AssertionError(what + " must re-open", reopenFailed);
        }
    }
}
