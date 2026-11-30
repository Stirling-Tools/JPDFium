package stirling.software.jpdfium.panama;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import org.junit.jupiter.api.Test;
import stirling.software.jpdfium.exception.JPDFiumException;

class ErrorMappingTest {

    @Test
    void tooLargeReportsBudgetRatherThanIoFailure() {
        JPDFiumException error = assertThrows(JPDFiumException.class,
                () -> JpdfiumLib.check(JpdfiumLib.ERR_TOO_LARGE, "n-up"));
        assertEquals(JpdfiumLib.ERR_TOO_LARGE, error.nativeCode(),
                "budget failure should preserve the native error code");
        assertTrue(error.getMessage().contains("file-backed save path"),
                "budget failure should point callers at the streaming path");
    }
}
