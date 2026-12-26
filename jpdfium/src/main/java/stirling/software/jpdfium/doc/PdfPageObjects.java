package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.model.Rect;
import stirling.software.jpdfium.panama.PageEditBindings;
import stirling.software.jpdfium.panama.FfmHelper;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.lang.invoke.MethodHandle;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

/**
 * Enumerate and inspect page objects (text, images, paths, shading, form XObjects).
 */
public final class PdfPageObjects {

    private static final int MARK_BUFFER_BYTES = 256;

    private record Scratch(MemorySegment bounds, MemorySegment matrix, MemorySegment color,
                           MemorySegment stroke, MemorySegment mark) {
        static Scratch allocate(Arena arena) {
            return new Scratch(
                    arena.allocate(4 * ValueLayout.JAVA_FLOAT.byteSize()),
                    arena.allocate(PageEditBindings.FS_MATRIX_LAYOUT),
                    arena.allocate(4 * ValueLayout.JAVA_INT.byteSize()),
                    arena.allocate(ValueLayout.JAVA_FLOAT.byteSize()),
                    arena.allocate(MARK_BUFFER_BYTES));
        }
    }

    private PdfPageObjects() {}

    /**
     * List all objects on a page with full property details.
     */
    public static List<PageObject> list(MemorySegment rawPage) {
        int count;
        try {
            count = (int) PageEditBindings.FPDFPage_CountObjects.invokeExact(rawPage);
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return Collections.emptyList();
        }

        List<PageObject> result = new ArrayList<>(count);
        try (Arena arena = Arena.ofConfined()) {
            Scratch scratch = Scratch.allocate(arena);
            for (int i = 0; i < count; i++) {
                MemorySegment obj;
                try {
                    obj = (MemorySegment) PageEditBindings.FPDFPage_GetObject.invokeExact(rawPage, i);
                } catch (Throwable t) { continue; }
                if (obj.equals(MemorySegment.NULL)) continue;

                result.add(readObject(obj, i, scratch));
            }
        }
        return Collections.unmodifiableList(result);
    }

    /**
     * Get a summary of page content without full object details.
     */
    public static PageContentSummary summarize(MemorySegment rawPage) {
        int count;
        try {
            count = (int) PageEditBindings.FPDFPage_CountObjects.invokeExact(rawPage);
        } catch (Throwable t) {
            return new PageContentSummary(0, 0, 0, 0, 0, false);
        }

        int text = 0;
        int image = 0;
        int path = 0;
        int shading = 0;
        int form = 0;
        for (int i = 0; i < count; i++) {
            MemorySegment obj;
            try {
                obj = (MemorySegment) PageEditBindings.FPDFPage_GetObject.invokeExact(rawPage, i);
            } catch (Throwable t) { continue; }
            if (obj.equals(MemorySegment.NULL)) continue;

            int type;
            try { type = (int) PageEditBindings.FPDFPageObj_GetType.invokeExact(obj); }
            catch (Throwable t) { continue; }

            switch (type) {
                case 1 -> text++;
                case 2 -> path++;
                case 3 -> image++;
                case 4 -> shading++;
                case 5 -> form++;
                default -> {}
            }
        }

        boolean hasTransparency;
        try {
            hasTransparency = (int) PageEditBindings.FPDFPage_HasTransparency.invokeExact(rawPage) != 0;
        } catch (Throwable t) { hasTransparency = false; }

        return new PageContentSummary(text, image, path, shading, form, hasTransparency);
    }

    /**
     * Strict transparency probe for conformance gates.
     *
     * <p>{@link #summarize(MemorySegment)} deliberately treats a failed probe
     * as "no transparency", which is correct for an informational summary but
     * not for a PDF/X preflight. This method checks the page flag and then
     * every page object, recursing into form XObjects, so constant alpha in an
     * ExtGState ({@code /ca 0.5}) is detected even though PDFium's page-level
     * flag only covers transparency-group state. Any probe failure is reported
     * instead of being folded into {@code false}.
     */
    public static boolean hasTransparencyStrict(MemorySegment rawPage) {
        if (rawPage == null || rawPage.equals(MemorySegment.NULL)) {
            throw new JPDFiumException("transparency check requires an open page");
        }
        try {
            if ((int) PageEditBindings.FPDFPage_HasTransparency.invokeExact(rawPage) != 0) {
                return true;
            }
        } catch (Throwable t) {
            throw new JPDFiumException("FPDFPage_HasTransparency failed", t);
        }

        int count;
        try {
            count = (int) PageEditBindings.FPDFPage_CountObjects.invokeExact(rawPage);
        } catch (Throwable t) {
            throw new JPDFiumException("FPDFPage_CountObjects failed", t);
        }
        if (count < 0) {
            throw new JPDFiumException("FPDFPage_CountObjects returned " + count);
        }
        for (int i = 0; i < count; i++) {
            MemorySegment obj;
            try {
                obj = (MemorySegment) PageEditBindings.FPDFPage_GetObject.invokeExact(rawPage, i);
            } catch (Throwable t) {
                throw new JPDFiumException("FPDFPage_GetObject failed at index " + i, t);
            }
            if (obj == null || obj.equals(MemorySegment.NULL)) {
                throw new JPDFiumException("FPDFPage_GetObject returned NULL at index " + i);
            }
            if (objectHasTransparencyStrict(obj, 0)) return true;
        }
        return false;
    }

    private static boolean objectHasTransparencyStrict(MemorySegment obj, int depth) {
        if (depth > 64) {
            throw new JPDFiumException("form XObject nesting exceeds 64 levels");
        }
        int transparent;
        try {
            transparent = (int) PageEditBindings.FPDFPageObj_HasTransparency.invokeExact(obj);
        } catch (Throwable t) {
            throw new JPDFiumException("FPDFPageObj_HasTransparency failed", t);
        }
        if (transparent != 0) return true;

        int type;
        try {
            type = (int) PageEditBindings.FPDFPageObj_GetType.invokeExact(obj);
        } catch (Throwable t) {
            throw new JPDFiumException("FPDFPageObj_GetType failed", t);
        }
        if (type != 5) return false;
        if (!PageEditBindings.formTraversalAvailable()) {
            throw new JPDFiumException(
                    "form XObject transparency is unverifiable: required binding is unavailable");
        }
        int children;
        try {
            children = (int) PageEditBindings.FPDFFormObj_CountObjects.invokeExact(obj);
        } catch (Throwable t) {
            throw new JPDFiumException("FPDFFormObj_CountObjects failed", t);
        }
        if (children < 0) {
            throw new JPDFiumException("FPDFFormObj_CountObjects returned " + children);
        }
        for (int i = 0; i < children; i++) {
            MemorySegment child = PageEditBindings.formObject(obj, i);
            if (child == null || child.equals(MemorySegment.NULL)) {
                throw new JPDFiumException("FPDFFormObj_GetObject returned NULL at index " + i);
            }
            if (objectHasTransparencyStrict(child, depth + 1)) return true;
        }
        return false;
    }

    private static PageObject readObject(MemorySegment obj, int index, Scratch scratch) {
        int typeCode;
        try { typeCode = (int) PageEditBindings.FPDFPageObj_GetType.invokeExact(obj); }
        catch (Throwable t) { typeCode = 0; }
        PageObjectType type = PageObjectType.fromCode(typeCode);

        Rect bounds = getObjBounds(obj, scratch.bounds());
        float[] matrix = getObjMatrix(obj, scratch.matrix());

        boolean hasTransparency;
        try { hasTransparency = (int) PageEditBindings.FPDFPageObj_HasTransparency.invokeExact(obj) != 0; }
        catch (Throwable t) { hasTransparency = false; }

        int[] fill = getColor(PageEditBindings.FPDFPageObj_GetFillColor, obj, scratch.color());
        int[] stroke = getColor(PageEditBindings.FPDFPageObj_GetStrokeColor, obj, scratch.color());
        float strokeWidth = getStrokeWidth(obj, scratch.stroke());
        List<String> marks = getMarks(obj, scratch.mark());

        return new PageObject(index, type, bounds, matrix, hasTransparency,
                fill[0], fill[1], fill[2], fill[3],
                stroke[0], stroke[1], stroke[2], stroke[3],
                strokeWidth, marks, obj);
    }

    private static Rect getObjBounds(MemorySegment obj, MemorySegment boundsBuf) {
        try {
            MemorySegment l = boundsBuf.asSlice(0, ValueLayout.JAVA_FLOAT.byteSize());
            MemorySegment b = boundsBuf.asSlice(ValueLayout.JAVA_FLOAT.byteSize(), ValueLayout.JAVA_FLOAT.byteSize());
            MemorySegment r = boundsBuf.asSlice(2 * ValueLayout.JAVA_FLOAT.byteSize(), ValueLayout.JAVA_FLOAT.byteSize());
            MemorySegment t = boundsBuf.asSlice(3 * ValueLayout.JAVA_FLOAT.byteSize(), ValueLayout.JAVA_FLOAT.byteSize());
            int ok = (int) PageEditBindings.FPDFPageObj_GetBounds.invokeExact(obj, l, b, r, t);
            if (ok == 0) return new Rect(0, 0, 0, 0);
            float left = l.get(ValueLayout.JAVA_FLOAT, 0);
            float bottom = b.get(ValueLayout.JAVA_FLOAT, 0);
            float right = r.get(ValueLayout.JAVA_FLOAT, 0);
            float top = t.get(ValueLayout.JAVA_FLOAT, 0);
            return new Rect(left, bottom, right - left, top - bottom);
        } catch (Throwable e) { return new Rect(0, 0, 0, 0); }
    }

    private static float[] getObjMatrix(MemorySegment obj, MemorySegment mat) {
        try {
            int ok = (int) PageEditBindings.FPDFPageObj_GetMatrix.invokeExact(obj, mat);
            if (ok == 0) return new float[]{1, 0, 0, 1, 0, 0};
            return new float[]{
                mat.get(ValueLayout.JAVA_FLOAT, 0),
                mat.get(ValueLayout.JAVA_FLOAT, 4),
                mat.get(ValueLayout.JAVA_FLOAT, 8),
                mat.get(ValueLayout.JAVA_FLOAT, 12),
                mat.get(ValueLayout.JAVA_FLOAT, 16),
                mat.get(ValueLayout.JAVA_FLOAT, 20)
            };
        } catch (Throwable t) { return new float[]{1, 0, 0, 1, 0, 0}; }
    }

    private static int[] getColor(MethodHandle mh, MemorySegment obj, MemorySegment colorBuf) {
        try {
            MemorySegment r = colorBuf.asSlice(0, ValueLayout.JAVA_INT.byteSize());
            MemorySegment g = colorBuf.asSlice(ValueLayout.JAVA_INT.byteSize(), ValueLayout.JAVA_INT.byteSize());
            MemorySegment b = colorBuf.asSlice(2 * ValueLayout.JAVA_INT.byteSize(), ValueLayout.JAVA_INT.byteSize());
            MemorySegment a = colorBuf.asSlice(3 * ValueLayout.JAVA_INT.byteSize(), ValueLayout.JAVA_INT.byteSize());
            int ok = (int) mh.invokeExact(obj, r, g, b, a);
            if (ok == 0) return new int[]{0, 0, 0, 0};
            return new int[]{
                r.get(ValueLayout.JAVA_INT, 0),
                g.get(ValueLayout.JAVA_INT, 0),
                b.get(ValueLayout.JAVA_INT, 0),
                a.get(ValueLayout.JAVA_INT, 0)
            };
        } catch (Throwable t) { return new int[]{0, 0, 0, 0}; }
    }

    private static float getStrokeWidth(MemorySegment obj, MemorySegment strokeBuf) {
        try {
            int ok = (int) PageEditBindings.FPDFPageObj_GetStrokeWidth.invokeExact(obj, strokeBuf);
            return ok == 0 ? 0f : strokeBuf.get(ValueLayout.JAVA_FLOAT, 0);
        } catch (Throwable t) { return 0f; }
    }

    private static List<String> getMarks(MemorySegment obj, MemorySegment markBuf) {
        int markCount;
        try { markCount = (int) PageEditBindings.FPDFPageObj_CountMarks.invokeExact(obj); }
        catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return Collections.emptyList();
        }

        List<String> marks = new ArrayList<>(markCount);
        for (int i = 0; i < markCount; i++) {
            try {
                MemorySegment mark = (MemorySegment) PageEditBindings.FPDFPageObj_GetMark.invokeExact(obj, i);
                if (mark.equals(MemorySegment.NULL)) continue;
                int ok = (int) PageEditBindings.FPDFPageObjMark_GetName.invokeExact(
                        mark, markBuf, MARK_BUFFER_BYTES);
                if (ok != 0) {
                    marks.add(FfmHelper.fromByteString(markBuf, MARK_BUFFER_BYTES));
                }
            } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
        }
        return marks;
    }
}
