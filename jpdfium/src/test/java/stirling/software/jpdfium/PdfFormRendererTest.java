package stirling.software.jpdfium;

import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.nio.ByteBuffer;
import java.nio.file.Path;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;
import stirling.software.jpdfium.doc.PdfFormRenderer;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.model.RenderResult;

/**
 * Form widget rendering: {@link PdfFormRenderer} must draw the page and its
 * widgets through a form fill environment without failing.
 *
 * <p>Integration-gated: requires the real PDFium native (the stub has no form
 * environment).
 */
@EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
class PdfFormRendererTest {

    private static Path resource(String name) throws Exception {
        var url = PdfFormRendererTest.class.getResource("/pdfs/general/" + name);
        assertNotNull(url, name + " test resource missing");
        return Path.of(url.toURI());
    }

    @Test
    void rendersFormWidgetsOnTopOfThePage() throws Exception {
        try (PdfDocument doc = PdfDocument.open(resource("all_form_fields.pdf"))) {
            RenderResult plain;
            try (PdfPage page = doc.page(0)) {
                plain = page.renderAt(96);
            }
            RenderResult withWidgets = PdfFormRenderer.renderPage(doc, 0, 96);

            assertEquals(plain.width(), withWidgets.width(), "widget draw must not resize the page");
            assertEquals(plain.height(), withWidgets.height());
            assertEquals((long) withWidgets.width() * withWidgets.height() * 4,
                    withWidgets.rgba().length, "RGBA buffer size");
            assertTrue(withWidgets.rgba().length > 0);
        }
    }

    @Test
    void rendersIntoCallerProvidedBuffer() throws Exception {
        try (PdfDocument doc = PdfDocument.open(resource("all_form_fields.pdf"))) {
            RenderResult expected = PdfFormRenderer.renderPage(doc, 0, 96);
            long required = (long) expected.width() * expected.height() * 4;
            try (Arena arena = Arena.ofConfined()) {
                MemorySegment target = arena.allocate(required);
                PdfFormRenderer.renderPageInto(doc, 0, target, expected.width(), expected.height());
                assertArrayEquals(expected.rgba(), target.toArray(JAVA_BYTE),
                        "renderPageInto must match renderPage pixels");
            }
            ByteBuffer direct = ByteBuffer.allocateDirect((int) required);
            PdfFormRenderer.renderPageInto(doc, 0, direct, expected.width(), expected.height());
            byte[] fromDirect = new byte[(int) required];
            direct.get(0, fromDirect);
            assertArrayEquals(expected.rgba(), fromDirect,
                    "direct ByteBuffer renderPageInto must match renderPage pixels");
        }
    }

    @Test
    void renderPageIntoClearsPrefilledTargets() throws Exception {
        try (PdfDocument doc = PdfDocument.open(resource("all_form_fields.pdf"))) {
            RenderResult expected = PdfFormRenderer.renderPage(doc, 0, 96);
            long required = (long) expected.width() * expected.height() * 4;
            try (Arena arena = Arena.ofConfined()) {
                MemorySegment target = arena.allocate(required);
                target.fill((byte) 0xFF);
                PdfFormRenderer.renderPageInto(doc, 0, target, expected.width(), expected.height());
                assertArrayEquals(expected.rgba(), target.toArray(JAVA_BYTE),
                        "prefilled segment must match renderPage after clearing");
            }
            ByteBuffer direct = ByteBuffer.allocateDirect((int) required);
            for (long i = 0; i < required; i++) {
                direct.put((int) i, (byte) 0xFF);
            }
            PdfFormRenderer.renderPageInto(doc, 0, direct, expected.width(), expected.height());
            byte[] fromDirect = new byte[(int) required];
            direct.get(0, fromDirect);
            assertArrayEquals(expected.rgba(), fromDirect,
                    "prefilled direct ByteBuffer must match renderPage after clearing");
        }
    }

    @Test
    void renderPageIntoHonorsPixelBudget() throws Exception {
        String previous = System.getProperty("jpdfium.maxRenderPixels");
        System.setProperty("jpdfium.maxRenderPixels", "1");
        try (PdfDocument doc = PdfDocument.open(resource("all_form_fields.pdf"));
             Arena arena = Arena.ofConfined()) {
            MemorySegment target = arena.allocate(16);
            JPDFiumException e = assertThrows(JPDFiumException.class,
                    () -> PdfFormRenderer.renderPageInto(doc, 0, target, 2, 2));
            assertTrue(e.getMessage().contains("jpdfium.maxRenderPixels"),
                    "message must name the configured bound: " + e.getMessage());
            ByteBuffer direct = ByteBuffer.allocateDirect(16);
            assertThrows(JPDFiumException.class,
                    () -> PdfFormRenderer.renderPageInto(doc, 0, direct, 2, 2));
        } finally {
            if (previous == null) {
                System.clearProperty("jpdfium.maxRenderPixels");
            } else {
                System.setProperty("jpdfium.maxRenderPixels", previous);
            }
        }
    }

    @Test
    void invalidPageIndexDoesNotMarkDocumentModified() throws Exception {
        try (PdfDocument doc = PdfDocument.open(resource("all_form_fields.pdf"));
             Arena arena = Arena.ofConfined()) {
            MemorySegment target = arena.allocate(16);
            assertThrows(JPDFiumException.class,
                    () -> PdfFormRenderer.renderPageInto(doc, 99, target, 2, 2));
            ByteBuffer direct = ByteBuffer.allocateDirect(16);
            assertThrows(JPDFiumException.class,
                    () -> PdfFormRenderer.renderPageInto(doc, 99, direct, 2, 2));
            assertFalse(doc.isContentModified(),
                    "a rejected page index must not mark the document as edited");
        }
    }

    @Test
    void renderPageIntoRejectsUnusableTargets() throws Exception {
        try (PdfDocument doc = PdfDocument.open(resource("all_form_fields.pdf"))) {
            RenderResult expected = PdfFormRenderer.renderPage(doc, 0, 96);
            long required = (long) expected.width() * expected.height() * 4;
            assertThrows(IllegalArgumentException.class,
                    () -> PdfFormRenderer.renderPageInto(
                            doc, 0, ByteBuffer.allocate((int) required),
                            expected.width(), expected.height()));
            try (Arena arena = Arena.ofConfined()) {
                MemorySegment tiny = arena.allocate(required - 1);
                assertThrows(IllegalArgumentException.class,
                        () -> PdfFormRenderer.renderPageInto(
                                doc, 0, tiny, expected.width(), expected.height()));
                MemorySegment readOnly = arena.allocate(required).asReadOnly();
                assertThrows(IllegalArgumentException.class,
                        () -> PdfFormRenderer.renderPageInto(
                                doc, 0, readOnly, expected.width(), expected.height()));
            }
            assertThrows(IllegalArgumentException.class,
                    () -> PdfFormRenderer.renderPageInto(
                            doc, 0, (MemorySegment) null, expected.width(), expected.height()));
            assertThrows(IllegalArgumentException.class,
                    () -> PdfFormRenderer.renderPageInto(
                            doc, 0, ByteBuffer.allocateDirect((int) required), 0, expected.height()));
        }
    }
}
