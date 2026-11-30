package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.model.Rect;
import stirling.software.jpdfium.panama.EmbedPdfAnnotationBindings;
import stirling.software.jpdfium.panama.FfmHelper;
import stirling.software.jpdfium.panama.AnnotationBindings;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Optional;
import stirling.software.jpdfium.exception.JPDFiumException;

/**
 * Full CRUD operations for PDF annotations.
 *
 * <p>Supports reading, creating, modifying, and removing annotations on PDF pages.
 * Covers all 28 annotation types defined by the PDF spec.
 *
 * <pre>{@code
 * try (var doc = PdfDocument.open(Path.of("annotated.pdf"))) {
 *     MemorySegment rawPage = JpdfiumLib.pageRawHandle(page.nativeHandle());
 *     List<Annotation> annots = PdfAnnotations.list(rawPage);
 *     for (Annotation a : annots) {
 *         System.out.printf("  [%s] at %s%n", a.type(), a.rect());
 *     }
 * }
 * }</pre>
 */
public final class PdfAnnotations {

    private static final int[] EMPTY_OBJECT_NUMBERS = new int[0];

    private PdfAnnotations() {}

    /**
     * Returns the count of annotations on a page.
     */
    public static int count(MemorySegment page) {
        if (AnnotationBindings.FPDFPage_GetAnnotCount == null) {
            return 0;
        }
        try {
            return (int) AnnotationBindings.FPDFPage_GetAnnotCount.invokeExact(page);
        } catch (Throwable t) { throw new JPDFiumException("FPDFPage_GetAnnotCount failed", t); }
    }

    /**
     * True when every widget annotation has a usable normal appearance stream.
     *
     * <p>PDFium's {@code FPDFPage_Flatten} dereferences annotation appearance
     * objects without checking them. A damaged PDF can therefore crash inside
     * PDFium. Callers that are about to flatten must fail closed when a widget
     * has no normal appearance.
     *
     * @param page raw FPDF_PAGE segment
     * @return true when flattening is safe for widget appearances
     */
    public static boolean widgetsHaveUsableAppearance(MemorySegment page) {
        if (AnnotationBindings.FPDFAnnot_GetAP == null) return false;
        int n = count(page);
        for (int i = 0; i < n; i++) {
            MemorySegment annot;
            try {
                annot = (MemorySegment) AnnotationBindings.FPDFPage_GetAnnot.invokeExact(page, i);
            } catch (Throwable t) {
                throw new JPDFiumException(t);
            }
            if (annot.equals(MemorySegment.NULL)) return false;
            try {
                int subtype = (int) AnnotationBindings.FPDFAnnot_GetSubtype.invokeExact(annot);
                if (subtype != AnnotationType.WIDGET.code()
                        && subtype != AnnotationType.XFA_WIDGET.code()) {
                    continue;
                }
                long apLen = (long) AnnotationBindings.FPDFAnnot_GetAP.invokeExact(
                        annot, 0, MemorySegment.NULL, 0L);
                // FPDFAnnot_GetAP includes the UTF-16 NUL terminator; a widget
                // with no normal appearance returns 2, and malformed /AP data
                // returns 0.
                if (apLen <= 2) return false;
            } catch (Throwable t) {
                throw new JPDFiumException(t);
            } finally {
                closeAnnot(annot);
            }
        }
        return true;
    }

    /**
     * List all annotations on a page.
     *
     * @param page raw FPDF_PAGE segment
     * @return all annotations with their properties
     */
    public static List<Annotation> list(MemorySegment page) {
        int n = count(page);
        if (n <= 0) return Collections.emptyList();

        List<Annotation> result = new ArrayList<>(n);
        for (int i = 0; i < n; i++) {
            MemorySegment annot;
            try {
                annot = (MemorySegment) AnnotationBindings.FPDFPage_GetAnnot.invokeExact(page, i);
            } catch (Throwable t) { throw new JPDFiumException(t); }

            if (annot.equals(MemorySegment.NULL)) continue;
            try {
                result.add(readAnnotation(annot, i));
            } finally {
                closeAnnot(annot);
            }
        }
        return Collections.unmodifiableList(result);
    }

    /**
     * Get a single annotation by index.
     *
     * @param page  raw FPDF_PAGE segment
     * @param index 0-based annotation index
     * @return the annotation, or empty if index is out of range
     */
    public static Optional<Annotation> get(MemorySegment page, int index) {
        MemorySegment annot;
        try {
            annot = (MemorySegment) AnnotationBindings.FPDFPage_GetAnnot.invokeExact(page, index);
        } catch (Throwable t) { throw new JPDFiumException(t); }

        if (annot.equals(MemorySegment.NULL)) return Optional.empty();
        try {
            return Optional.of(readAnnotation(annot, index));
        } finally {
            closeAnnot(annot);
        }
    }

    /**
     * Create a new annotation of the given type.
     *
     * @param page    raw FPDF_PAGE segment
     * @param type    the annotation subtype
     * @param rect    the bounding rectangle (PDF page coordinates)
     * @return the index of the created annotation
     */
    public static int create(MemorySegment page, AnnotationType type, Rect rect) {
        MemorySegment annot;
        try {
            annot = (MemorySegment) AnnotationBindings.FPDFPage_CreateAnnot.invokeExact(page, type.code());
        } catch (Throwable t) { throw new JPDFiumException(t); }

        if (annot.equals(MemorySegment.NULL)) {
            throw new JPDFiumException("Failed to create annotation of type " + type);
        }
        try {
            setAnnotRect(annot, rect);
            int index;
            try {
                index = (int) AnnotationBindings.FPDFPage_GetAnnotIndex.invokeExact(page, annot);
            } catch (Throwable t) { throw new JPDFiumException(t); }
            return index;
        } finally {
            closeAnnot(annot);
        }
    }

    /**
     * Set the text content of an annotation.
     *
     * @param page    raw FPDF_PAGE segment
     * @param index   annotation index
     * @param content the text to set
     */
    public static void setContents(MemorySegment page, int index, String content) {
        MemorySegment annot = openAnnot(page, index);
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment key = arena.allocateFrom(AnnotationKeys.CONTENTS);
            MemorySegment value = FfmHelper.toWideString(arena, content);
            try {
                int ok = (int) AnnotationBindings.FPDFAnnot_SetStringValue.invokeExact(annot, key, value);
                if (ok == 0) throw new JPDFiumException("FPDFAnnot_SetStringValue failed");
            } catch (Throwable t) { throw new JPDFiumException(t); }
        } finally {
            closeAnnot(annot);
        }
    }

    /**
     * Set the color of an annotation.
     *
     * @param page  raw FPDF_PAGE segment
     * @param index annotation index
     * @param r     red (0-255)
     * @param g     green (0-255)
     * @param b     blue (0-255)
     * @param a     alpha (0-255)
     */
    public static void setColor(MemorySegment page, int index, int r, int g, int b, int a) {
        MemorySegment annot = openAnnot(page, index);
        try {
            int ok = (int) AnnotationBindings.FPDFAnnot_SetColor.invokeExact(annot, 0, r, g, b, a);
            if (ok == 0) throw new JPDFiumException("FPDFAnnot_SetColor failed");
        } catch (Throwable t) { throw new JPDFiumException(t); }
        finally { closeAnnot(annot); }
    }

    /**
     * Set the annotation flags.
     *
     * @param page  raw FPDF_PAGE segment
     * @param index annotation index
     * @param flags annotation flags bitmask
     */
    public static void setFlags(MemorySegment page, int index, int flags) {
        MemorySegment annot = openAnnot(page, index);
        try {
            int ok = (int) AnnotationBindings.FPDFAnnot_SetFlags.invokeExact(annot, flags);
            if (ok == 0) throw new JPDFiumException("FPDFAnnot_SetFlags failed");
        } catch (Throwable t) { throw new JPDFiumException(t); }
        finally { closeAnnot(annot); }
    }

    /**
     * Remove an annotation by index.
     *
     * @param page  raw FPDF_PAGE segment
     * @param index 0-based annotation index
     * @return true if removal succeeded
     */
    public static boolean remove(MemorySegment page, int index) {
        try {
            return (int) AnnotationBindings.FPDFPage_RemoveAnnot.invokeExact(page, index) != 0;
        } catch (Throwable t) { throw new JPDFiumException("FPDFPage_RemoveAnnot failed", t); }
    }

    /**
     * Crop-scope the page's annotations to {@code crop}: annotations outside
     * the rectangle are removed, fully-inside ones are untouched. Straddling
     * annotations without an appearance stream (links, popups) have their
     * {@code /Rect} clipped; ones with an appearance keep {@code /Rect} so the
     * viewer is not forced to rescale the appearance form (the page boxes clip
     * them visually).
     *
     * <p>One confined arena for the whole pass, no per-annotation records.
     *
     * @param page raw FPDF_PAGE segment
     * @param crop crop rectangle in unrotated page coordinates
     * @return object numbers of the removed annotations
     * @throws JPDFiumException if a removed annotation has no positive object
     *     number: without an identity the form-field cleanup cannot tell a
     *     removed widget from a surviving one and would keep a recoverable
     *     value, so the crop fails instead of reporting success
     */
    public static int[] clipToRect(MemorySegment page, Rect crop) {
        int n = count(page);
        if (n <= 0) return EMPTY_OBJECT_NUMBERS;
        List<Integer> removed = new ArrayList<>();
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment rectSeg = arena.allocate(AnnotationBindings.FS_RECTF_LAYOUT);
            MemorySegment apKey = arena.allocateFrom("AP");
            for (int i = n - 1; i >= 0; i--) {
                MemorySegment annot;
                try {
                    annot = (MemorySegment) AnnotationBindings.FPDFPage_GetAnnot.invokeExact(page, i);
                } catch (Throwable t) { throw new JPDFiumException(t); }
                if (annot.equals(MemorySegment.NULL)) continue;
                try {
                    int rectOk;
                    try {
                        rectOk = (int) AnnotationBindings.FPDFAnnot_GetRect.invokeExact(annot, rectSeg);
                    } catch (Throwable t) { throw new JPDFiumException(t); }
                    if (rectOk == 0) continue;
                    float left = rectSeg.get(ValueLayout.JAVA_FLOAT, 0);
                    float top = rectSeg.get(ValueLayout.JAVA_FLOAT, 4);
                    float right = rectSeg.get(ValueLayout.JAVA_FLOAT, 8);
                    float bottom = rectSeg.get(ValueLayout.JAVA_FLOAT, 12);
                    float cx0 = Math.max(left, crop.x());
                    float cy0 = Math.max(bottom, crop.y());
                    float cx1 = Math.min(right, crop.x() + crop.width());
                    float cy1 = Math.min(top, crop.y() + crop.height());
                    if (cx1 <= cx0 || cy1 <= cy0) {
                        int subtype;
                        try {
                            subtype = (int) AnnotationBindings.FPDFAnnot_GetSubtype.invokeExact(annot);
                        } catch (Throwable t) { throw new JPDFiumException(t); }
                        int objectNumber = 0;
                        if (EmbedPdfAnnotationBindings.EPDFAnnot_GetObjectNumber != null) {
                            try {
                                objectNumber = (int) EmbedPdfAnnotationBindings.EPDFAnnot_GetObjectNumber
                                        .invokeExact(annot);
                            } catch (Throwable t) { throw new JPDFiumException(t); }
                        }
                        int removedOk;
                        try {
                            removedOk = (int) AnnotationBindings.FPDFPage_RemoveAnnot.invokeExact(page, i);
                        } catch (Throwable t) { throw new JPDFiumException(t); }
                        if (removedOk == 0) throw new JPDFiumException("FPDFPage_RemoveAnnot failed");
                        if (subtype == 20 && objectNumber > 0) {
                            removed.add(objectNumber);
                        } else if (subtype == 20) {
                            throw new JPDFiumException("removed widget has no object number; "
                                    + "form cleanup is unverifiable");
                        }
                    } else if ((cx0 != left || cy0 != bottom || cx1 != right || cy1 != top)
                            && !hasAppearance(annot, apKey)) {
                        rectSeg.set(ValueLayout.JAVA_FLOAT, 0, cx0);
                        rectSeg.set(ValueLayout.JAVA_FLOAT, 4, cy1);
                        rectSeg.set(ValueLayout.JAVA_FLOAT, 8, cx1);
                        rectSeg.set(ValueLayout.JAVA_FLOAT, 12, cy0);
                        int rectSetOk;
                        try {
                            rectSetOk = (int) AnnotationBindings.FPDFAnnot_SetRect.invokeExact(annot, rectSeg);
                        } catch (Throwable t) { throw new JPDFiumException(t); }
                        if (rectSetOk == 0) throw new JPDFiumException("FPDFAnnot_SetRect failed");
                    }
                } finally {
                    closeAnnot(annot);
                }
            }
        }
        int[] out = new int[removed.size()];
        for (int i = 0; i < out.length; i++) out[i] = removed.get(i);
        return out;
    }

    private static boolean hasAppearance(MemorySegment annot, MemorySegment apKey) {
        if (AnnotationBindings.FPDFAnnot_HasKey == null) return true;
        try {
            return (int) AnnotationBindings.FPDFAnnot_HasKey.invokeExact(annot, apKey) != 0;
        } catch (Throwable t) { throw new JPDFiumException(t); }
    }

    private static Annotation readAnnotation(MemorySegment annot, int index) {
        int subtypeCode;
        try {
            subtypeCode = (int) AnnotationBindings.FPDFAnnot_GetSubtype.invokeExact(annot);
        } catch (Throwable t) { throw new JPDFiumException(t); }

        Rect rect = getAnnotRect(annot);
        int flags;
        try {
            flags = (int) AnnotationBindings.FPDFAnnot_GetFlags.invokeExact(annot);
        } catch (Throwable t) { throw new JPDFiumException(t); }

        Optional<String> contents = getAnnotStringValue(annot, AnnotationKeys.CONTENTS);

        return new Annotation(index, AnnotationType.fromCode(subtypeCode), rect, flags, contents);
    }

    private static Rect getAnnotRect(MemorySegment annot) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment rectSeg = arena.allocate(AnnotationBindings.FS_RECTF_LAYOUT);
            try {
                int ok = (int) AnnotationBindings.FPDFAnnot_GetRect.invokeExact(annot, rectSeg);
                if (ok == 0) return new Rect(0, 0, 0, 0);
            } catch (Throwable t) { throw new JPDFiumException(t); }

            float left = rectSeg.get(ValueLayout.JAVA_FLOAT, 0);
            float top = rectSeg.get(ValueLayout.JAVA_FLOAT, 4);
            float right = rectSeg.get(ValueLayout.JAVA_FLOAT, 8);
            float bottom = rectSeg.get(ValueLayout.JAVA_FLOAT, 12);
            return new Rect(left, bottom, right - left, top - bottom);
        }
    }

    private static void setAnnotRect(MemorySegment annot, Rect rect) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment rectSeg = arena.allocate(AnnotationBindings.FS_RECTF_LAYOUT);
            rectSeg.set(ValueLayout.JAVA_FLOAT, 0, rect.x());                          // left
            rectSeg.set(ValueLayout.JAVA_FLOAT, 4, rect.y() + rect.height());          // top
            rectSeg.set(ValueLayout.JAVA_FLOAT, 8, rect.x() + rect.width());           // right
            rectSeg.set(ValueLayout.JAVA_FLOAT, 12, rect.y());                         // bottom
            try {
                int ok = (int) AnnotationBindings.FPDFAnnot_SetRect.invokeExact(annot, rectSeg);
                if (ok == 0) throw new JPDFiumException("FPDFAnnot_SetRect failed");
            } catch (Throwable t) { throw new JPDFiumException(t); }
        }
    }

    static Optional<String> getAnnotStringValue(MemorySegment annot, String key) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment keySeg = arena.allocateFrom(key);
            long needed;
            try {
                needed = (long) AnnotationBindings.FPDFAnnot_GetStringValue.invokeExact(annot, keySeg,
                        MemorySegment.NULL, 0L);
            } catch (Throwable t) { throw new JPDFiumException(t); }
            if (needed <= 2) return Optional.empty();

            MemorySegment buf = arena.allocate(needed);
            try {
                AnnotationBindings.FPDFAnnot_GetStringValue.invoke(annot, keySeg, buf, needed);
            } catch (Throwable t) { throw new JPDFiumException(t); }
            String value = FfmHelper.fromWideString(buf, needed);
            return value.isEmpty() ? Optional.empty() : Optional.of(value);
        }
    }

    private static MemorySegment openAnnot(MemorySegment page, int index) {
        MemorySegment annot;
        try {
            annot = (MemorySegment) AnnotationBindings.FPDFPage_GetAnnot.invokeExact(page, index);
        } catch (Throwable t) { throw new JPDFiumException(t); }
        if (annot.equals(MemorySegment.NULL)) {
            throw new IndexOutOfBoundsException("Annotation index " + index + " not found");
        }
        return annot;
    }

    private static void closeAnnot(MemorySegment annot) {
        try {
            AnnotationBindings.FPDFPage_CloseAnnot.invokeExact(annot);
        } catch (Throwable t) { throw new JPDFiumException(t); }
    }
}
