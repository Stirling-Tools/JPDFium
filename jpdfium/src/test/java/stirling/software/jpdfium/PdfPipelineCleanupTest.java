package stirling.software.jpdfium;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertSame;

import java.util.List;
import java.util.concurrent.atomic.AtomicInteger;
import org.junit.jupiter.api.Test;

/**
 * Regression tests for the parallel merge-cleanup boundary in
 * {@link PdfPipeline}: a merge/open primary failure must stay primary, with
 * close failures suppressed onto it, and every input must get a close attempt.
 * {@code PdfDocument.close()} failures cannot be injected through the public
 * API (documents are created internally), so these tests drive the extracted
 * cleanup helper with fault-injecting closeables.
 */
class PdfPipelineCleanupTest {

    @Test
    void firstCloseFailureIsPrimaryAndLaterOnesAreSuppressed() {
        AtomicInteger attempts = new AtomicInteger();
        IllegalStateException first = new IllegalStateException("close-boom-1");
        IllegalStateException second = new IllegalStateException("close-boom-2");
        List<AutoCloseable> closeables = List.of(
                () -> {
                    attempts.incrementAndGet();
                    throw first;
                },
                attempts::incrementAndGet,
                () -> {
                    attempts.incrementAndGet();
                    throw second;
                });

        RuntimeException failure = PdfPipeline.closeAllCollectingFailure(closeables);

        assertSame(first, failure);
        assertEquals(1, failure.getSuppressed().length);
        assertSame(second, failure.getSuppressed()[0]);
        assertEquals(3, attempts.get(), "every input must receive a close attempt");
    }

    @Test
    void cleanCloseReturnsNull() {
        AtomicInteger attempts = new AtomicInteger();
        RuntimeException failure = PdfPipeline.closeAllCollectingFailure(List.of(
                attempts::incrementAndGet,
                attempts::incrementAndGet));

        assertNull(failure);
        assertEquals(2, attempts.get());
    }
}
