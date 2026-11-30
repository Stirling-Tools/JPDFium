package stirling.software.jpdfium.doc;

import org.junit.jupiter.api.BeforeAll;
import org.junit.jupiter.api.Test;
import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.panama.NativeLoader;
import stirling.software.jpdfium.panama.NativeRuntime;

import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;
import java.util.Optional;

import static org.junit.jupiter.api.Assertions.assertDoesNotThrow;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

/**
 * Tests for PdfLayers (Optional Content Groups / OCG management).
 */
class PdfLayersTest {

    @BeforeAll
    static void loadNative() {
        NativeLoader.ensureLoaded();
    }

    @Test
    void listLayersOnPdfWithoutOCGs() throws Exception {
        Path input = loadResource("/pdfs/general/minimal.pdf");
        try (PdfDocument doc = PdfDocument.open(input)) {
            List<PdfLayers.Layer> layers = PdfLayers.list(doc);

            assertNotNull(layers);
            assertTrue(layers.isEmpty(), "Minimal PDF should have no layers");
        } finally {
            Files.deleteIfExists(input);
        }
    }

    @Test
    void findLayerReturnsEmptyWhenAbsent() throws Exception {
        Path input = loadResource("/pdfs/general/minimal.pdf");
        try (PdfDocument doc = PdfDocument.open(input)) {
            Optional<PdfLayers.Layer> layer = PdfLayers.find(doc, "NonExistent");
            assertTrue(layer.isEmpty(), "Should not find nonexistent layer");
        } finally {
            Files.deleteIfExists(input);
        }
    }

    @Test
    void setAllVisibleDoesNotThrowOnEmptyDocument() throws Exception {
        Path input = loadResource("/pdfs/general/minimal.pdf");
        try (PdfDocument doc = PdfDocument.open(input)) {
            assertDoesNotThrow(() -> PdfLayers.setAllVisible(doc, false));
            assertDoesNotThrow(() -> PdfLayers.setAllVisible(doc, true));
        } finally {
            Files.deleteIfExists(input);
        }
    }

    @Test
    void flattenAllLayersOnDocumentWithoutLayers() throws Exception {
        Path input = loadResource("/pdfs/general/minimal.pdf");
        try (PdfDocument doc = PdfDocument.open(input)) {
            int flattened = PdfLayers.flattenAllLayers(doc);
            assertEquals(0, flattened, "Flattening document with no layers should return 0");
        } finally {
            Files.deleteIfExists(input);
        }
    }

    @Test
    void createLayerOnMinimalPdf() throws Exception {
        assumeTrue(NativeRuntime.isFull(), "layer creation requires full PDFium");
        Path input = loadResource("/pdfs/general/minimal.pdf");
        try (PdfDocument doc = PdfDocument.open(input)) {
            PdfLayers.createLayer(doc, "TestLayer", true);
            PdfLayers.createLayer(doc, "HiddenLayer", false);

            List<PdfLayers.Layer> layers = PdfLayers.list(doc);
            assertTrue(layers.stream().anyMatch(layer -> "TestLayer".equals(layer.name())));
            Optional<PdfLayers.Layer> found = PdfLayers.find(doc, "TestLayer");
            assertEquals("TestLayer", found.orElseThrow().name());
            assertTrue(found.orElseThrow().visible(), "default-visible layer must report visible");
            assertFalse(PdfLayers.find(doc, "HiddenLayer").orElseThrow().visible(),
                    "default-hidden layer must report hidden");
        } finally {
            Files.deleteIfExists(input);
        }
    }

    @Test
    void setVisibleOnNonExistentLayerDoesNotThrow() throws Exception {
        Path input = loadResource("/pdfs/general/minimal.pdf");
        try (PdfDocument doc = PdfDocument.open(input)) {
            // Setting visibility on a layer that doesn't exist should be a no-op
            assertDoesNotThrow(() -> PdfLayers.setVisible(doc, "Ghost", false));
        } finally {
            Files.deleteIfExists(input);
        }
    }

    @Test
    void deleteLayerOnNonExistentDoesNotThrow() throws Exception {
        Path input = loadResource("/pdfs/general/minimal.pdf");
        try (PdfDocument doc = PdfDocument.open(input)) {
            assertDoesNotThrow(() -> PdfLayers.deleteLayer(doc, "Ghost"));
        } finally {
            Files.deleteIfExists(input);
        }
    }

    private Path loadResource(String resourcePath) throws Exception {
        try (InputStream is = getClass().getResourceAsStream(resourcePath)) {
            assertNotNull(is, resourcePath + " not found in test resources");
            Path tmp = Files.createTempFile("layers-test-", ".pdf");
            Files.write(tmp, is.readAllBytes());
            return tmp;
        }
    }
}
