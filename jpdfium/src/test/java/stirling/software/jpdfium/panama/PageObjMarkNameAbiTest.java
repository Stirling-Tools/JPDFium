package stirling.software.jpdfium.panama;

import org.junit.jupiter.api.Test;

import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.MemorySegment;

import static java.lang.foreign.ValueLayout.ADDRESS;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertTrue;

/** Regression coverage for the {@code FPDFPageObjMark_GetName} ABI and UTF-16LE names. */
class PageObjMarkNameAbiTest {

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
    void markNameDecodesUtf16LeFromWrittenByteCount() {
        try (Arena arena = Arena.ofConfined()) {
            String expected = "Artifact \u00e9 \u4e2d\u6587 \ud83d\ude00";
            MemorySegment buf = FfmHelper.toWideString(arena, expected);
            assertEquals(expected,
                    FfmHelper.fromWideString(buf, buf.byteSize()));
            assertEquals("", FfmHelper.fromWideString(buf, 2));
        }
    }

    @Test
    void nullOrUnavailableMarkReturnsEmptyName() {
        assertEquals("", PageEditBindings.pageObjectMarkName(null));
        assertEquals("", PageEditBindings.pageObjectMarkName(MemorySegment.NULL));
    }
}
