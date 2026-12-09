package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.model.Rect;
import stirling.software.jpdfium.panama.AnnotationBindings;
import stirling.software.jpdfium.panama.EmbedPdfAnnotationBindings;
import stirling.software.jpdfium.panama.FfmHelper;

import stirling.software.jpdfium.exception.JPDFiumException;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.net.URI;
import java.util.Locale;
import java.util.Set;

/**
 * Builder for creating annotations on PDF pages.
 *
 * <p>Supports highlight, underline, strikeout, ink, square, circle, free text,
 * line, stamp, link, and redact annotations with color, border, opacity,
 * rotation, overlay text, and content control.
 *
 * <p>EmbedPDF properties (opacity, rotation, overlay text, border style,
 * appearance generation) are applied when set.
 */
public final class PdfAnnotationBuilder {

    private final MemorySegment rawPage;
    private AnnotationType type = AnnotationType.HIGHLIGHT;
    private Rect rect;
    private int r = 255;
    private int g = 255;
    private int b;
    private int a = 255;
    private String contents;
    private String uri;
    private float borderWidth = 1f;

    // EmbedPDF annotation properties
    private int opacity = -1;              // -1 = not set
    private float rotation = Float.NaN;    // NaN = not set
    private String overlayText;            // for REDACT annotations
    private int borderStyle = -1;          // -1 = not set
    private int textAlignment = -1;        // -1 = not set
    private int icon = -1;                 // -1 = not set
    private boolean generateAppearance;    // auto-generate AP after build

    private PdfAnnotationBuilder(MemorySegment rawPage) {
        this.rawPage = rawPage;
    }

    public static PdfAnnotationBuilder on(MemorySegment rawPage) {
        return new PdfAnnotationBuilder(rawPage);
    }

    public PdfAnnotationBuilder type(AnnotationType type) {
        this.type = type;
        return this;
    }
    public PdfAnnotationBuilder rect(Rect rect) {
        this.rect = rect;
        return this;
    }
    public PdfAnnotationBuilder rect(float x, float y, float w, float h) {
        this.rect = new Rect(x, y, w, h);
        return this;
    }
    public PdfAnnotationBuilder color(int r, int g, int b) {
        this.r = r;
        this.g = g;
        this.b = b;
        return this;
    }
    public PdfAnnotationBuilder color(int r, int g, int b, int a) {
        this.r = r;
        this.g = g;
        this.b = b;
        this.a = a;
        return this;
    }
    public PdfAnnotationBuilder contents(String text) {
        this.contents = text;
        return this;
    }
    /**
     * Set the link target. Only {@code http}, {@code https}, {@code mailto}, {@code tel}, and
     * scheme-less relative links are allowed, so a generated PDF cannot carry a script or custom
     * handler action.
     */
    public PdfAnnotationBuilder uri(String uri) {
        this.uri = validateUri(uri);
        return this;
    }
    public PdfAnnotationBuilder borderWidth(float w) {
        this.borderWidth = w;
        return this;
    }

    /**
     * Set annotation opacity (0 = transparent, 255 = opaque).
     */
    public PdfAnnotationBuilder opacity(int opacity) {
        this.opacity = opacity;
        return this;
    }

    /**
     * Set annotation rotation in degrees.
     */
    public PdfAnnotationBuilder rotation(float degrees) {
        this.rotation = degrees;
        return this;
    }

    /**
     * Set overlay text for REDACT annotations.
     */
    public PdfAnnotationBuilder overlayText(String text) {
        this.overlayText = text;
        return this;
    }

    /**
     * Set border style (0=unknown, 1=solid, 2=dashed, 3=beveled, 4=inset, 5=underline, 6=cloudy).
     */
    public PdfAnnotationBuilder borderStyle(int style) {
        this.borderStyle = style;
        return this;
    }

    /**
     * Set text alignment for FreeText annotations (0=left, 1=center, 2=right).
     */
    public PdfAnnotationBuilder textAlignment(int alignment) {
        this.textAlignment = alignment;
        return this;
    }

    /**
     * Set annotation icon (for Text, FileAttachment, Sound, Stamp annotations).
     */
    public PdfAnnotationBuilder icon(int icon) {
        this.icon = icon;
        return this;
    }

    /**
     * Auto-generate the appearance stream after building.
     */
    public PdfAnnotationBuilder generateAppearance() {
        this.generateAppearance = true;
        return this;
    }

    /**
     * Consumes a native int result without changing the call into a void
     * {@code invokeExact} descriptor. Signature-polymorphic calls must keep the
     * exact return type declared by their {@code MethodHandle}.
     */
    private static void consume(int value) {
        if (value == Integer.MIN_VALUE) {
            throw new IllegalStateException("unexpected native return value");
        }
    }

    /**
     * Build and add the annotation to the page.
     *
     * @return the index of the new annotation
     */
    public int build() {
        if (rect == null) throw new IllegalStateException("rect is required");
        if (AnnotationBindings.FPDFPage_CreateAnnot == null) {
            if (NativeRuntime.isFull()) {
                throw new JPDFiumException(
                        "FPDFPage_CreateAnnot is not available in this native build");
            }
            return 0;  // stub bridge keeps its historical no-op contract
        }

        MemorySegment annot;
        try {
            annot = (MemorySegment) AnnotationBindings.FPDFPage_CreateAnnot.invokeExact(rawPage, type.code());
        } catch (Throwable t) { throw new JPDFiumException("Failed to create annotation", t); }

        if (annot.equals(MemorySegment.NULL)) {
            throw new JPDFiumException("FPDFPage_CreateAnnot returned null for type " + type);
        }

        try {
            try (Arena arena = Arena.ofConfined()) {
                MemorySegment rectSeg = arena.allocate(AnnotationBindings.FS_RECTF_LAYOUT);
                rectSeg.set(ValueLayout.JAVA_FLOAT, 0, rect.x());
                rectSeg.set(ValueLayout.JAVA_FLOAT, 4, rect.y() + rect.height());
                rectSeg.set(ValueLayout.JAVA_FLOAT, 8, rect.x() + rect.width());
                rectSeg.set(ValueLayout.JAVA_FLOAT, 12, rect.y());
                try {
                    // Non-fatal: markup annotations (highlight/underline/etc.) may derive rect
                    // from quad points in some PDFium builds; annotation still persists.
                    consume((int) AnnotationBindings.FPDFAnnot_SetRect.invokeExact(annot, rectSeg));
                } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
            }

            try {
                consume((int) AnnotationBindings.FPDFAnnot_SetColor.invokeExact(annot, 0, r, g, b, a));
            } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }

            if (contents != null) {
                try (Arena arena = Arena.ofConfined()) {
                    MemorySegment key = arena.allocateFrom(AnnotationKeys.CONTENTS);
                    MemorySegment value = FfmHelper.toWideString(arena, contents);
                    consume((int) AnnotationBindings.FPDFAnnot_SetStringValue.invokeExact(annot, key, value));
                } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
            }

            try {
                consume((int) AnnotationBindings.FPDFAnnot_SetBorder.invokeExact(annot, 0f, 0f, borderWidth));
            } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }

            if (uri != null) {
                try (Arena arena = Arena.ofConfined()) {
                    MemorySegment uriSeg = arena.allocateFrom(uri);
                    consume((int) AnnotationBindings.FPDFAnnot_SetURI.invokeExact(annot, uriSeg));
                } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
            }

            if (type == AnnotationType.HIGHLIGHT || type == AnnotationType.UNDERLINE
                    || type == AnnotationType.STRIKEOUT || type == AnnotationType.SQUIGGLY) {
                try (Arena arena = Arena.ofConfined()) {
                    MemorySegment qp = arena.allocate(AnnotationBindings.FS_QUADPOINTSF_LAYOUT);
                    float left = rect.x();
                    float bottom = rect.y();
                    float right = rect.x() + rect.width();
                    float top = rect.y() + rect.height();
                    qp.set(ValueLayout.JAVA_FLOAT, 0, left);
                    qp.set(ValueLayout.JAVA_FLOAT, 4, top);
                    qp.set(ValueLayout.JAVA_FLOAT, 8, right);
                    qp.set(ValueLayout.JAVA_FLOAT, 12, top);
                    qp.set(ValueLayout.JAVA_FLOAT, 16, left);
                    qp.set(ValueLayout.JAVA_FLOAT, 20, bottom);
                    qp.set(ValueLayout.JAVA_FLOAT, 24, right);
                    qp.set(ValueLayout.JAVA_FLOAT, 28, bottom);
                    consume((int) AnnotationBindings.FPDFAnnot_AppendAttachmentPoints.invokeExact(annot, qp));
                } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
            }

            if (opacity >= 0) {
                try {
                    float opacityNorm = Math.clamp(opacity, 0, 255) / 255.0f;
                    if ((int) EmbedPdfAnnotationBindings.EPDFAnnot_SetOpacity.invokeExact(annot, opacityNorm) == 0) {
                        NativeRuntime.rethrowFatal(new JPDFiumException("EPDFAnnot_SetOpacity failed"));
                    }
                } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
            }
            if (!Float.isNaN(rotation)) {
                try {
                    consume((int) EmbedPdfAnnotationBindings.EPDFAnnot_SetRotate.invokeExact(annot, rotation));
                } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
            }
            if (overlayText != null && type == AnnotationType.REDACT) {
                try (Arena arena = Arena.ofConfined()) {
                    MemorySegment textSeg = FfmHelper.toWideString(arena, overlayText);
                    consume((int) EmbedPdfAnnotationBindings.EPDFAnnot_SetOverlayText.invokeExact(annot, textSeg));
                } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
            }
            if (borderStyle >= 0) {
                try {
                    consume((int) EmbedPdfAnnotationBindings.EPDFAnnot_SetBorderStyle.invokeExact(annot, borderStyle, borderWidth));
                } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
            }
            if (textAlignment >= 0) {
                try {
                    consume((int) EmbedPdfAnnotationBindings.EPDFAnnot_SetTextAlignment.invokeExact(annot, textAlignment));
                } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
            }
            if (icon >= 0) {
                try {
                    consume((int) EmbedPdfAnnotationBindings.EPDFAnnot_SetIcon.invokeExact(annot, icon));
                } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
            }
            if (generateAppearance) {
                try {
                    consume((int) EmbedPdfAnnotationBindings.EPDFAnnot_GenerateAppearance.invokeExact(annot));
                } catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
            }

            try {
                return (int) AnnotationBindings.FPDFPage_GetAnnotIndex.invokeExact(rawPage, annot);
            } catch (Throwable t) {
                NativeRuntime.rethrowFatal(t);
                return -1;
            }
        } finally {
            try { AnnotationBindings.FPDFPage_CloseAnnot.invokeExact(annot); }
            catch (Throwable t) { NativeRuntime.rethrowFatal(t); }
        }
    }

    private static final Set<String> ALLOWED_URI_SCHEMES =
            Set.of("http", "https", "mailto", "tel");

    private static String validateUri(String uri) {
        if (uri == null) return null;
        final URI parsed;
        try {
            parsed = URI.create(uri);
        } catch (IllegalArgumentException e) {
            throw new IllegalArgumentException("Invalid annotation URI: " + uri, e);
        }
        final String scheme = parsed.getScheme();
        if (scheme != null) {
            final String lower = scheme.toLowerCase(Locale.ROOT);
            if (!ALLOWED_URI_SCHEMES.contains(lower)) {
                throw new IllegalArgumentException("Annotation URI scheme is not allowed: " + scheme);
            }
        }
        return uri;
    }
}
