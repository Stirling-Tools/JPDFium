package stirling.software.jpdfium;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertSame;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;
import java.util.concurrent.atomic.AtomicInteger;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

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

    @Test
    void failedFlushDeletesTempFileAndPreservesOriginalFailure(@TempDir Path tempDir) throws Exception {
        Path tempFile = Files.createTempFile(tempDir, "jpdfium-pipeline-", ".pdf");
        PdfDocument closed = PdfDocument.open(
                SyntheticPdfFactory.singlePageWithText("failed flush"));
        closed.close();

        IllegalStateException thrown = assertThrows(IllegalStateException.class,
                () -> PdfPipeline.flushViaTempFile(closed, tempFile));

        assertEquals("PdfDocument is already closed", thrown.getMessage());
        assertEquals(0, thrown.getSuppressed().length,
                "successful temp cleanup must not add a suppressed failure");
        assertFalse(Files.exists(tempFile), "failed flush must delete its temp file");
    }

    @Test
    void pipelineTempFilesStayUntilLastWorkerFinishes(@TempDir Path tempDir) throws Exception {
        Path chunk = Files.createTempFile(tempDir, "chunk-", ".pdf");
        Path result = Files.createTempFile(tempDir, "result-", ".pdf");
        PdfPipeline.TempFileCleanup cleanup =
                new PdfPipeline.TempFileCleanup(List.of(chunk), List.of(result));

        cleanup.workerStarted();
        cleanup.workerStarted();
        cleanup.callerReleased();
        assertTrue(Files.exists(chunk), "files must survive while workers are active");
        assertTrue(Files.exists(result), "files must survive while workers are active");

        cleanup.workerFinished();
        assertTrue(Files.exists(chunk), "another worker still owns the files");
        assertTrue(Files.exists(result), "another worker still owns the files");

        cleanup.workerFinished();
        assertFalse(Files.exists(chunk), "last worker must clean up after caller release");
        assertFalse(Files.exists(result), "last worker must clean up after caller release");
    }

    @Test
    void pipelineTempFilesDeleteOnCallerReleaseAfterWorkersFinish(@TempDir Path tempDir)
            throws Exception {
        Path chunk = Files.createTempFile(tempDir, "chunk-", ".pdf");
        Path result = Files.createTempFile(tempDir, "result-", ".pdf");
        PdfPipeline.TempFileCleanup cleanup =
                new PdfPipeline.TempFileCleanup(List.of(chunk), List.of(result));

        cleanup.workerStarted();
        cleanup.workerFinished();
        assertTrue(Files.exists(chunk), "caller has not released the files yet");
        assertTrue(Files.exists(result), "caller has not released the files yet");

        cleanup.callerReleased();
        assertFalse(Files.exists(chunk));
        assertFalse(Files.exists(result));
    }

    @Test
    void queuedTaskCancellationReleasesTempFiles(@TempDir Path tempDir) throws Exception {
        Path chunk = Files.createTempFile(tempDir, "chunk-", ".pdf");
        Path result = Files.createTempFile(tempDir, "result-", ".pdf");
        PdfPipeline.TempFileCleanup cleanup =
                new PdfPipeline.TempFileCleanup(List.of(chunk), List.of(result));

        PdfPipeline.TempFileCleanup.WorkerClaim running = cleanup.registerWorker();
        PdfPipeline.TempFileCleanup.WorkerClaim queued = cleanup.registerWorker();
        assertTrue(running.markRunning());

        // Cancelling the running task must not release its registration early;
        // cancelling the queued task releases its registration immediately.
        running.cancelBeforeStart();
        queued.cancelBeforeStart();
        queued.cancelBeforeStart();
        assertFalse(queued.markRunning(), "cancelled queued task must not run");
        queued.finish();
        cleanup.callerReleased();

        assertTrue(Files.exists(chunk), "running worker still owns the files");
        assertTrue(Files.exists(result), "running worker still owns the files");

        running.finish();
        assertFalse(Files.exists(chunk), "files must delete once running worker finishes");
        assertFalse(Files.exists(result), "files must delete once running worker finishes");
    }
}
