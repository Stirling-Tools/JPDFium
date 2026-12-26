package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.model.Rect;
import stirling.software.jpdfium.panama.ActionBindings;
import stirling.software.jpdfium.panama.AnnotationBindings;
import stirling.software.jpdfium.panama.FfmHelper;
import stirling.software.jpdfium.panama.LinkBindings;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Optional;
import stirling.software.jpdfium.exception.JPDFiumException;

/**
 * Extract hyperlinks from PDF pages.
 *
 * <pre>{@code
 * try (var doc = PdfDocument.open(Path.of("links.pdf"));
 *      var page = doc.page(0)) {
 *     MemorySegment rawDoc = JpdfiumLib.docRawHandle(doc.nativeHandle());
 *     MemorySegment rawPage = JpdfiumLib.pageRawHandle(page.nativeHandle());
 *     List<PdfLink> links = PdfLinks.list(rawDoc, rawPage);
 *     for (PdfLink link : links) {
 *         if (link.isExternal()) {
 *             System.out.printf("  External: %s at %s%n", link.uri().orElse(""), link.rect());
 *         } else {
 *             System.out.printf("  Internal: page %d at %s%n", link.pageIndex(), link.rect());
 *         }
 *     }
 * }
 * }</pre>
 */
public final class PdfLinks {

    private static final int SCRATCH_BYTES = 1024;

    private PdfLinks() {}

    /**
     * Enumerate all links on a page.
     *
     * @param doc  raw FPDF_DOCUMENT segment
     * @param page raw FPDF_PAGE segment
     * @return all links found on the page
     */
    public static List<PdfLink> list(MemorySegment doc, MemorySegment page) {
        List<PdfLink> result = new ArrayList<>();

        try (Arena arena = Arena.ofConfined()) {
            MemorySegment startPos = arena.allocate(ValueLayout.JAVA_INT);
            MemorySegment linkSeg = arena.allocate(ValueLayout.ADDRESS);
            MemorySegment rectSeg = arena.allocate(AnnotationBindings.FS_RECTF_LAYOUT);
            MemorySegment scratch = arena.allocate(SCRATCH_BYTES);
            startPos.set(ValueLayout.JAVA_INT, 0, 0);

            while (true) {
                int ok;
                try {
                    ok = (int) LinkBindings.FPDFLink_Enumerate.invokeExact(page, startPos, linkSeg);
                } catch (Throwable t) { throw new JPDFiumException("FPDFLink_Enumerate failed", t); }

                if (ok == 0) break;

                MemorySegment link = linkSeg.get(ValueLayout.ADDRESS, 0);
                if (link.equals(MemorySegment.NULL)) break;

                result.add(toLinkRecord(doc, link, rectSeg, scratch));
            }
        }
        return Collections.unmodifiableList(result);
    }

    /**
     * Find a link at a specific point on the page.
     *
     * @param doc  raw FPDF_DOCUMENT segment
     * @param page raw FPDF_PAGE segment
     * @param x    x coordinate in page space
     * @param y    y coordinate in page space
     * @return the link at that point, or empty if none
     */
    public static Optional<PdfLink> atPoint(MemorySegment doc, MemorySegment page, double x, double y) {
        MemorySegment link;
        try {
            link = (MemorySegment) LinkBindings.FPDFLink_GetLinkAtPoint.invokeExact(page, x, y);
        } catch (Throwable t) { throw new JPDFiumException("FPDFLink_GetLinkAtPoint failed", t); }

        if (link.equals(MemorySegment.NULL)) return Optional.empty();
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment rectSeg = arena.allocate(AnnotationBindings.FS_RECTF_LAYOUT);
            MemorySegment scratch = arena.allocate(SCRATCH_BYTES);
            return Optional.of(toLinkRecord(doc, link, rectSeg, scratch));
        }
    }

    private static PdfLink toLinkRecord(MemorySegment doc, MemorySegment link,
                                        MemorySegment rectSeg, MemorySegment scratch) {
        Rect rect = getLinkRect(link, rectSeg);
        ActionType actionType = ActionType.UNSUPPORTED;
        int pageIndex = -1;
        Optional<String> uri = Optional.empty();

        MemorySegment dest;
        try {
            dest = (MemorySegment) LinkBindings.FPDFLink_GetDest.invokeExact(doc, link);
        } catch (Throwable t) { throw new JPDFiumException(t); }

        if (!dest.equals(MemorySegment.NULL)) {
            actionType = ActionType.GOTO;
            try {
                pageIndex = (int) ActionBindings.FPDFDest_GetDestPageIndex.invokeExact(doc, dest);
            } catch (Throwable t) { throw new JPDFiumException(t); }
        }

        MemorySegment action;
        try {
            action = (MemorySegment) LinkBindings.FPDFLink_GetAction.invokeExact(link);
        } catch (Throwable t) { throw new JPDFiumException(t); }

        if (!action.equals(MemorySegment.NULL)) {
            long type;
            try {
                type = (long) ActionBindings.FPDFAction_GetType.invokeExact(action);
            } catch (Throwable t) { throw new JPDFiumException(t); }
            actionType = ActionType.fromCode(type);

            if (actionType == ActionType.URI) {
                uri = Optional.ofNullable(getUri(doc, action, scratch));
            } else if (actionType == ActionType.GOTO && pageIndex < 0) {
                MemorySegment actionDest;
                try {
                    actionDest = (MemorySegment) ActionBindings.FPDFAction_GetDest.invokeExact(doc, action);
                } catch (Throwable t) { throw new JPDFiumException(t); }
                if (!actionDest.equals(MemorySegment.NULL)) {
                    try {
                        pageIndex = (int) ActionBindings.FPDFDest_GetDestPageIndex.invokeExact(doc, actionDest);
                    } catch (Throwable t) { throw new JPDFiumException(t); }
                }
            }
        }

        return new PdfLink(rect, pageIndex, uri, actionType);
    }

    private static Rect getLinkRect(MemorySegment link, MemorySegment rectSeg) {
        int ok;
        try {
            ok = (int) LinkBindings.FPDFLink_GetAnnotRect.invokeExact(link, rectSeg);
        } catch (Throwable t) { throw new JPDFiumException(t); }
        if (ok == 0) return new Rect(0, 0, 0, 0);

        float left = rectSeg.get(ValueLayout.JAVA_FLOAT, 0);
        float top = rectSeg.get(ValueLayout.JAVA_FLOAT, 4);
        float right = rectSeg.get(ValueLayout.JAVA_FLOAT, 8);
        float bottom = rectSeg.get(ValueLayout.JAVA_FLOAT, 12);
        return new Rect(left, bottom, right - left, top - bottom);
    }

    private static String getUri(MemorySegment doc, MemorySegment action, MemorySegment scratch) {
        long needed;
        try {
            needed = (long) ActionBindings.FPDFAction_GetURIPath.invokeExact(doc, action,
                    MemorySegment.NULL, 0L);
        } catch (Throwable t) { throw new JPDFiumException(t); }
        if (needed <= 1) return null;

        if (needed <= scratch.byteSize()) {
            return readUri(doc, action, scratch, needed);
        }
        try (Arena tmp = Arena.ofConfined()) {
            return readUri(doc, action, tmp.allocate(needed), needed);
        }
    }

    private static String readUri(MemorySegment doc, MemorySegment action,
                                  MemorySegment buf, long needed) {
        long written;
        try {
            written = (long) ActionBindings.FPDFAction_GetURIPath.invokeExact(doc, action, buf, needed);
        } catch (Throwable t) { throw new JPDFiumException(t); }
        if (written <= 0 || written > needed) throw new JPDFiumException("FPDFAction_GetURIPath failed");
        return FfmHelper.fromByteString(buf, written);
    }
}
