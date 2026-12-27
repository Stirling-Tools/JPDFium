package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.panama.ActionBindings;
import stirling.software.jpdfium.panama.BookmarkBindings;
import stirling.software.jpdfium.panama.FfmHelper;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Optional;
import java.util.Set;
import stirling.software.jpdfium.exception.JPDFiumException;

/**
 * Navigate the bookmark (outline) tree of a PDF document.
 *
 * <pre>{@code
 * try (var doc = PdfDocument.open(Path.of("book.pdf"))) {
 *     MemorySegment rawDoc = JpdfiumLib.docRawHandle(doc.nativeHandle());
 *     List<Bookmark> bookmarks = PdfBookmarks.list(rawDoc);
 *     for (Bookmark bm : bookmarks) {
 *         System.out.printf("  %s -> page %d%n", bm.title(), bm.pageIndex());
 *     }
 * }
 * }</pre>
 */
public final class PdfBookmarks {

    /** Maximum tree depth to prevent infinite loops from circular references. */
    private static final int MAX_DEPTH = 100;
    private static final int SCRATCH_BYTES = 1024;

    private PdfBookmarks() {}

    /**
     * Returns the full bookmark tree for the document.
     *
     * @param rawDocSegment raw FPDF_DOCUMENT segment
     * @return root-level bookmarks (each may have children)
     */
    public static List<Bookmark> list(MemorySegment rawDocSegment) {
        try (Arena arena = Arena.ofConfined()) {
            Set<Long> visited = new HashSet<>();
            MemorySegment scratch = arena.allocate(SCRATCH_BYTES);
            return collectChildren(rawDocSegment, MemorySegment.NULL, 0, visited, arena, scratch);
        }
    }

    /**
     * Find a bookmark by its exact title.
     *
     * @param rawDocSegment raw FPDF_DOCUMENT segment
     * @param title         the title to search for (UTF-16LE internally)
     * @return the matching bookmark, or empty if not found
     */
    public static Optional<Bookmark> find(MemorySegment rawDocSegment, String title) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment titleSegment = FfmHelper.toWideString(arena, title);
            MemorySegment bookmarkSegment;
            try {
                bookmarkSegment = (MemorySegment) BookmarkBindings.FPDFBookmark_Find.invokeExact(rawDocSegment, titleSegment);
            } catch (Throwable t) {
                throw new JPDFiumException("FPDFBookmark_Find failed", t);
            }

            if (bookmarkSegment.equals(MemorySegment.NULL)) return Optional.empty();
            Set<Long> visited = new HashSet<>();
            MemorySegment scratch = arena.allocate(SCRATCH_BYTES);
            return Optional.of(toBookmark(rawDocSegment, bookmarkSegment, 0, visited, arena, scratch));
        }
    }

    private static List<Bookmark> collectChildren(MemorySegment rawDocSegment, MemorySegment parentBookmark,
                                                   int depth, Set<Long> visited, Arena arena, MemorySegment scratch) {
        if (depth > MAX_DEPTH || BookmarkBindings.FPDFBookmark_GetFirstChild == null) return Collections.emptyList();

        List<Bookmark> result = new ArrayList<>();
        MemorySegment childBookmark;
        try {
            childBookmark = (MemorySegment) BookmarkBindings.FPDFBookmark_GetFirstChild.invokeExact(rawDocSegment, parentBookmark);
        } catch (Throwable t) {
            throw new JPDFiumException("FPDFBookmark_GetFirstChild failed", t);
        }

        while (!childBookmark.equals(MemorySegment.NULL)) {
            long addr = childBookmark.address();
            if (!visited.add(addr)) {
                break; // Cycle detected in bookmark chain
            }
            result.add(toBookmark(rawDocSegment, childBookmark, depth, visited, arena, scratch));
            try {
                childBookmark = (MemorySegment) BookmarkBindings.FPDFBookmark_GetNextSibling.invokeExact(rawDocSegment, childBookmark);
            } catch (Throwable t) {
                throw new JPDFiumException("FPDFBookmark_GetNextSibling failed", t);
            }
        }
        return Collections.unmodifiableList(result);
    }

    private static Bookmark toBookmark(MemorySegment rawDocSegment, MemorySegment bookmarkSegment,
                                       int depth, Set<Long> visited, Arena arena, MemorySegment scratch) {
        String title = getTitle(bookmarkSegment, scratch);
        int pageIndex = -1;
        ActionType actionType = ActionType.UNSUPPORTED;
        Optional<String> uri = Optional.empty();
        Optional<String> filePath = Optional.empty();

        MemorySegment actionSegment;
        try {
            actionSegment = (MemorySegment) BookmarkBindings.FPDFBookmark_GetAction.invokeExact(bookmarkSegment);
        } catch (Throwable t) {
            throw new JPDFiumException("FPDFBookmark_GetAction failed", t);
        }

        if (!actionSegment.equals(MemorySegment.NULL)) {
            try {
                long type = (long) ActionBindings.FPDFAction_GetType.invokeExact(actionSegment);
                actionType = ActionType.fromCode(type);
            } catch (Throwable t) {
                throw new JPDFiumException("FPDFAction_GetType failed", t);
            }

            switch (actionType) {
                case GOTO -> {
                    MemorySegment destSegment;
                    try {
                        destSegment = (MemorySegment) ActionBindings.FPDFAction_GetDest.invokeExact(rawDocSegment, actionSegment);
                    } catch (Throwable t) {
                        throw new JPDFiumException(t);
                    }
                    if (!destSegment.equals(MemorySegment.NULL)) {
                        try {
                            pageIndex = (int) ActionBindings.FPDFDest_GetDestPageIndex.invokeExact(rawDocSegment, destSegment);
                        } catch (Throwable t) {
                            throw new JPDFiumException(t);
                        }
                    }
                }
                case URI -> uri = Optional.ofNullable(getActionUri(rawDocSegment, actionSegment, scratch));
                case LAUNCH, REMOTE_GOTO -> filePath = Optional.ofNullable(getActionFilePath(actionSegment, scratch));
                default -> {}
            }
        } else {
            MemorySegment destSegment;
            try {
                destSegment = (MemorySegment) BookmarkBindings.FPDFBookmark_GetDest.invokeExact(rawDocSegment, bookmarkSegment);
            } catch (Throwable t) {
                throw new JPDFiumException("FPDFBookmark_GetDest failed", t);
            }
            if (!destSegment.equals(MemorySegment.NULL)) {
                actionType = ActionType.GOTO;
                try {
                    pageIndex = (int) ActionBindings.FPDFDest_GetDestPageIndex.invokeExact(rawDocSegment, destSegment);
                } catch (Throwable t) {
                    throw new JPDFiumException(t);
                }
            }
        }

        List<Bookmark> children = collectChildren(rawDocSegment, bookmarkSegment, depth + 1, visited, arena, scratch);
        return new Bookmark(title, pageIndex, children, actionType, uri, filePath);
    }

    private static String getTitle(MemorySegment bookmarkSegment, MemorySegment scratch) {
        long needed;
        try {
            needed = (long) BookmarkBindings.FPDFBookmark_GetTitle.invokeExact(bookmarkSegment,
                    MemorySegment.NULL, 0L);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (needed <= 2) return "";

        if (needed <= scratch.byteSize()) {
            return readTitle(bookmarkSegment, scratch, needed);
        }
        try (Arena tmp = Arena.ofConfined()) {
            return readTitle(bookmarkSegment, tmp.allocate(needed), needed);
        }
    }

    private static String readTitle(MemorySegment bookmarkSegment, MemorySegment bufferSegment, long needed) {
        long written;
        try {
            written = (long) BookmarkBindings.FPDFBookmark_GetTitle.invokeExact(bookmarkSegment, bufferSegment, needed);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (written <= 0 || written > needed) throw new JPDFiumException("FPDFBookmark_GetTitle failed");
        return FfmHelper.fromWideString(bufferSegment, written);
    }

    private static String getActionUri(MemorySegment rawDocSegment, MemorySegment actionSegment,
                                       MemorySegment scratch) {
        long needed;
        try {
            needed = (long) ActionBindings.FPDFAction_GetURIPath.invokeExact(rawDocSegment, actionSegment,
                    MemorySegment.NULL, 0L);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (needed <= 1) return null;

        if (needed <= scratch.byteSize()) {
            return readActionUri(rawDocSegment, actionSegment, scratch, needed);
        }
        try (Arena tmp = Arena.ofConfined()) {
            return readActionUri(rawDocSegment, actionSegment, tmp.allocate(needed), needed);
        }
    }

    private static String readActionUri(MemorySegment rawDocSegment, MemorySegment actionSegment,
                                        MemorySegment bufferSegment, long needed) {
        long written;
        try {
            written = (long) ActionBindings.FPDFAction_GetURIPath.invokeExact(
                    rawDocSegment, actionSegment, bufferSegment, needed);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (written <= 0 || written > needed) throw new JPDFiumException("FPDFAction_GetURIPath failed");
        return FfmHelper.fromByteString(bufferSegment, written);
    }

    private static String getActionFilePath(MemorySegment actionSegment, MemorySegment scratch) {
        long needed;
        try {
            needed = (long) ActionBindings.FPDFAction_GetFilePath.invokeExact(actionSegment,
                    MemorySegment.NULL, 0L);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (needed <= 1) return null;

        if (needed <= scratch.byteSize()) {
            return readActionFilePath(actionSegment, scratch, needed);
        }
        try (Arena tmp = Arena.ofConfined()) {
            return readActionFilePath(actionSegment, tmp.allocate(needed), needed);
        }
    }

    private static String readActionFilePath(MemorySegment actionSegment,
                                             MemorySegment bufferSegment, long needed) {
        long written;
        try {
            written = (long) ActionBindings.FPDFAction_GetFilePath.invokeExact(actionSegment, bufferSegment, needed);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (written <= 0 || written > needed) throw new JPDFiumException("FPDFAction_GetFilePath failed");
        return FfmHelper.fromByteString(bufferSegment, written);
    }
}
