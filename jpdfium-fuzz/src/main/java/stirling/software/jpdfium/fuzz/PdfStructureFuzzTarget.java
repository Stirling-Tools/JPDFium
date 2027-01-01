package stirling.software.jpdfium.fuzz;

import java.util.List;
import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfMerge;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.PdfSplit;
import stirling.software.jpdfium.doc.PdfResourceDedup;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.model.PageSize;
import stirling.software.jpdfium.model.Rect;
import stirling.software.jpdfium.panama.QpdfLib;
import stirling.software.jpdfium.transform.PdfPageGeometry;

/**
 * Jazzer target for the structural document operations: split, merge, crop and
 * round-trip reopen. The native harness covers the same qpdf entry points; this
 * target additionally exercises the Java ownership and lifecycle wrappers.
 *
 * <p>Expected parser and validation failures are ignored; unexpected runtime
 * failures and native resource leaks become findings.
 */
public final class PdfStructureFuzzTarget {

    private PdfStructureFuzzTarget() {}

    public static void fuzzerTestOneInput(byte[] data) {
        FuzzResources.initializeBaseline();
        if (data.length < 16) {
            return;
        }

        try (PdfDocument document = PdfDocument.open(data)) {
            int pages = document.pageCount();
            boolean cropped = false;
            if (pages > 0) {
                try (PdfPage page = document.page(0)) {
                    PageSize size = page.size();
                    float width = size.width();
                    float height = size.height();
                    if (Float.isFinite(width) && Float.isFinite(height) && width > 0 && height > 0) {
                        float insetX = width * 0.15f;
                        float insetY = height * 0.15f;
                        PdfPageGeometry.cropAndRemoveContent(
                                document,
                                0,
                                new Rect(insetX, insetY, width - 2 * insetX, height - 2 * insetY));
                        cropped = true;
                    }
                }
            }

            // A crafted document can claim a huge page count. Bound the number
            // of split documents and dedup pages inspected from one input.
            List<PdfDocument> parts = List.of();
            if (pages > 0 && pages <= 64) {
                PdfResourceDedup.analyze(document);
                int every = 1 + Math.floorMod(data[0], 3);
                parts = PdfSplit.split(document, PdfSplit.SplitStrategy.everyNPages(every));
            }
            try {
                if (pages > 0 && pages <= 64) {
                    int splitPages = 0;
                    for (PdfDocument part : parts) splitPages += part.pageCount();
                    if (splitPages != pages) {
                        throw new IllegalStateException(
                                "split produced " + splitPages + " pages from " + pages);
                    }
                }
                if (parts.size() >= 2) {
                    int mergedPages = parts.get(0).pageCount() + parts.get(1).pageCount();
                    try (PdfDocument merged = PdfMerge.merge(List.of(parts.get(0), parts.get(1)))) {
                        byte[] mergedBytes = merged.saveBytes();
                        try (PdfDocument reopened = PdfEditFuzzTarget.reopen(mergedBytes, "merged bytes")) {
                            requirePages(reopened, "merged", mergedPages);
                        }
                    }
                }
            } finally {
                for (PdfDocument part : parts) {
                    part.close();
                }
            }

            byte[] saved = document.saveBytes();
            try (PdfDocument reopened = PdfEditFuzzTarget.reopen(saved, "saved bytes after structure edit")) {
                // Only allow zero-page output after cropping when the input
                // itself failed clean qpdf inspection (damaged tree recovery);
                // well-formed inputs must retain at least one page.
                boolean sourceClean = isCleanSource(data);
                if (pages > 0 && (!cropped || sourceClean) && reopened.pageCount() <= 0) {
                    throw new IllegalStateException("saved output reopened with no pages");
                }
            }
        } catch (JPDFiumException | IllegalArgumentException expected) {
            // Malformed input and invalid documents take this path.
        } finally {
            FuzzResources.assertNoLeak();
        }
    }

    private static boolean isCleanSource(byte[] data) {
        if (!QpdfLib.isSupported()) {
            return true;
        }
        try {
            String json = QpdfLib.inspect(data);
            return json != null
                    && json.contains("\"status\":\"ok\"")
                    && json.contains("\"page_tree_valid\":true")
                    && json.contains("\"warning_count\":0");
        } catch (RuntimeException ignored) {
            return false;
        }
    }

    private static void requirePages(PdfDocument document, String operation, int expected) {
        int actual = document.pageCount();
        if (actual != expected) {
            throw new IllegalStateException(
                    operation + " output reopened with " + actual + " pages, expected " + expected);
        }
    }
}
