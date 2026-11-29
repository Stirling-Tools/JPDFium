package stirling.software.jpdfium.redact.pii;

import org.junit.jupiter.api.Test;

import java.util.List;

import static org.junit.jupiter.api.Assertions.assertDoesNotThrow;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertThrows;

/** Tests for {@link EntityRedactor} builder and records (pure Java, no native dependency). */
class EntityRedactorTest {

    @Test
    void builderCreatesRedactorWithDefaults() {
        try (var redactor = EntityRedactor.builder()
                .addEntity("John Smith", "PERSON")
                .build()) {
            assertNotNull(redactor);
        }
    }

    @Test
    void builderAddMultipleEntities() {
        try (var redactor = EntityRedactor.builder()
                .addEntity("John Smith", "PERSON")
                .addEntity("Acme Corp", "ORGANIZATION")
                .addEntities(List.of("Jane Doe", "Bob Jones"), "PERSON")
                .build()) {
            assertNotNull(redactor);
        }
    }

    @Test
    void builderCoreferenceWindow() {
        try (var redactor = EntityRedactor.builder()
                .addEntity("test", "TEST")
                .coreferenceWindow(5)
                .build()) {
            assertNotNull(redactor);
        }
    }

    @Test
    void builderCustomPronouns() {
        try (var redactor = EntityRedactor.builder()
                .addEntity("test", "TEST")
                .setCoreferencePronouns(List.of("it", "that"))
                .addCoreferencePronouns("this")
                .build()) {
            assertNotNull(redactor);
        }
    }

    @Test
    void closeIsIdempotent() {
        var redactor = EntityRedactor.builder()
                .addEntity("test", "TEST")
                .build();
        redactor.close();
        assertDoesNotThrow(redactor::close, "second close should be a no-op");
    }

    @Test
    void useAfterCloseThrows() {
        var redactor = EntityRedactor.builder()
                .addEntity("test", "TEST")
                .build();
        redactor.close();
        assertThrows(IllegalStateException.class, () -> redactor.analyze(null));
    }

    @Test
    void entityMatchRecord() {
        var match = new EntityRedactor.EntityMatch(0, 10, 20, "John Smith", "PERSON");
        assertEquals(0, match.pageIndex());
        assertEquals(10, match.start());
        assertEquals(20, match.end());
        assertEquals("John Smith", match.text());
        assertEquals("PERSON", match.label());
    }

    @Test
    void redactionTargetRecord() {
        var target = new EntityRedactor.RedactionTarget(1, 5, 15, "some text",
                EntityRedactor.RedactionReason.ENTITY_MATCH, "PERSON");
        assertEquals(1, target.pageIndex());
        assertEquals(5, target.start());
        assertEquals(15, target.end());
        assertEquals("some text", target.text());
        assertEquals(EntityRedactor.RedactionReason.ENTITY_MATCH, target.reason());
        assertEquals("PERSON", target.detail());
    }

    @Test
    void parseMalformedOffsetsDoesNotThrow() {
        List<EntityRedactor.EntityMatch> matches = EntityRedactor.parseEntityJson(
                "[{\"start\":\"bad\",\"end\":999999999999,\"keyword\":\"x\",\"label\":\"TEST\"}]", 3);
        assertEquals(1, matches.size());
        assertEquals(3, matches.get(0).pageIndex());
        assertEquals(0, matches.get(0).start());
        assertEquals(0, matches.get(0).end());
        assertEquals("x", matches.get(0).text());
    }

    @Test
    void resultRecord() {
        var entities = List.of(
                new EntityRedactor.EntityMatch(0, 0, 10, "test", "TEST"));
        var targets = List.of(
                new EntityRedactor.RedactionTarget(0, 0, 10, "test",
                        EntityRedactor.RedactionReason.ENTITY_MATCH, "TEST"));
        var result = new EntityRedactor.Result(entities, targets);
        assertEquals(1, result.entityCount());
        assertEquals(1, result.targetCount());
    }
}
