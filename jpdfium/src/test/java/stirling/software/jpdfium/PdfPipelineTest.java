package stirling.software.jpdfium;

import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;

import java.net.URL;
import java.nio.file.Path;
import java.util.concurrent.atomic.AtomicInteger;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

@EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
class PdfPipelineTest {

    private static Path minimalPdf() throws Exception {
        URL url = PdfPipelineTest.class.getResource("/pdfs/general/minimal.pdf");
        assertNotNull(url, "minimal.pdf test resource missing");
        return Path.of(url.toURI());
    }

    @Test
    void streamingFlushKeepsDocumentValid() throws Exception {
        // flushInterval=1 forces flushViaTempFile on every page; doc must survive.
        ProcessingMode streaming = ProcessingMode.builder().streaming(true).flushInterval(1).build();
        int[] visited = new int[1];
        try (PdfDocument out = PdfPipeline.process(minimalPdf(), streaming, (doc, i) -> visited[0]++)) {
            assertEquals(3, out.pageCount());
            assertEquals(3, visited[0]);
        }
    }

    @Test
    void streamingParallelFlushKeepsDocumentValid() throws Exception {
        ProcessingMode mode = ProcessingMode.builder()
                .streaming(true).parallel(2).flushInterval(1).build();
        try (PdfDocument out = PdfPipeline.process(minimalPdf(), mode, (doc, i) -> {})) {
            assertEquals(3, out.pageCount());
        }
    }

    @Test
    void parallelFromFileStagesChunksOffHeap() throws Exception {
        // Path input in parallel mode must visit every page exactly once and
        // return a valid merged document (chunks spill to temp files).
        ProcessingMode mode = ProcessingMode.builder().parallel(2).build();
        AtomicInteger visited = new AtomicInteger();
        try (PdfDocument out = PdfPipeline.process(minimalPdf(), mode,
                (doc, i) -> visited.incrementAndGet())) {
            assertEquals(3, out.pageCount());
            assertEquals(3, visited.get());
        }
    }

    @Test
    void processingFailureRemainsPrimary() throws Exception {
        IllegalStateException thrown = assertThrows(IllegalStateException.class, () ->
                PdfPipeline.process(minimalPdf(), ProcessingMode.builder().build(),
                        (doc, i) -> {
                            throw new IllegalStateException("processing-boom");
                        }));
        assertEquals("processing-boom", thrown.getMessage());
        assertEquals(0, thrown.getSuppressed().length,
                "successful input close must not mask the processing failure");
    }

    @Test
    void processingFailureAfterInputClosedStaysPrimary() throws Exception {
        // The operation closes the input and then fails; the pipeline's own
        // close of the already-closed input must not replace the primary.
        IllegalStateException thrown = assertThrows(IllegalStateException.class, () ->
                PdfPipeline.process(minimalPdf(), ProcessingMode.builder().build(),
                        (doc, i) -> {
                            doc.close();
                            throw new IllegalStateException("after-close-boom");
                        }));
        assertEquals("after-close-boom", thrown.getMessage());
        assertTrue(thrown.getSuppressed().length == 0,
                "re-closing the input adds no suppressed failure: "
                        + java.util.Arrays.toString(thrown.getSuppressed()));
    }

    @Test
    void forEachParallelFromPathVisitsAllPages() throws Exception {
        AtomicInteger visited = new AtomicInteger();
        PdfPipeline.forEach(minimalPdf(), ProcessingMode.builder().parallel(2).build(),
                (doc, i) -> visited.incrementAndGet());
        assertEquals(3, visited.get());
    }
}
