package stirling.software.jpdfium.panama;

import org.junit.jupiter.api.Test;
import stirling.software.jpdfium.TestResources;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertInstanceOf;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

class BoundedFileWriteSinkTest {

    private static byte[] minimalPdf() throws Exception {
        return TestResources.read(BoundedFileWriteSinkTest.class, "/pdfs/general/minimal.pdf");
    }

    @Test
    void outputCapAbortsDuringNativeSerialization() throws Exception {
        assumeTrue(NativeRuntime.isFull(), "requires real PDFium bridge");
        long doc = JpdfiumLib.docOpenBytes(minimalPdf());
        try {
            MemorySegment rawDoc = JpdfiumLib.docRawHandle(doc);
            try (Arena arena = Arena.ofConfined()) {
                BoundedFileWriteSink.Result full = PdfiumRuntime.execute(
                        () -> BoundedFileWriteSink.save(rawDoc, 0L, 0L, arena));
                assertTrue(full.ok());
                assertTrue(full.length() > 64L);
                assertTrue(full.writeCalls() >= 1);

                BoundedFileWriteSink.Result capped = PdfiumRuntime.execute(
                        () -> BoundedFileWriteSink.save(
                                rawDoc, 16L * 1024 * 1024, 64L, arena));
                assertEquals(BoundedFileWriteSink.Overflow.OUTPUT_CAP, capped.overflow());
                assertFalse(capped.ok());
                assertTrue(capped.length() <= 64L);
                assertTrue(capped.length() < full.length());
                assertTrue(capped.writeCalls() >= 1);
                if (full.writeCalls() > 1) {
                    assertTrue(capped.writeCalls() < full.writeCalls());
                }
            }
        } finally {
            JpdfiumLib.docClose(doc);
        }
    }

    @Test
    void outOfMemoryErrorInsideUpcallIsContained() throws Exception {
        assumeTrue(NativeRuntime.isFull(), "requires real PDFium bridge");
        long doc = JpdfiumLib.docOpenBytes(minimalPdf());
        try {
            MemorySegment rawDoc = JpdfiumLib.docRawHandle(doc);
            try (Arena arena = Arena.ofConfined()) {
                BoundedFileWriteSink.Result result = PdfiumRuntime.execute(
                        () -> BoundedFileWriteSink.save(
                                rawDoc, 16L * 1024 * 1024, 0L, arena,
                                (a, size) -> {
                                    throw new OutOfMemoryError("simulated upcall OOM");
                                }));
                assertFalse(result.ok());
                assertInstanceOf(OutOfMemoryError.class, result.failure());
                assertTrue(result.chunks().isEmpty());
            }
        } finally {
            JpdfiumLib.docClose(doc);
        }
    }
}
