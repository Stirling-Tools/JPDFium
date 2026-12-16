package stirling.software.jpdfium.redact;

import java.util.regex.Pattern;
import org.apache.pdfbox.Loader;
import org.apache.pdfbox.cos.COSArray;
import org.apache.pdfbox.cos.COSDictionary;
import org.apache.pdfbox.cos.COSName;
import org.apache.pdfbox.cos.COSStream;
import org.apache.pdfbox.cos.COSString;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.PDPageContentStream;
import org.apache.pdfbox.pdmodel.common.PDMetadata;
import org.apache.pdfbox.pdmodel.font.PDType1Font;
import org.apache.pdfbox.pdmodel.font.Standard14Fonts;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;
import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.redact.pii.XmpRedactor;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.util.zip.InflaterInputStream;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

/**
 * Sanitize-stage pinning tests: every save of a redacted document runs a
 * mandatory qpdf pass. These tests assert BYTE-LEVEL absence of the redacted
 * value in the output - metadata, XMP, outline titles, form-field values and
 * annotations must not carry a copy of the redacted text, and the sanitize
 * report must account for what was scrubbed.
 */
@EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
class SanitizeStageRedactTest {

    private static Path testPdf(String name) throws Exception {
        var url = SanitizeStageRedactTest.class.getResource("/pdfs/redact/" + name);
        assertNotNull(url, name + " not found on classpath - run RedactTestPdfGenerator first");
        return Path.of(url.toURI());
    }

    /** Concatenate every FlateDecode stream payload (byte-level grep target). */
    private static byte[] inflatedView(byte[] pdf) {
        var out = new ByteArrayOutputStream();
        int idx = 0;
        while (true) {
            int s = indexOf(pdf, "stream".getBytes(StandardCharsets.US_ASCII), idx);
            if (s < 0) break;
            s += 6;
            if (s < pdf.length && (pdf[s] == '\r')) s++;
            if (s < pdf.length && (pdf[s] == '\n')) s++;
            int e = indexOf(pdf, "endstream".getBytes(StandardCharsets.US_ASCII), s);
            if (e < 0) break;
            try (var in = new InflaterInputStream(new ByteArrayInputStream(pdf, s, e - s))) {
                out.write(in.readAllBytes());
            } catch (Exception ignored) {
                // non-flate stream: include raw bytes too (they cannot hide
                // ASCII secrets from a byte grep either way)
                out.write(pdf, s, e - s);
            }
            idx = e + 9;
        }
        return out.toByteArray();
    }

    private static int indexOf(byte[] hay, byte[] needle, int from) {
        outer:
        for (int i = Math.max(0, from); i + needle.length <= hay.length; i++) {
            for (int j = 0; j < needle.length; j++)
                if (hay[i + j] != needle[j]) continue outer;
            return i;
        }
        return -1;
    }

    /** Decode the "u":NN char JSON into a plain string. */
    private static String decodeChars(String json) {
        StringBuilder sb = new StringBuilder();
        var m = Pattern.compile("\"u\":(\\d+)").matcher(json);
        while (m.find()) {
            int u = Integer.parseInt(m.group(1));
            if (u >= 32 && u < 0x2000) sb.append((char) u);
        }
        return sb.toString();
    }

    private static long countOccurrences(byte[] hay, String needle) {
        byte[] n = needle.getBytes(StandardCharsets.US_ASCII);
        long count = 0;
        for (int i = 0; i + n.length <= hay.length; i++) {
            boolean ok = true;
            for (int j = 0; j < n.length; j++) {
                if (hay[i + j] != n[j]) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                count++;
                i += n.length - 1;
            }
        }
        return count;
    }

    @Test
    void redactedValueIsByteLevelAbsentFromSavedOutput() throws Exception {
        Path pdf = testPdf("redact-test-sanitize-remnants.pdf");
        byte[] redacted;
        String report;
        try (var doc = PdfDocument.open(pdf)) {
            doc.setSanitizeOnSave(true);
            try (var page = doc.page(0)) {
                int n = page.redactWordsEx(new String[]{"SECRET"}, 0xFF000000, 0f,
                        false, false, true, false);
                assertTrue(n >= 1, "SECRET must match on the page");
                // NOTE: no flatten - the raw /Text annotation (whose /Contents
                // echoes the secret) must be REMOVED by the sanitize stage.
            }
            redacted = doc.saveBytes();
            report = doc.sanitizeReport();
        }

        // The sanitize stage must have run and reported.
        assertTrue(report != null && !report.isEmpty(), "sanitize report missing");
        assertFalse(report.contains("\"error\""), "sanitize failed: " + report);

        // Byte-level: no copy of the redacted value anywhere in the output -
        // not in content streams, not in metadata, not in outlines/annots.
        byte[] view = inflatedView(redacted);
        long count = countOccurrences(view, "SECRET");
        if (count > 0) {
            StringBuilder ctx = new StringBuilder("SECRET contexts: ");
            int i = 0;
            while ((i = indexOf(view, "SECRET".getBytes(StandardCharsets.US_ASCII), i)) >= 0
                    && ctx.length() < 400) {
                int from = Math.max(0, i - 30);
                ctx.append(new String(view, from, Math.min(60, view.length - from),
                        StandardCharsets.US_ASCII).replaceAll("\\s+", " ")).append(" | ");
                i += 6;
            }
            assertEquals(0, count, "redacted value still present (report=" + report + "): " + ctx);
        }

        // /Info dictionary is gone.
        assertFalse(indexOf(redacted, "/Info".getBytes(StandardCharsets.US_ASCII), 0) >= 0 &&
                        indexOf(redacted, "/Info ".getBytes(StandardCharsets.US_ASCII), 0) >= 0,
                "/Info dictionary present in redacted output");

        // Structure tree + XFA must be gone.
        assertEquals(-1, indexOf(redacted, "/StructTreeRoot".getBytes(StandardCharsets.US_ASCII), 0));
        assertEquals(-1, indexOf(redacted, "/XFA".getBytes(StandardCharsets.US_ASCII), 0));

        // Report contents: annotation removed, field blanked, outline
        // blanked, info removed, XMP scrubbed, embedded font subset + its
        // ToUnicode filtered.
        assertTrue(report.contains("\"annots_removed\":1"), "annotation not removed: " + report);
        assertTrue(report.contains("\"fields_blanked\":1"), "field value not blanked: " + report);
        assertTrue(report.contains("\"outlines_blanked\":1"), "outline not blanked: " + report);
        assertTrue(report.contains("\"info_removed\":true"), "info not removed: " + report);
        assertTrue(report.contains("\"xmp_scrubbed\":true"), "XMP not scrubbed: " + report);
        assertTrue(report.contains("\"tounicode_filtered\":1"),
                "embedded font ToUnicode not filtered: " + report);
        // Font *program* rewriting is deliberately disabled: hb-subset on an
        // arbitrary embedded PDF font is unsafe, because text operators address
        // glyphs through CIDs/char codes that do not match TrueType Unicode
        // cmaps and can span page trees. The contract is therefore "reported as
        // skipped", never a silent skip and never an unsafe rewrite.
        assertTrue(report.contains("\"fonts_subset\":0"),
                "font programs must not be rewritten in place: " + report);
        assertTrue(report.contains("\"fonts_subset_skipped\":"),
                "font subsetting outcome must be reported, never silent: " + report);
        assertFalse(report.contains("\"fonts_subset_skipped\":0"),
                "the embedded font program must be accounted for as skipped: " + report);

        // The surviving document still opens and renders; survivors remain.
        try (var doc = PdfDocument.open(redacted);
             var page = doc.page(0)) {
            String text = decodeChars(page.extractTextJson());
            assertTrue(text.contains("VISIBLE") && text.contains("TEXT"),
                    "surviving text lost: " + text);
            assertFalse(text.contains("SECRET"), "redacted text extractable: " + text);
            assertTrue(text.contains("EMBEDDED") && text.contains("LINE"),
                    "embedded-font survivors lost: " + text);
        }
    }

    @Test
    void deepDirectFieldValueIsStillBlanked() throws Exception {
        // 15-deep chain of DIRECT field dicts (shared objgen 0 0, beyond
        // the old recursion depth cap): the deepest /V must still be
        // blanked, never silently skipped with a success report.
        byte[] pdfBytes;
        try (PDDocument doc = new PDDocument()) {
            PDPage page = new PDPage();
            doc.addPage(page);
            try (var cs = new PDPageContentStream(doc, page)) {
                cs.beginText();
                cs.setFont(new PDType1Font(Standard14Fonts.FontName.HELVETICA), 12);
                cs.showText("SECRET");
                cs.endText();
            }
            COSDictionary current = new COSDictionary();
            current.setItem(COSName.getPDFName("V"), new COSString("DEEPSECRET"));
            for (int i = 0; i < 15; i++) {
                COSDictionary parent = new COSDictionary();
                COSArray kids = new COSArray();
                kids.add(current);
                parent.setItem(COSName.getPDFName("Kids"), kids);
                current = parent;
            }
            COSDictionary acroForm = new COSDictionary();
            COSArray fields = new COSArray();
            fields.add(current);
            acroForm.setItem(COSName.getPDFName("Fields"), fields);
            doc.getDocumentCatalog().getCOSObject().setItem(COSName.getPDFName("AcroForm"), acroForm);
            var baos = new ByteArrayOutputStream();
            doc.save(baos);
            pdfBytes = baos.toByteArray();
        }

        byte[] redacted;
        String report;
        try (var doc = PdfDocument.open(pdfBytes)) {
            doc.setSanitizeOnSave(true);
            try (var page = doc.page(0)) {
                int n = page.redactWordsEx(new String[]{"SECRET"}, 0xFF000000, 0f,
                        false, false, true, false);
                assertTrue(n >= 1, "SECRET must match on the page");
            }
            redacted = doc.saveBytes();
            report = doc.sanitizeReport();
        }

        assertTrue(report != null && report.contains("\"fields_blanked\":1"),
                "deep field value not blanked: " + report);
        assertEquals(0, countOccurrences(inflatedView(redacted), "DEEPSECRET"),
                "deep field value still present in saved output");
    }

    @Test
    void sanitizeStageStillRunsAfterMetadataReload() throws Exception {
        Path pdf = testPdf("redact-test-sanitize-remnants.pdf");
        String report;
        try (var doc = PdfDocument.open(pdf)) {
            doc.setSanitizeOnSave(true);
            try (var page = doc.page(0)) {
                int n = page.redactWordsEx(new String[]{"SECRET"}, 0xFF000000, 0f,
                        false, false, true, false);
                assertTrue(n >= 1, "SECRET must match on the page");
            }
            // Reload-generating op: it must not drop the sanitize-on-save
            // intent or the redaction audit trail (literals/zones) that the
            // save-time pass scrubs XMP against.
            XmpRedactor.stripAll(doc);
            doc.saveBytes();
            report = doc.sanitizeReport();
        }

        assertTrue(report != null && !report.isEmpty(),
                "sanitize report missing: reload dropped the sanitize stage");
        assertFalse(report.contains("\"error\""), "sanitize failed: " + report);
    }

    @Test
    void unredactedSaveRunsNoSanitizeStage() throws Exception {
        Path pdf = testPdf("redact-test-sanitize-remnants.pdf");
        try (var doc = PdfDocument.open(pdf)) {
            byte[] saved = doc.saveBytes();
            assertEquals("", doc.sanitizeReport(), "sanitize report must be empty before redaction");
            // Unredacted save keeps its metadata (no scrub without redaction).
            assertTrue(indexOf(saved, "/Info".getBytes(StandardCharsets.US_ASCII), 0) >= 0,
                    "unredacted save unexpectedly scrubbed");
        }
    }

    @Test
    void xmpPatternRedactionBlanksInfoAndXmpValues() throws Exception {
        Path pdf = testPdf("redact-test-sanitize-remnants.pdf");
        byte[] saved;
        int redacted;
        try (var doc = PdfDocument.open(pdf)) {
            redacted = XmpRedactor.redactPatterns(doc,
                    "SECRET-XMP-AUTHOR", "SECRET-XMP-TITLE",
                    "SECRET-AUTHOR", "SECRET-TITLE", "SECRET-SUBJECT");
            assertEquals(5, redacted, "all matching Info and XMP fields must be redacted");
            assertFalse(doc.metadata("Author").orElse("").contains("SECRET"),
                    "Info /Author still contains the secret");
            saved = doc.saveBytes();
        }
        try (var reopened = PdfDocument.open(saved)) {
            for (String key : new String[] {"Author", "Title", "Subject"}) {
                assertFalse(reopened.metadata(key).orElse("").contains("SECRET"),
                        "saved Info /" + key + " still contains the secret");
            }
        }

        try (PDDocument loaded = Loader.loadPDF(saved)) {
            PDMetadata metadata = loaded.getDocumentCatalog().getMetadata();
            assertNotNull(metadata, "saved document lost its XMP metadata packet");
            String xmp = new String(metadata.toByteArray(), StandardCharsets.UTF_8);
            assertTrue(xmp.contains("x:xmpmeta"),
                    "redaction must preserve the XMP packet, not delete it");
            assertFalse(xmp.contains("SECRET-XMP-AUTHOR"), "XMP creator still present");
            assertFalse(xmp.contains("SECRET-XMP-TITLE"), "XMP title still present");
        }

        // The qpdf rewrite compresses streams; inflate before the byte-level
        // search so the XMP packet cannot hide the secret from the assertion.
        byte[] view = inflatedView(saved);
        assertFalse(indexOf(view, "SECRET-XMP-AUTHOR".getBytes(StandardCharsets.US_ASCII), 0) >= 0,
                "XMP creator still present");
        assertFalse(indexOf(view, "SECRET-XMP-TITLE".getBytes(StandardCharsets.US_ASCII), 0) >= 0,
                "XMP title still present");
        assertFalse(indexOf(view, "SECRET-AUTHOR".getBytes(StandardCharsets.US_ASCII), 0) >= 0,
                "Info author still present");
    }

    @Test
    void redactedSaveReportExposedViaSession() throws Exception {
        Path pdf = testPdf("redact-test-sanitize-remnants.pdf");
        try (var session = RedactionSession.open(pdf)) {
            session.sanitizeOnSave(true);
            session.markWordsOnPage(0, new String[]{"SECRET"}, 0xFF000000,
                    0f, false, false, false);
            session.commitPage(0);
            session.saveBytes();
            String report = session.sanitizeReport();
            assertTrue(report != null && !report.isEmpty(), "session sanitize report missing");
            assertTrue(report.contains("annots_removed"), "report missing fields: " + report);
        }
    }

    @Test
    void defaultRedactionPreservesStructureWithoutSanitizing() throws Exception {
        Path pdf = testPdf("redact-test-sanitize-remnants.pdf");
        try (var doc = PdfDocument.open(pdf)) {
            try (var page = doc.page(0)) {
                page.redactWordsEx(new String[]{"SECRET"}, 0xFF000000, 0f,
                        false, false, true, false);
            }
            byte[] saved = doc.saveBytes();
            assertEquals("", doc.sanitizeReport(), "sanitize report must be empty when sanitizeOnSave is not opted in");
            // /Info metadata is preserved by default (no unwanted structure rewrite).
            assertTrue(indexOf(saved, "/Info".getBytes(StandardCharsets.US_ASCII), 0) >= 0,
                    "default save must preserve document metadata");
        }
    }

    @Test
    void undecodableMetadataStreamRefusesSave() throws Exception {
        // A present but undecodable catalog /Metadata stream must refuse the
        // sanitized save. Treating the decode failure as "nothing to scrub"
        // would ship the unscrubbed XMP this stage exists to remove.
        byte[] input;
        Path pdf = testPdf("redact-test-sanitize-remnants.pdf");
        try (PDDocument doc = Loader.loadPDF(pdf.toFile())) {
            COSStream undecodable = new COSStream();
            undecodable.setItem(COSName.FILTER, COSName.FLATE_DECODE);
            try (var out = undecodable.createRawOutputStream()) {
                out.write("this is not zlib data".getBytes(StandardCharsets.US_ASCII));
            }
            doc.getDocumentCatalog().setMetadata(new PDMetadata(undecodable));
            var baos = new ByteArrayOutputStream();
            doc.save(baos);
            input = baos.toByteArray();
        }
        try (var doc = PdfDocument.open(input)) {
            doc.setSanitizeOnSave(true);
            try (var page = doc.page(0)) {
                int n = page.redactWordsEx(new String[]{"SECRET"}, 0xFF000000, 0f,
                        false, false, true, false);
                assertTrue(n >= 1, "SECRET must match on the page");
            }
            assertThrows(JPDFiumException.class, doc::saveBytes,
                    "undecodable /Metadata must refuse the save, not ship unscrubbed XMP");
        }
    }
}
