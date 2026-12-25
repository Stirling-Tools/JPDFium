package stirling.software.jpdfium.doc;

import static java.lang.foreign.ValueLayout.JAVA_BYTE;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.nio.ByteBuffer;
import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.exception.FormFillException;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.model.PageSize;
import stirling.software.jpdfium.model.RenderResult;
import stirling.software.jpdfium.panama.DocBindings;
import stirling.software.jpdfium.panama.FormFillBindings;
import stirling.software.jpdfium.panama.JpdfiumH;
import stirling.software.jpdfium.panama.JpdfiumLib;
import stirling.software.jpdfium.panama.PdfiumRuntime;
import stirling.software.jpdfium.panama.RenderBindings;

/**
 * Renders pages with their form widgets drawn on top.
 *
 * <p>{@link PdfPage#renderAt(int)} draws the page content and annotation appearance
 * streams, but widgets without an appearance stream (for example a form with
 * {@code /NeedAppearances true} that was never saved by a viewer) come out blank.
 * This renderer draws the page and then calls {@code FPDF_FFLDraw} with a form
 * fill environment, which builds and paints those widget appearances.
 *
 * <pre>{@code
 * try (var doc = PdfDocument.open(Path.of("form.pdf"))) {
 *     RenderResult page = PdfFormRenderer.renderPage(doc, 0, 150);
 * }
 * }</pre>
 */
public final class PdfFormRenderer {

    private PdfFormRenderer() {}

    /** Render flags: annotations plus RGBA byte order (matches PdfPage.renderInto). */
    private static final int RENDER_FLAGS =
            RenderBindings.FPDF_REVERSE_BYTE_ORDER | RenderBindings.FPDF_ANNOT;

    @FunctionalInterface
    private interface PageAction<T> {
        T run(PdfFormFiller.FormEnv env, PdfPage page);
    }

    /**
     * Render one page with its form widgets drawn on top, at the given DPI.
     *
     * <p>A valid render marks the document modified, disabling open-time signed-PDF
     * byte preservation on subsequent save or compress.
     *
     * @param document  open document
     * @param pageIndex zero-based page index
     * @param dpi       render resolution (150 = good quality, 300 = high quality)
     * @return the page as straight RGBA bytes plus its pixel dimensions
     * @throws FormFillException if the form environment or the widget draw fails
     */
    public static RenderResult renderPage(PdfDocument document, int pageIndex, int dpi) {
        if (dpi <= 0) {
            throw new IllegalArgumentException("dpi must be > 0, got " + dpi);
        }
        if (FormFillBindings.FPDF_FFLDraw == null) {
            throw new FormFillException("FPDF_FFLDraw is not available in this native build");
        }
        // The form environment and page must stay on one thread for the whole
        // open/render/draw/teardown sequence: PDFium form state is process-wide.
        return PdfiumRuntime.execute(() -> withFormPage(document, pageIndex, (env, page) -> {
            PageSize size = page.size();
            // Match PdfPage's native raster size, which floors the scaled
            // page dimensions. Rounding here produced a one-pixel mismatch.
            int width = Math.max(1, (int) Math.floor(size.width() * dpi / 72.0));
            int height = Math.max(1, (int) Math.floor(size.height() * dpi / 72.0));
            int stride = Math.multiplyExact(width, 4);
            long required = (long) stride * height;
            long maxPixels = JpdfiumLib.maxRenderPixels();
            if (maxPixels > 0 && (long) width * height > maxPixels) {
                throw new FormFillException("render size " + width + "x" + height
                        + " exceeds jpdfium.maxRenderPixels=" + maxPixels);
            }
            try (Arena arena = Arena.ofConfined()) {
                MemorySegment buffer = arena.allocate(required);
                renderInto(env, page.rawHandle(), buffer, width, height, false);
                return new RenderResult(width, height, buffer.toArray(JAVA_BYTE));
            }
        }));
    }

    /**
     * Render one page with its form widgets drawn on top into a caller-provided
     * native RGBA buffer, dimensions and stride {@code width * 4}.
     *
     * <p>The target must be a writable native segment accessible on the calling
     * thread with at least {@code width * height * 4} bytes. The requested region
     * is zeroed before drawing, so reused buffers cannot retain pixels from an
     * earlier render. Rendering into a reusable direct buffer avoids the
     * per-page native allocation and native-to-heap copy performed by
     * {@link #renderPage}.
     *
     * <p>A valid render marks the document modified, disabling open-time signed-PDF
     * byte preservation on subsequent save or compress.
     *
     * @param document  open document
     * @param pageIndex zero-based page index
     * @param target    pre-allocated native RGBA target
     * @param width     render width in pixels
     * @param height    render height in pixels
     * @throws FormFillException        if the form environment or the widget draw fails
     * @throws IllegalArgumentException if a target or dimension is invalid
     * @throws IllegalStateException    if the target scope is closed or inaccessible on this thread
     * @throws JPDFiumException         if the render exceeds {@code jpdfium.maxRenderPixels}
     */
    public static void renderPageInto(PdfDocument document, int pageIndex, MemorySegment target,
                                      int width, int height) {
        if (document == null) {
            throw new IllegalArgumentException("document must not be null");
        }
        if (target == null) {
            throw new IllegalArgumentException("target must not be null");
        }
        if (width <= 0 || height <= 0) {
            throw new IllegalArgumentException("width and height must be > 0");
        }
        if (FormFillBindings.FPDF_FFLDraw == null) {
            throw new FormFillException("FPDF_FFLDraw is not available in this native build");
        }
        JpdfiumLib.checkRenderIntoArgs(target, width, height);
        PdfiumRuntime.execute(() -> {
            withFormPage(document, pageIndex, (env, page) -> {
                renderInto(env, page.rawHandle(), target, width, height, true);
                return null;
            });
        });
    }

    /**
     * Render one page with its form widgets drawn on top into a direct
     * {@link ByteBuffer} whose remaining bytes from its current position hold
     * the RGBA pixels. The requested region is zeroed before drawing, so reused
     * buffers cannot retain pixels from an earlier render.
     *
     * <p>A valid render marks the document modified, disabling open-time signed-PDF
     * byte preservation on subsequent save or compress.
     *
     * @param document  open document
     * @param pageIndex zero-based page index
     * @param target    pre-allocated direct byte buffer
     * @param width     render width in pixels
     * @param height    render height in pixels
     * @throws FormFillException        if the form environment or the widget draw fails
     * @throws IllegalArgumentException if the target is not direct or a dimension is invalid
     * @throws JPDFiumException         if the render exceeds {@code jpdfium.maxRenderPixels}
     */
    public static void renderPageInto(PdfDocument document, int pageIndex, ByteBuffer target,
                                      int width, int height) {
        if (target == null) {
            throw new IllegalArgumentException("target must not be null");
        }
        if (!target.isDirect()) {
            throw new IllegalArgumentException("target must be a direct ByteBuffer");
        }
        renderPageInto(document, pageIndex, MemorySegment.ofBuffer(target), width, height);
    }

    @SuppressWarnings("PMD.UseTryWithResources")
    private static <T> T withFormPage(PdfDocument document, int pageIndex,
                                      PageAction<T> action) {
        // Open the page before taking the mutation-tracked document handle: an
        // invalid page index must fail without marking the document modified.
        try (PdfPage page = document.page(pageIndex)) {
            MemorySegment rawDoc = document.rawHandle();
            PdfFormFiller.FormEnv env = PdfFormFiller.initFormEnvironment(rawDoc);
            try {
                return action.run(env, page);
            } finally {
                try {
                    DocBindings.FPDFDOC_ExitFormFillEnvironment.invokeExact(env.formHandle());
                } catch (Throwable ignored) {
                    // never mask a render failure while tearing the environment down
                }
                env.arena().close();
            }
        }
    }

    private static void renderInto(PdfFormFiller.FormEnv env, MemorySegment rawPage,
                                   MemorySegment target, int width, int height,
                                   boolean clearTarget) {
        // Validate the requested geometry before drawing: a rejected render
        // must not invoke the form page lifecycle hooks.
        JpdfiumLib.checkRenderIntoArgs(target, width, height);
        try {
            FormFillBindings.FORM_OnAfterLoadPage.invokeExact(rawPage, env.formHandle());
        } catch (Throwable t) {
            throw new FormFillException("FORM_OnAfterLoadPage failed", t);
        }
        try {
            if (clearTarget) {
                // Zero only the requested region: unpainted pixels must not
                // retain bytes from an earlier document rendered into the target.
                long required = (long) width * height * 4L;
                target.asSlice(0, required).fill((byte) 0);
            }
            // Page + FFLDraw centralized in the bridge: Skia-aware bitmap
            // format, matrix rendering, unpremultiply, and
            // FPDF_REVERSE_BYTE_ORDER handling all live in one place.
            int rc = JpdfiumH.jpdfium_render_page_form_into(
                    rawPage, env.formHandle(), target, target.byteSize(), width, height,
                    width * 4, RENDER_FLAGS);
            if (rc != 0) {
                throw new FormFillException(
                        "jpdfium_render_page_form_into failed (rc=" + rc + ")");
            }
        } catch (FormFillException fe) {
            throw fe;
        } catch (Throwable t) {
            throw new FormFillException("FPDF form render failed", t);
        } finally {
            try {
                FormFillBindings.FORM_OnBeforeClosePage.invokeExact(rawPage, env.formHandle());
            } catch (Throwable ignored) {
                // teardown must not mask a render failure
            }
        }
    }
}
