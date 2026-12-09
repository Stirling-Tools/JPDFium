package stirling.software.jpdfium.redact.pii;

import java.util.List;

import org.junit.jupiter.api.Test;

import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

/** Tests for {@link XmpRedactor} - pure Java logic (escapeRegex, PII_KEYS). */
class XmpRedactorTest {

    @Test
    void piiKeysContainsExpectedEntries() {
        assertTrue(XmpRedactor.PII_KEYS.contains("Author"));
        assertTrue(XmpRedactor.PII_KEYS.contains("Creator"));
        assertTrue(XmpRedactor.PII_KEYS.contains("Producer"));
        assertTrue(XmpRedactor.PII_KEYS.contains("Title"));
        assertTrue(XmpRedactor.PII_KEYS.contains("Keywords"));
        assertTrue(XmpRedactor.PII_KEYS.contains("Subject"));
    }

    @Test
    void piiKeysIsImmutable() {
        assertThrows(UnsupportedOperationException.class,
                () -> XmpRedactor.PII_KEYS.add("NewKey"));
    }

    @Test
    void emptyWordsAreRejectedBeforeNativeCall() {
        assertThrows(IllegalArgumentException.class,
                () -> XmpRedactor.redactWords(null, List.of(""), false));
        assertThrows(IllegalArgumentException.class,
                () -> XmpRedactor.redactWords(null, List.of("secret", ""), false));
    }

    @Test
    void piiKeysNotEmpty() {
        assertFalse(XmpRedactor.PII_KEYS.isEmpty());
        assertTrue(XmpRedactor.PII_KEYS.size() >= 6);
    }
}
