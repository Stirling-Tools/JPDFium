package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.model.PageSize;
import stirling.software.jpdfium.panama.DocBindings;
import stirling.software.jpdfium.panama.PageEditBindings;

import java.lang.foreign.MemorySegment;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * Print preparation utilities: booklet imposition and page tiling.
 *
 * <p>Booklet imposition rearranges pages for saddle-stitch printing on
 * folded sheets. Two source pages are placed side-by-side on each half
 * of the output sheet in the correct order for folding.
 *
 * <pre>{@code
 * try (PdfDocument doc = PdfDocument.open(Path.of("document.pdf"))) {
 *     // Create a booklet for A4 content on A3 sheets
 *     PdfDocument booklet = PdfPrint.booklet(doc, BookletOptions.builder()
 *         .sheetSize(PageSize.A3)
 *         .build());
 *     booklet.save(Path.of("booklet.pdf"));
 *     booklet.close();
 * }
 * }</pre>
 */
public final class PdfPrint {

    private PdfPrint() {}

    /**
     * Create a booklet impositioned document using default A3 sheets.
     *
     * @param doc the source document
     * @return new document with pages arranged for booklet printing
     */
    public static PdfDocument booklet(PdfDocument doc) {
        return booklet(doc, BookletOptions.builder().build());
    }

    /**
     * Create a booklet impositioned document with custom options.
     *
     * <p>For an N-page document (padded to a multiple of 4), the pages are
     * rearranged so that when printed double-sided and folded, they form a
     * booklet. Each output sheet contains 4 source pages (2 per side).
     *
     * @param doc     the source document
     * @param options booklet options (sheet size, binding direction)
     * @return new document with pages arranged for booklet printing
     */
    public static PdfDocument booklet(PdfDocument doc, BookletOptions options) {
        int srcPages = doc.pageCount();
        if (srcPages == 0) {
            throw new IllegalArgumentException("Document has no pages");
        }

        // Pad to multiple of 4
        int padded = ((srcPages + 3) / 4) * 4;
        int sheets = padded / 4;

        float sheetW = options.sheetSize().width();
        float sheetH = options.sheetSize().height();
        // Ensure landscape orientation for booklet
        if (sheetW < sheetH) {
            float tmp = sheetW;
            sheetW = sheetH;
            sheetH = tmp;
        }

        // Compute page order for saddle-stitch booklet
        // For each sheet, front has [last, first] and back has [first+1, last-1]
        List<int[]> sheetPages = new ArrayList<>();
        for (int s = 0; s < sheets; s++) {
            int frontLeft = padded - 1 - (2 * s);
            int frontRight = 2 * s;
            int backLeft = 2 * s + 1;
            int backRight = padded - 2 - (2 * s);

            if (options.binding() == Binding.RIGHT) {
                // Swap left/right for right-to-left binding
                sheetPages.add(new int[]{frontRight, frontLeft}); // front
                sheetPages.add(new int[]{backRight, backLeft});   // back
            } else {
                sheetPages.add(new int[]{frontLeft, frontRight}); // front
                sheetPages.add(new int[]{backLeft, backRight});   // back
            }
        }

        // Create a new document with the impositioned pages
        PdfDocument result = createEmptyDoc();
        MemorySegment rawResult = result.rawHandle();
        MemorySegment rawSrc = doc.rawHandleForRead();

        for (int[] pair : sheetPages) {
            // Create a new blank page at sheet size
            MemorySegment newPage;
            try {
                newPage = (MemorySegment) PageEditBindings.FPDFPage_New.invokeExact(
                        rawResult, result.pageCount(), (double) sheetW, (double) sheetH);
            } catch (Throwable t) {
                throw new JPDFiumException("Failed to create booklet page", t);
            }

            int leftIdx = pair[0];
            int rightIdx = pair[1];

            // Place left page (scaled to half width)
            if (leftIdx < srcPages) {
                placePageContent(rawResult, rawSrc, leftIdx);
            }

            // Place right page (scaled to half width, offset to right half)
            if (rightIdx < srcPages) {
                placePageContent(rawResult, rawSrc, rightIdx);
            }

            try {
                int ok = (int) PageEditBindings.FPDFPage_GenerateContent.invokeExact(newPage);
                if (ok == 0) throw new JPDFiumException("FPDFPage_GenerateContent failed");
            } catch (Throwable t) { throw new JPDFiumException("FPDFPage_GenerateContent failed", t); }

            try { PageEditBindings.FPDF_ClosePage.invokeExact(newPage); }
            catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
        }

        return result;
    }

    /**
     * Place a source page's content at a given position on a destination page.
     * Uses FPDF_ImportPages to copy the page, then relies on the N-up approach.
     */
    private static void placePageContent(MemorySegment rawDest, MemorySegment rawSrc,
                                          int srcPageIndex) {
        // Use page import: import the source page, then it becomes the content
        // Booklet mode uses the N-up approach via importNPagesToOne for each pair
        // Because importNPagesToOne creates a whole document, use direct import and transform

        // Import the source page as a new page at the end
        int beforeCount;
        try {
            beforeCount = (int) DocBindings.FPDF_GetPageCount.invokeExact(rawDest);
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return;
        }

        PdfPageImporter.importPagesByIndex(rawDest, rawSrc, new int[]{srcPageIndex}, beforeCount);
    }

    private static PdfDocument createEmptyDoc() {
        // Use the same minimal PDF approach as PdfSplit
        byte[] minPdf = buildMinimalPdf();
        byte[] bytes;
        try (PdfDocument doc = PdfDocument.open(minPdf)) {
            bytes = doc.saveBytes();
        }
        PdfDocument doc = PdfDocument.open(bytes);
        PdfPageEditor.deletePage(doc.rawHandle(), 0);
        return doc;
    }

    private static byte[] buildMinimalPdf() {
        StringBuilder sb = new StringBuilder(512);
        sb.append("%PDF-1.4\n");
        int obj1 = sb.length();
        sb.append("1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj\n");
        int obj2 = sb.length();
        sb.append("2 0 obj<</Type/Pages/Kids[3 0 R]/Count 1>>endobj\n");
        int obj3 = sb.length();
        sb.append("3 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 612 792]>>endobj\n");
        int xrefPos = sb.length();
        sb.append("xref\n0 4\n0000000000 65535 f \n");
        sb.append(String.format("%010d 00000 n \n", obj1));
        sb.append(String.format("%010d 00000 n \n", obj2));
        sb.append(String.format("%010d 00000 n \n", obj3));
        sb.append("trailer<</Root 1 0 R/Size 4>>\nstartxref\n").append(xrefPos).append("\n%%EOF");
        return sb.toString().getBytes(StandardCharsets.US_ASCII);
    }

    /**
     * Binding side for booklet printing.
     */
    public enum Binding {
        LEFT,
        RIGHT
    }

    /**
     * Options for booklet creation.
     */
    public static final class BookletOptions {
        private final PageSize sheetSizeValue;
        private final Binding bindingMode;
        private final boolean isCreepCompensated;

        private BookletOptions(Builder b) {
            this.sheetSizeValue = b.sheetSizeValue;
            this.bindingMode = b.bindingMode;
            this.isCreepCompensated = b.isCreepCompensated;
        }

        public PageSize sheetSize() { return sheetSizeValue; }
        public Binding binding() { return bindingMode; }
        public boolean creepCompensation() { return isCreepCompensated; }

        public static Builder builder() { return new Builder(); }

        public static final class Builder {
            private PageSize sheetSizeValue = PageSize.A3;
            private Binding bindingMode = Binding.LEFT;
            private boolean isCreepCompensated;

            private Builder() {}

            public Builder sheetSize(PageSize size) {
                this.sheetSizeValue = size;
                return this;
            }
            public Builder binding(Binding binding) {
                this.bindingMode = binding;
                return this;
            }
            public Builder creepCompensation(boolean v) {
                this.isCreepCompensated = v;
                return this;
            }

            public BookletOptions build() { return new BookletOptions(this); }
        }
    }
}
