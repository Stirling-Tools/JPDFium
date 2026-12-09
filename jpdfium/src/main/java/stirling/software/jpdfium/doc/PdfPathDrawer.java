package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.panama.PageEditBindings;
import stirling.software.jpdfium.exception.JPDFiumException;

import java.lang.foreign.MemorySegment;

/**
 * Draw vector paths on PDF pages using PDFium's path object API.
 *
 * <p>Supports moveTo, lineTo, bezierTo, close, and rectangle primitives
 * with fill/stroke colors and line style configuration.
 */
public final class PdfPathDrawer {

    private final MemorySegment rawPage;
    private MemorySegment currentPath;

    // Draw mode flags
    private static final int FPDF_FILLMODE_NONE = 0;
    private static final int FPDF_FILLMODE_ALTERNATE = 1;
    private static final int FPDF_FILLMODE_WINDING = 2;

    private int fillR;
    private int fillG;
    private int fillB;
    private int fillA = 255;
    private int strokeR;
    private int strokeG;
    private int strokeB;
    private int strokeA = 255;
    private float widthValue = 1f;
    private int fillMode = FPDF_FILLMODE_NONE;
    private boolean isStroked = true;
    private int capStyle;
    private int joinStyle;

    private PdfPathDrawer(MemorySegment rawPage) {
        this.rawPage = rawPage;
    }

    /** @deprecated the document handle is unused; use {@link #on(MemorySegment)}. */
    @Deprecated(since = "1.3.3", forRemoval = true)
    @SuppressWarnings("unused")
    public static PdfPathDrawer on(MemorySegment rawDoc, MemorySegment rawPage) {
        return on(rawPage);
    }

    public static PdfPathDrawer on(MemorySegment rawPage) {
        return new PdfPathDrawer(rawPage);
    }

    public PdfPathDrawer fillColor(int r, int g, int b, int a) {
        this.fillR = r;
        this.fillG = g;
        this.fillB = b;
        this.fillA = a;
        return this;
    }

    public PdfPathDrawer fillColor(int r, int g, int b) {
        return fillColor(r, g, b, 255);
    }

    public PdfPathDrawer strokeColor(int r, int g, int b, int a) {
        this.strokeR = r;
        this.strokeG = g;
        this.strokeB = b;
        this.strokeA = a;
        return this;
    }

    public PdfPathDrawer strokeColor(int r, int g, int b) {
        return strokeColor(r, g, b, 255);
    }

    public PdfPathDrawer strokeWidth(float w) {
        this.widthValue = w;
        return this;
    }
    public PdfPathDrawer fillNone() {
        this.fillMode = FPDF_FILLMODE_NONE;
        return this;
    }
    public PdfPathDrawer fillAlternate() {
        this.fillMode = FPDF_FILLMODE_ALTERNATE;
        return this;
    }
    public PdfPathDrawer fillWinding() {
        this.fillMode = FPDF_FILLMODE_WINDING;
        return this;
    }
    public PdfPathDrawer stroke(boolean s) {
        this.isStroked = s;
        return this;
    }
    public PdfPathDrawer lineCap(int cap) {
        this.capStyle = cap;
        return this;
    }
    public PdfPathDrawer lineJoin(int join) {
        this.joinStyle = join;
        return this;
    }

    /**
     * Begin a new path at the given point.
     */
    public PdfPathDrawer beginPath(float x, float y) {
        try {
            currentPath = (MemorySegment) PageEditBindings.FPDFPageObj_CreateNewPath.invokeExact(x, y);
        } catch (Throwable t) { throw new JPDFiumException("Failed to create path", t); }
        return this;
    }

    /**
     * Draw a filled/stroked rectangle.
     */
    public PdfPathDrawer rect(float x, float y, float w, float h) {
        try {
            currentPath = (MemorySegment) PageEditBindings.FPDFPageObj_CreateNewRect.invokeExact(x, y, w, h);
        } catch (Throwable t) { throw new JPDFiumException("Failed to create rect", t); }
        return this;
    }

    public PdfPathDrawer moveTo(float x, float y) {
        ensurePath();
        try {
            int ok = (int) PageEditBindings.FPDFPath_MoveTo.invokeExact(currentPath, x, y);
            if (ok == 0) {
                throw new JPDFiumException("FPDFPath_MoveTo failed");
            }
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        return this;
    }

    public PdfPathDrawer lineTo(float x, float y) {
        ensurePath();
        try {
            int ok = (int) PageEditBindings.FPDFPath_LineTo.invokeExact(currentPath, x, y);
            if (ok == 0) {
                throw new JPDFiumException("FPDFPath_LineTo failed");
            }
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        return this;
    }

    public PdfPathDrawer bezierTo(float x1, float y1, float x2, float y2, float x3, float y3) {
        ensurePath();
        try {
            int ok = (int) PageEditBindings.FPDFPath_BezierTo.invokeExact(currentPath, x1, y1, x2, y2, x3, y3);
            if (ok == 0) {
                throw new JPDFiumException("FPDFPath_BezierTo failed");
            }
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        return this;
    }

    public PdfPathDrawer closePath() {
        ensurePath();
        try {
            int ok = (int) PageEditBindings.FPDFPath_Close.invokeExact(currentPath);
            if (ok == 0) {
                throw new JPDFiumException("FPDFPath_Close failed");
            }
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        return this;
    }

    /**
     * Commit the current path to the page. Applies colors, stroke, and fill,
     * inserts the object, and generates updated page content.
     */
    public void commit() {
        ensurePath();
        try {
            requireOk((int) PageEditBindings.FPDFPageObj_SetFillColor.invokeExact(currentPath, fillR, fillG, fillB, fillA),
                    "FPDFPageObj_SetFillColor");
            requireOk((int) PageEditBindings.FPDFPageObj_SetStrokeColor.invokeExact(currentPath, strokeR, strokeG, strokeB, strokeA),
                    "FPDFPageObj_SetStrokeColor");
            requireOk((int) PageEditBindings.FPDFPageObj_SetStrokeWidth.invokeExact(currentPath, widthValue),
                    "FPDFPageObj_SetStrokeWidth");
            requireOk((int) PageEditBindings.FPDFPageObj_SetLineCap.invokeExact(currentPath, capStyle),
                    "FPDFPageObj_SetLineCap");
            requireOk((int) PageEditBindings.FPDFPageObj_SetLineJoin.invokeExact(currentPath, joinStyle),
                    "FPDFPageObj_SetLineJoin");
            requireOk((int) PageEditBindings.FPDFPath_SetDrawMode.invokeExact(currentPath, fillMode, isStroked ? 1 : 0),
                    "FPDFPath_SetDrawMode");
            PageEditBindings.FPDFPage_InsertObject.invokeExact(rawPage, currentPath);
            requireOk((int) PageEditBindings.FPDFPage_GenerateContent.invokeExact(rawPage),
                    "FPDFPage_GenerateContent");
        } catch (Throwable t) { throw new JPDFiumException("Failed to commit path", t); }
        currentPath = null;
    }

    private static void requireOk(int ok, String what) {
        if (ok == 0) {
            throw new JPDFiumException(what + " failed");
        }
    }

    private void ensurePath() {
        if (currentPath == null || currentPath.equals(MemorySegment.NULL)) {
            throw new IllegalStateException("No active path. Call beginPath() or rect() first.");
        }
    }
}
