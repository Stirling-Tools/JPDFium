package stirling.software.jpdfium.panama;

import org.junit.jupiter.api.Test;
import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.doc.PageObject;
import stirling.software.jpdfium.doc.PdfPageEditor;
import stirling.software.jpdfium.doc.PdfPageObjects;

import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.MemorySegment;
import java.lang.invoke.MethodHandle;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.MethodType;
import java.nio.file.Path;
import java.util.List;
import java.util.concurrent.atomic.AtomicInteger;

import static java.lang.foreign.ValueLayout.ADDRESS;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_LONG;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

/** Regression coverage for the {@code FPDFPageObjMark_GetName} ABI and UTF-16LE names. */
class PageObjMarkNameAbiTest {

    private static final Path MINIMAL_PDF = Path.of("src/test/resources/pdfs/general/minimal.pdf");

    @Test
    void descriptorMatchesFourArgumentUnsignedLongSignature() {
        FunctionDescriptor desc = PageEditBindings.PAGE_OBJ_MARK_GET_NAME_DESC;
        assertEquals(JAVA_INT, desc.returnLayout().orElseThrow());
        assertEquals(4, desc.argumentLayouts().size());
        assertEquals(ADDRESS, desc.argumentLayouts().get(0));
        assertEquals(ADDRESS, desc.argumentLayouts().get(1));
        assertEquals(NativeLayouts.C_ULONG, desc.argumentLayouts().get(2));
        assertEquals(ADDRESS, desc.argumentLayouts().get(3));
        assertTrue(NativeLayouts.C_ULONG.byteSize() == 4 || NativeLayouts.C_ULONG.byteSize() == 8);

        if (PageEditBindings.FPDFPageObjMark_GetName != null) {
            assertEquals(desc.toMethodType(),
                    PageEditBindings.FPDFPageObjMark_GetName.type());
        }
    }

    @Test
    void pageObjectMarkNameReadsNonAsciiNameLargerThan256BytesViaTwoCallProtocol()
            throws Exception {
        String expected = "Artifact \u00e9 \u4e2d\u6587 \ud83d\ude00 ".repeat(12);
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment encoded = FfmHelper.toWideString(arena, expected);
            assertTrue(encoded.byteSize() > 256,
                    "test name must exceed the former 256-byte buffer");

            MemorySegment fakeMark = MemorySegment.ofAddress(0x1234L);
            AtomicInteger calls = new AtomicInteger();
            MethodHandle stub = fakeGetNameHandle((mark, buffer, bufLen, outLen) -> {
                assertEquals(fakeMark, mark);
                int call = calls.incrementAndGet();
                if (call == 1) {
                    assertEquals(MemorySegment.NULL, buffer);
                    assertEquals(0L, bufLen);
                    writeUlong(outLen, encoded.byteSize());
                    return 1;
                }
                assertEquals(2, call);
                assertEquals(encoded.byteSize(), bufLen);
                assertEquals(encoded.byteSize(), buffer.byteSize());
                MemorySegment.copy(encoded, 0, buffer, 0, encoded.byteSize());
                writeUlong(outLen, encoded.byteSize());
                return 1;
            });

            assertEquals(expected, PageEditBindings.pageObjectMarkName(fakeMark, stub));
            assertEquals(2, calls.get());
        }
    }

    @Test
    void pageObjectMarkNameReturnsEmptyOnFailureOrInvalidLength() throws Exception {
        MemorySegment fakeMark = MemorySegment.ofAddress(0x1234L);

        AtomicInteger probeFailCalls = new AtomicInteger();
        MethodHandle probeFail = fakeGetNameHandle((mark, buffer, bufLen, outLen) -> {
            probeFailCalls.incrementAndGet();
            writeUlong(outLen, 16L);
            return 0;
        });
        assertEquals("", PageEditBindings.pageObjectMarkName(fakeMark, probeFail));
        assertEquals(1, probeFailCalls.get());

        MethodHandle oddLen = fakeGetNameHandle((mark, buffer, bufLen, outLen) -> {
            writeUlong(outLen, 5L);
            return 1;
        });
        assertEquals("", PageEditBindings.pageObjectMarkName(fakeMark, oddLen));

        MethodHandle readFail = fakeGetNameHandle((mark, buffer, bufLen, outLen) -> {
            if (buffer.equals(MemorySegment.NULL)) {
                writeUlong(outLen, 16L);
                return 1;
            }
            writeUlong(outLen, 16L);
            return 0;
        });
        assertEquals("", PageEditBindings.pageObjectMarkName(fakeMark, readFail));

        MethodHandle overflowOutLen = fakeGetNameHandle((mark, buffer, bufLen, outLen) -> {
            if (buffer.equals(MemorySegment.NULL)) {
                writeUlong(outLen, 16L);
                return 1;
            }
            writeUlong(outLen, 18L);
            return 1;
        });
        assertEquals("", PageEditBindings.pageObjectMarkName(fakeMark, overflowOutLen));
    }

    @Test
    void nullOrUnavailableMarkReturnsEmptyName() {
        assertEquals("", PageEditBindings.pageObjectMarkName(null));
        assertEquals("", PageEditBindings.pageObjectMarkName(MemorySegment.NULL));
        assertEquals("", PageEditBindings.pageObjectMarkName(MemorySegment.ofAddress(0x1234L), null));
    }

    @Test
    void pdfPageObjectsReadsLongMarkNameOnRealPdfium() throws Throwable {
        assumeTrue(NativeRuntime.isFull(), "requires real PDFium natives");
        MethodHandle addMark = Symbols.downcallOptional(
                "FPDFPageObj_AddMark",
                FunctionDescriptor.of(ADDRESS, ADDRESS, ADDRESS));
        assertNotNull(addMark, "FPDFPageObj_AddMark must be present in real PDFium");

        // 160 ASCII bytes becomes 322 UTF-16LE bytes (including the NUL terminator),
        // exceeding the former 256-byte fixed buffer.
        String longName = "LongMark_" + "A".repeat(151);
        try (PdfDocument doc = PdfDocument.open(MINIMAL_PDF);
             PdfPage page = doc.page(0);
             Arena arena = Arena.ofConfined()) {
            MemorySegment rawPage = page.rawHandle();
            MemorySegment rect = PdfPageEditor.createRect(10f, 10f, 50f, 50f);
            MemorySegment cName = arena.allocateFrom(longName);
            MemorySegment mark = (MemorySegment) addMark.invokeExact(rect, cName);
            assertFalse(mark.equals(MemorySegment.NULL), "FPDFPageObj_AddMark returned NULL");
            PdfPageEditor.insertObject(rawPage, rect);

            List<PageObject> objects = PdfPageObjects.list(rawPage);
            assertTrue(objects.stream().anyMatch(obj -> obj.markTags().contains(longName)),
                    "expected PdfPageObjects.list to expose mark name " + longName);
        }
    }

    @FunctionalInterface
    private interface FakeGetName {
        @SuppressWarnings("UnusedMethod") // looked up by name via MethodHandles.Lookup.findVirtual
        int call(MemorySegment mark, MemorySegment buffer, long bufLen, MemorySegment outLen);
    }

    private static MethodHandle fakeGetNameHandle(FakeGetName impl) throws Exception {
        MethodHandles.Lookup lookup = MethodHandles.lookup();
        MethodHandle invoke = lookup.findVirtual(
                FakeGetName.class,
                "call",
                MethodType.methodType(int.class, MemorySegment.class, MemorySegment.class,
                        long.class, MemorySegment.class))
                .bindTo(impl);
        if (NativeLayouts.C_ULONG_IS_64_BIT) {
            return invoke;
        }
        MethodHandle widen = lookup.findStatic(
                Integer.class,
                "toUnsignedLong",
                MethodType.methodType(long.class, int.class));
        return MethodHandles.filterArguments(invoke, 2, widen);
    }

    private static void writeUlong(MemorySegment segment, long value) {
        if (NativeLayouts.C_ULONG_IS_64_BIT) {
            segment.set(JAVA_LONG, 0, value);
        } else {
            segment.set(JAVA_INT, 0, (int) value);
        }
    }
}
