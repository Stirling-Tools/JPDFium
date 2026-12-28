package stirling.software.jpdfium.redact.pii;

import org.junit.jupiter.api.Test;

import java.util.List;
import java.util.Map;

import static org.junit.jupiter.api.Assertions.assertDoesNotThrow;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

/**
 * Tests for {@link PatternEngine}.
 *
 * <p>The stub native library provides a working Luhn algorithm and uses
 * std::regex for PCRE2 pattern matching against stub text. These tests
 * verify the Java-layer logic.
 */
class PatternEngineTest {

    @Test
    void luhnValidatesKnownGoodCards() {
        // Standard test card numbers that pass Luhn
        assertTrue(PatternEngine.validateCreditCard("4111111111111111"));  // Visa
        assertTrue(PatternEngine.validateCreditCard("5500000000000004"));  // Mastercard
        assertTrue(PatternEngine.validateCreditCard("340000000000009"));   // Amex
        assertTrue(PatternEngine.validateCreditCard("6011000000000004"));  // Discover
    }

    @Test
    void luhnRejectsInvalidNumbers() {
        assertFalse(PatternEngine.validateCreditCard("4111111111111112"));  // Wrong check digit
        assertFalse(PatternEngine.validateCreditCard("1234567890123456"));  // Random
        assertFalse(PatternEngine.validateCreditCard("1234567890123457"));  // Invalid check digit
    }

    @Test
    void luhnHandlesFormattedNumbers() {
        // Numbers with dashes, spaces, tabs, newlines, and mixed separators
        assertTrue(PatternEngine.validateCreditCard("4111-1111-1111-1111"));
        assertTrue(PatternEngine.validateCreditCard("4111 1111 1111 1111"));
        assertTrue(PatternEngine.validateCreditCard("4111\t1111\t1111\t1111"));
        assertTrue(PatternEngine.validateCreditCard("4111\n1111\n1111\n1111"));
        assertTrue(PatternEngine.validateCreditCard("4111\r\n1111\t1111-1111"));
        assertTrue(PatternEngine.validateCreditCard("4111\f1111\u000b1111\f1111"));
    }

    @Test
    void luhnRejectsNullEmptyAndInvalidCharacters() {
        assertFalse(PatternEngine.validateCreditCard(null));
        assertFalse(PatternEngine.validateCreditCard(""));
        assertFalse(PatternEngine.validateCreditCard("4111a11111111111"));
    }

    @Test
    void luhnEnforces13To19DigitBounds() {
        assertFalse(PatternEngine.validateCreditCard("000000000000"));  // 12 digits, Luhn-valid
        assertTrue(PatternEngine.validateCreditCard("4000000000000000006"));  // 19 digits
        assertFalse(PatternEngine.validateCreditCard("00000000000000000000"));  // 20 digits, Luhn-valid
        assertTrue(PatternEngine.validateCreditCard("4111\u00a01111\u00a01111\u00a01111"));  // NBSP
    }

    @Test
    void compileCreatesEngine() {
        try (PatternEngine engine = PatternEngine.compile("test")) {
            assertNotNull(engine);
            assertEquals(1, engine.patternCount());
        }
    }

    @Test
    void createWithMultiplePatterns() {
        try (PatternEngine engine = PatternEngine.create(Map.of(
                PiiCategory.EMAIL, "[a-z]+@[a-z]+\\.com",
                PiiCategory.PHONE, "\\d{3}-\\d{4}"))) {
            assertEquals(2, engine.patternCount());
        }
    }

    @Test
    void findAllOnEmptyTextReturnsEmpty() {
        try (PatternEngine engine = PatternEngine.compile("test")) {
            List<PatternEngine.Match> matches = engine.findAll("");
            assertNotNull(matches);
            assertTrue(matches.isEmpty());
        }
    }

    @Test
    void findAllOnNullTextReturnsEmpty() {
        try (PatternEngine engine = PatternEngine.compile("test")) {
            List<PatternEngine.Match> matches = engine.findAll(null);
            assertNotNull(matches);
            assertTrue(matches.isEmpty());
        }
    }

    @Test
    void closedEngineThrows() {
        PatternEngine engine = PatternEngine.compile("test");
        engine.close();
        assertThrows(IllegalStateException.class, () -> engine.findAll("some text"));
    }

    @Test
    void doubleCloseIsSafe() {
        PatternEngine engine = PatternEngine.compile("test");
        engine.close();
        assertDoesNotThrow(engine::close);  // should not throw
    }

    @Test
    void matchRecordProperties() {
        var match = new PatternEngine.Match(5, 15, "hello@x.com", PiiCategory.EMAIL);
        assertEquals(5, match.start());
        assertEquals(15, match.end());
        assertEquals("hello@x.com", match.text());
        assertEquals(PiiCategory.EMAIL, match.category());
        assertEquals(10, match.length());
    }

    @Test
    void parseEmptyJsonReturnsEmptyList() {
        List<PatternEngine.Match> matches = PatternEngine.parseMatchesJson("[]", PiiCategory.SSN);
        assertNotNull(matches);
        assertTrue(matches.isEmpty());
    }

    @Test
    void parseNullJsonReturnsEmptyList() {
        List<PatternEngine.Match> matches = PatternEngine.parseMatchesJson(null, PiiCategory.SSN);
        assertNotNull(matches);
        assertTrue(matches.isEmpty());
    }

    @Test
    void parseMalformedOffsetsDoesNotThrow() {
        List<PatternEngine.Match> matches = PatternEngine.parseMatchesJson(
                "[{\"start\":\"bad\",\"end\":999999999999,\"match\":\"x\"}]", PiiCategory.SSN);
        assertEquals(1, matches.size());
        assertEquals(0, matches.get(0).start());
        assertEquals(0, matches.get(0).end());
        assertEquals("x", matches.get(0).text());
    }

    @Test
    void parseMatchesJsonDecodesEscapedSeparators() {
        List<PatternEngine.Match> matches = PatternEngine.parseMatchesJson(
                "[{\"start\":0,\"end\":19,\"match\":\"4111\\t1111\\n1111\\r1111\"}]",
                PiiCategory.CREDIT_CARD);
        assertEquals(1, matches.size());
        assertEquals("4111\t1111\n1111\r1111", matches.get(0).text());
        assertTrue(PatternEngine.validateCreditCard(matches.get(0).text()));
    }

    @Test
    void findAllDecodesTabSeparatedCreditCard() {
        try (PatternEngine engine = PatternEngine.create(
                Map.of(PiiCategory.CREDIT_CARD, "\\d{4}(?:[\\s-]\\d{4}){3}"))) {
            List<PatternEngine.Match> matches = engine.findAll("card 4111\t1111\t1111\t1111 ok");
            assertEquals(1, matches.size());
            assertEquals("4111\t1111\t1111\t1111", matches.get(0).text());
            assertEquals(PiiCategory.CREDIT_CARD, matches.get(0).category());
        }
    }
}
