package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.panama.DocBindings;
import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.panama.OutputTransaction;
import stirling.software.jpdfium.panama.QpdfLib;

import java.io.IOException;
import java.lang.foreign.MemorySegment;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

/**
 * Reorder, move, swap, and reverse pages within a PDF document.
 *
 * <p>In-place overloads ({@link PdfDocument}) modify an open document through
 * PDFium; file-to-file and byte-array overloads delegate directly to QPDF's
 * lossless page assembler when available, avoiding PDFium page import and full
 * object re-serialization.
 *
 * <pre>{@code
 * try (PdfDocument doc = PdfDocument.open(Path.of("report.pdf"))) {
 *     PdfPageReorder.movePage(doc, 5, 0);        // move page 5 to front
 *     PdfPageReorder.swapPages(doc, 0, 3);       // swap pages 0 and 3
 *     PdfPageReorder.reverse(doc);                // reverse all pages
 *     PdfPageReorder.reorder(doc, List.of(3, 0, 1, 2, 4)); // arbitrary order
 *     doc.save(Path.of("reordered.pdf"));
 * }
 * }</pre>
 */
public final class PdfPageReorder {

    private PdfPageReorder() {}

    /**
     * Reorder pages file-to-file using QPDF's lossless page assembler when
     * available, falling back to PDFium when QPDF is absent or rejects the input.
     *
     * @param input    source PDF path
     * @param output   destination PDF path
     * @param newOrder permutation of {@code [0, pageCount)}
     * @throws IOException on I/O error
     */
    public static void reorder(Path input, Path output, List<Integer> newOrder) throws IOException {
        if (input == null || output == null || newOrder == null) {
            throw new IllegalArgumentException("input, output, and newOrder must not be null");
        }
        int pageCount;
        try (PdfDocument probe = PdfDocument.open(input)) {
            pageCount = probe.pageCount();
        }
        reorderWithPageCount(input, output, newOrder, pageCount);
    }

    private static void reorderWithPageCount(Path input, Path output, List<Integer> newOrder,
                                             int pageCount) throws IOException {
        int[] indices = validatePermutation(newOrder, pageCount);
        if (isIdentity(indices)) {
            copyFileTransactionally(input, output);
            return;
        }
        if (QpdfLib.reorderPagesToFile(input, indices, output)) {
            return;
        }
        reorderWithPdfiumFallback(input, output, newOrder);
    }

    /**
     * PDFium fallback when QPDF is unavailable or rejects the input. Preserves
     * outline destinations via {@link PdfBookmarkEditor} and refuses inputs
     * whose structure tree or encryption cannot be preserved by PDFium import.
     */
    static void reorderWithPdfiumFallback(Path input, Path output, List<Integer> newOrder)
            throws IOException {
        try (PdfDocument doc = PdfDocument.open(input)) {
            requireFallbackSafe(doc);
            List<Bookmark> bookmarks = doc.bookmarks();
            applyOrder(doc, newOrder);
            if (!bookmarks.isEmpty()) {
                PdfBookmarkEditor.setBookmarks(doc, remapBookmarks(bookmarks, newOrder), output);
            } else {
                doc.save(output);
            }
        }
    }

    /**
     * Reorder pages in memory using QPDF when available, falling back to PDFium.
     *
     * @param input    source PDF bytes
     * @param newOrder permutation of {@code [0, pageCount)}
     * @return reordered PDF bytes
     */
    public static byte[] reorder(byte[] input, List<Integer> newOrder) {
        if (input == null || newOrder == null) {
            throw new IllegalArgumentException("input and newOrder must not be null");
        }
        int pageCount;
        try (PdfDocument probe = PdfDocument.open(input)) {
            pageCount = probe.pageCount();
        }
        return reorderBytesWithPageCount(input, newOrder, pageCount);
    }

    private static byte[] reorderBytesWithPageCount(byte[] input, List<Integer> newOrder,
                                                    int pageCount) {
        int[] indices = validatePermutation(newOrder, pageCount);
        if (isIdentity(indices)) {
            return input.clone();
        }
        byte[] qpdfOut = QpdfLib.reorderPages(input, indices);
        if (qpdfOut != null) {
            try (PdfDocument check = PdfDocument.open(qpdfOut)) {
                if (check.pageCount() == indices.length) {
                    return qpdfOut;
                }
            } catch (RuntimeException _) {
                // Fall through to PDFium reorder when QPDF output fails verification.
            }
        }
        return reorderBytesWithPdfiumFallback(input, newOrder);
    }

    /** In-memory counterpart to {@link #reorderWithPdfiumFallback(Path, Path, List)}. */
    static byte[] reorderBytesWithPdfiumFallback(byte[] input, List<Integer> newOrder) {
        try (PdfDocument doc = PdfDocument.open(input)) {
            requireFallbackSafe(doc);
            List<Bookmark> bookmarks = doc.bookmarks();
            applyOrder(doc, newOrder);
            byte[] saved = doc.saveBytes();
            if (!bookmarks.isEmpty()) {
                return PdfBookmarkEditor.setBookmarks(saved, remapBookmarks(bookmarks, newOrder));
            }
            return saved;
        }
    }

    private static void requireFallbackSafe(PdfDocument doc) {
        if (doc.securityHandlerRevision() > 0) {
            throw new JPDFiumException(
                    "QPDF page reorder unavailable or rejected input; refusing PDFium fallback "
                            + "that would drop document encryption");
        }
        if (isCatalogTagged(doc)) {
            throw new JPDFiumException(
                    "QPDF page reorder unavailable or rejected input; refusing PDFium fallback "
                            + "that would break structure tree page references");
        }
        int pageCount = doc.pageCount();
        for (int i = 0; i < pageCount; i++) {
            try (PdfPage page = doc.page(i)) {
                if (!page.structureTree().isEmpty()) {
                    throw new JPDFiumException(
                            "QPDF page reorder unavailable or rejected input; refusing PDFium "
                                    + "fallback that would break structure tree page references");
                }
            }
        }
    }

    private static boolean isCatalogTagged(PdfDocument doc) {
        if (DocBindings.FPDFCatalog_IsTagged == null) return false;
        try {
            return (int) DocBindings.FPDFCatalog_IsTagged.invokeExact(doc.rawHandleForRead()) != 0;
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return false;
        }
    }

    /**
     * Reverse all pages file-to-file using QPDF when available.
     *
     * @param input  source PDF path
     * @param output destination PDF path
     * @throws IOException on I/O error
     */
    public static void reverse(Path input, Path output) throws IOException {
        if (input == null || output == null) {
            throw new IllegalArgumentException("input and output must not be null");
        }
        int n;
        try (PdfDocument probe = PdfDocument.open(input)) {
            n = probe.pageCount();
        }
        if (n <= 1) {
            copyFileTransactionally(input, output);
            return;
        }
        List<Integer> order = new ArrayList<>(n);
        for (int i = n - 1; i >= 0; i--) order.add(i);
        reorderWithPageCount(input, output, order, n);
    }

    /**
     * Reverse all pages in memory using QPDF when available.
     *
     * @param input source PDF bytes
     * @return reversed PDF bytes
     */
    public static byte[] reverse(byte[] input) {
        if (input == null) throw new IllegalArgumentException("input must not be null");
        int n;
        try (PdfDocument probe = PdfDocument.open(input)) {
            n = probe.pageCount();
        }
        if (n <= 1) return input.clone();
        List<Integer> order = new ArrayList<>(n);
        for (int i = n - 1; i >= 0; i--) order.add(i);
        return reorderBytesWithPageCount(input, order, n);
    }

    /**
     * Move a single page file-to-file using QPDF when available.
     *
     * @param input  source PDF path
     * @param output destination PDF path
     * @param from   0-based source index
     * @param to     0-based target index
     * @throws IOException on I/O error
     */
    @SuppressWarnings("ListRemoveAmbiguous")
    public static void movePage(Path input, Path output, int from, int to) throws IOException {
        if (input == null || output == null) {
            throw new IllegalArgumentException("input and output must not be null");
        }
        int n;
        try (PdfDocument probe = PdfDocument.open(input)) {
            n = probe.pageCount();
        }
        validateIndex(from, n);
        validateIndex(to, n);
        if (from == to) {
            copyFileTransactionally(input, output);
            return;
        }
        List<Integer> order = new ArrayList<>(n);
        for (int i = 0; i < n; i++) order.add(i);
        int page = order.remove(from);
        order.add(to, page);
        reorderWithPageCount(input, output, order, n);
    }

    /**
     * Swap two pages file-to-file using QPDF when available.
     *
     * @param input  source PDF path
     * @param output destination PDF path
     * @param a      0-based first page index
     * @param b      0-based second page index
     * @throws IOException on I/O error
     */
    public static void swapPages(Path input, Path output, int a, int b) throws IOException {
        if (input == null || output == null) {
            throw new IllegalArgumentException("input and output must not be null");
        }
        int n;
        try (PdfDocument probe = PdfDocument.open(input)) {
            n = probe.pageCount();
        }
        validateIndex(a, n);
        validateIndex(b, n);
        if (a == b) {
            copyFileTransactionally(input, output);
            return;
        }
        List<Integer> order = new ArrayList<>(n);
        for (int i = 0; i < n; i++) order.add(i);
        Collections.swap(order, a, b);
        reorderWithPageCount(input, output, order, n);
    }

    private static int[] validatePermutation(List<Integer> newOrder, int n) {
        if (newOrder.size() != n) {
            throw new IllegalArgumentException(
                    "newOrder size (%d) must match page count (%d)".formatted(newOrder.size(), n));
        }
        boolean[] seen = new boolean[n];
        int[] indices = new int[n];
        for (int i = 0; i < n; i++) {
            int idx = newOrder.get(i);
            if (idx < 0 || idx >= n) {
                throw new IllegalArgumentException("Invalid page index: " + idx);
            }
            if (seen[idx]) {
                throw new IllegalArgumentException("Duplicate page index: " + idx);
            }
            seen[idx] = true;
            indices[i] = idx;
        }
        return indices;
    }

    private static boolean isIdentity(int[] indices) {
        for (int i = 0; i < indices.length; i++) {
            if (indices[i] != i) return false;
        }
        return true;
    }

    private static void copyFileTransactionally(Path input, Path output) throws IOException {
        if (Files.exists(output) && Files.isSameFile(input, output)) return;
        try (OutputTransaction tx = OutputTransaction.begin(output)) {
            Files.copy(input, tx.staging(), java.nio.file.StandardCopyOption.REPLACE_EXISTING);
            tx.publish(null);
        }
    }

    /**
     * Move a single page from one position to another.
     *
     * @param doc  the document to modify (in place)
     * @param from 0-based index of the page to move
     * @param to   0-based target index
     */
    @SuppressWarnings("ListRemoveAmbiguous") // from is a position, not a value
    public static void movePage(PdfDocument doc, int from, int to) {
        int n = doc.pageCount();
        validateIndex(from, n);
        validateIndex(to, n);
        if (from == to) return;

        List<Integer> order = new ArrayList<>();
        for (int i = 0; i < n; i++) order.add(i);
        int page = order.remove(from); // index-based: from is a position
        order.add(to, page);
        applyOrder(doc, order);
    }

    /**
     * Swap two pages.
     *
     * @param doc the document to modify (in place)
     * @param a   0-based index of the first page
     * @param b   0-based index of the second page
     */
    public static void swapPages(PdfDocument doc, int a, int b) {
        int n = doc.pageCount();
        validateIndex(a, n);
        validateIndex(b, n);
        if (a == b) return;

        List<Integer> order = new ArrayList<>();
        for (int i = 0; i < n; i++) order.add(i);
        Collections.swap(order, a, b);
        applyOrder(doc, order);
    }

    /**
     * Reorder pages according to the given index list.
     *
     * <p>The list must contain exactly {@code doc.pageCount()} entries and must be
     * a permutation of {@code [0, pageCount)}.
     *
     * @param doc      the document to modify (in place)
     * @param newOrder list of 0-based page indices in the desired order
     */
    public static void reorder(PdfDocument doc, List<Integer> newOrder) {
        int n = doc.pageCount();
        if (newOrder.size() != n) {
            throw new IllegalArgumentException(
                    "newOrder size (%d) must match page count (%d)".formatted(newOrder.size(), n));
        }
        boolean[] seen = new boolean[n];
        for (int idx : newOrder) {
            if (idx < 0 || idx >= n) {
                throw new IllegalArgumentException("Invalid page index: " + idx);
            }
            if (seen[idx]) {
                throw new IllegalArgumentException("Duplicate page index: " + idx);
            }
            seen[idx] = true;
        }
        applyOrder(doc, newOrder);
    }

    /**
     * Reverse the order of all pages.
     *
     * @param doc the document to modify (in place)
     */
    public static void reverse(PdfDocument doc) {
        int n = doc.pageCount();
        if (n <= 1) return;
        List<Integer> order = new ArrayList<>();
        for (int i = n - 1; i >= 0; i--) order.add(i);
        applyOrder(doc, order);
    }

    /**
     * Move a contiguous range of pages to a new position.
     *
     * @param doc       the document to modify (in place)
     * @param fromStart first page of the range (inclusive, 0-based)
     * @param fromEnd   last page of the range (inclusive, 0-based)
     * @param to        target position for the range (0-based)
     */
    public static void moveRange(PdfDocument doc, int fromStart, int fromEnd, int to) {
        int n = doc.pageCount();
        validateIndex(fromStart, n);
        validateIndex(fromEnd, n);
        if (fromEnd < fromStart) {
            throw new IllegalArgumentException(
                    "fromEnd (%d) must be >= fromStart (%d)".formatted(fromEnd, fromStart));
        }

        List<Integer> order = new ArrayList<>();
        for (int i = 0; i < n; i++) order.add(i);

        // Extract the range
        List<Integer> range = new ArrayList<>(order.subList(fromStart, fromEnd + 1));
        order.subList(fromStart, fromEnd + 1).clear();

        // Insert at target (clamp to valid range after removal)
        int insertAt = Math.min(to, order.size());
        order.addAll(insertAt, range);

        applyOrder(doc, order);
    }

    /**
     * Apply a page ordering by importing pages into a temp document and back.
     *
     * <p>Uses PDFium's FPDF_ImportPagesByIndex to copy pages in the desired order
     * into a fresh document, then replaces all pages in the original.
     */
    private static void applyOrder(PdfDocument doc, List<Integer> order) {
        int pageCount = doc.pageCount();
        MemorySegment rawDocSegment = doc.rawHandle();

        boolean isIdentity = true;
        for (int i = 0; i < pageCount; i++) {
            if (order.get(i) != i) {
                isIdentity = false;
                break;
            }
        }
        if (isIdentity) return;

        int[] indices = order.stream().mapToInt(Integer::intValue).toArray();
        if (!PdfPageImporter.importPagesByIndex(rawDocSegment, rawDocSegment, indices, pageCount)) {
            throw new JPDFiumException(
                    "FPDF_ImportPagesByIndex failed; page order was not applied");
        }

        for (int i = pageCount - 1; i >= 0; i--) {
            PdfPageEditor.deletePage(rawDocSegment, i);
        }
    }

    /**
     * Remap bookmark destinations according to the new page ordering.
     *
     * @param bookmarks list of bookmarks (with possible children)
     * @param order     the permutation list of page indices
     * @return remapped list of bookmarks
     */
    public static List<Bookmark> remapBookmarks(List<Bookmark> bookmarks, List<Integer> order) {
        List<Bookmark> result = new ArrayList<>(bookmarks.size());
        for (Bookmark bookmark : bookmarks) {
            int newPageIndex = bookmark.pageIndex() >= 0 && bookmark.pageIndex() < order.size()
                    ? order.indexOf(bookmark.pageIndex())
                    : bookmark.pageIndex();
            List<Bookmark> newChildren = bookmark.hasChildren()
                    ? remapBookmarks(bookmark.children(), order)
                    : Collections.emptyList();
            result.add(new Bookmark(
                    bookmark.title(),
                    newPageIndex,
                    newChildren,
                    bookmark.actionType(),
                    bookmark.uri(),
                    bookmark.filePath()));
        }
        return result;
    }

    private static void validateIndex(int index, int pageCount) {
        if (index < 0 || index >= pageCount) {
            throw new IllegalArgumentException(
                    "Page index %d out of range [0, %d)".formatted(index, pageCount));
        }
    }
}
