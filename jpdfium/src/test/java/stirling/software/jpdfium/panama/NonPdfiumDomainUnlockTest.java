package stirling.software.jpdfium.panama;

import org.junit.jupiter.api.BeforeAll;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.parallel.Isolated;

import stirling.software.jpdfium.doc.RepairResult;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.model.ShapedGlyph;
import stirling.software.jpdfium.redact.pii.PatternEngine;

import java.nio.charset.StandardCharsets;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertTrue;

/**
 * Verifies that verified non-PDFium calls run without acquiring the
 * process-wide PDFium domain.
 */
@Isolated
class NonPdfiumDomainUnlockTest {

    private static final byte[] MINIMAL_PDF =
            "%PDF-1.4\n%%EOF".getBytes(StandardCharsets.ISO_8859_1);

    @BeforeAll
    static void loadNative() {
        NativeLoader.ensureLoaded();
        JpdfiumLib.ensureInitialized();
        RustBridgeBindings.isSupported();
    }

    @Test
    void nonPdfiumCallsRunWhileDomainIsHeld() throws Exception {
        runWhileDomainHeld(() -> {
            assertFalse(PatternEngine.validateCreditCard(null));
            assertTrue(PatternEngine.validateCreditCard("4111111111111111"));

            assertNotNull(RepairLib.inspect(MINIMAL_PDF));

            RepairResult noDiagnostics = RepairLib.repair(MINIMAL_PDF, 0, false);
            assertNotNull(noDiagnostics);
            assertNull(noDiagnostics.diagnosticJson());

            RepairResult withDiagnostics = RepairLib.repair(MINIMAL_PDF, 0);
            assertNotNull(withDiagnostics);
            assertNotNull(withDiagnostics.diagnosticJson());

            // Invalid Brotli/JPX may return null on real natives or sentinel JSON on stub;
            // the contract under test is zero blocking and zero domain acquisitions.
            RepairLib.brotliDecode(new byte[] {1, 2, 3});
            RepairLib.validateJpxStream(new byte[] {1, 2, 3});
            assertNotNull(RepairLib.rustRepair(MINIMAL_PDF));

            byte[] validSvg = ("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"4\" height=\"4\">"
                    + "<rect width=\"4\" height=\"4\" fill=\"#000\"/></svg>")
                    .getBytes(StandardCharsets.UTF_8);
            try (JpdfiumLib.SvgRaster raster = JpdfiumLib.svgToNative(validSvg, 4, 4)) {
                assertEquals(4, raster.width());
                assertEquals(4, raster.height());
            } catch (JPDFiumException e) {
                if (!isUnavailable(e)) {
                    throw e;
                }
            }

            try {
                List<ShapedGlyph> glyphs = FontLib.shapeText(new byte[] {1, 2, 3}, "A", 12f);
                assertNotNull(glyphs);
            } catch (JPDFiumException _) {
                // Invalid font bytes fail on real harfrust; stub may report unavailable.
            }

            try {
                assertNotNull(FontLib.subset(new byte[] {1, 2, 3}, new int[] {65}, false));
            } catch (JPDFiumException _) {
                // Invalid font bytes fail on real skera; stub may report unavailable.
            }
        });
    }

    private static boolean isUnavailable(JPDFiumException e) {
        String message = e.getMessage();
        return message != null && message.contains("not in this native build");
    }

    private static void runWhileDomainHeld(ThrowingRunnable action) throws Exception {
        CountDownLatch held = new CountDownLatch(1);
        CountDownLatch release = new CountDownLatch(1);
        CountDownLatch actionDone = new CountDownLatch(1);
        AtomicReference<Throwable> holderFailure = new AtomicReference<>();
        AtomicReference<Throwable> actionFailure = new AtomicReference<>();

        Thread holder = Thread.ofPlatform().name("domain-holder").unstarted(() -> {
            try {
                PdfiumRuntime.execute(() -> {
                    held.countDown();
                    try {
                        release.await(10, TimeUnit.SECONDS);
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                    }
                    return null;
                });
            } catch (Throwable t) {
                holderFailure.set(t);
            }
        });

        Thread caller = Thread.ofPlatform().name("unlocked-caller").unstarted(() -> {
            try {
                action.run();
            } catch (Throwable t) {
                actionFailure.set(t);
            } finally {
                actionDone.countDown();
            }
        });

        holder.start();
        try {
            assertTrue(held.await(10, TimeUnit.SECONDS), "holder did not acquire the domain");
            long before = PdfiumRuntime.stats().acquisitions();
            caller.start();
            boolean finished = actionDone.await(10, TimeUnit.SECONDS);
            if (!finished) {
                throw new AssertionError("unlocked call blocked on the held PDFium domain");
            }
            if (actionFailure.get() != null) {
                throw new AssertionError("unlocked call failed", actionFailure.get());
            }
            assertEquals(before, PdfiumRuntime.stats().acquisitions(),
                    "non-PDFium calls must not acquire the domain");
        } finally {
            release.countDown();
            holder.join(10_000);
            if (caller.isAlive()) {
                caller.interrupt();
                caller.join(10_000);
            }
        }
        assertEquals(Thread.State.TERMINATED, holder.getState(), "holder thread must terminate");
        assertEquals(Thread.State.TERMINATED, caller.getState(), "caller thread must terminate");
        if (holderFailure.get() != null) {
            throw new AssertionError("domain holder failed", holderFailure.get());
        }
    }

    @FunctionalInterface
    private interface ThrowingRunnable {
        void run() throws Exception;
    }
}
