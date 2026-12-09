package stirling.software.jpdfium.redact;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.awt.image.BufferedImage;
import java.io.ByteArrayOutputStream;
import java.nio.charset.StandardCharsets;
import java.util.List;

import org.apache.pdfbox.Loader;
import org.apache.pdfbox.cos.COSDictionary;
import org.apache.pdfbox.cos.COSName;
import org.apache.pdfbox.cos.COSStream;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.PDPageContentStream;
import org.apache.pdfbox.pdmodel.PDResources;
import org.apache.pdfbox.pdmodel.common.PDRectangle;
import org.apache.pdfbox.pdmodel.graphics.form.PDFormXObject;
import org.apache.pdfbox.pdmodel.graphics.image.LosslessFactory;
import org.apache.pdfbox.pdmodel.graphics.image.PDImageXObject;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;

import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.redact.pii.XmpRedactor;

/**
 * Regression for metadata redaction on streams. Image and form XObjects carry
 * their own /Metadata streams; qpdf reports them as streams, not dictionaries,
 * so the collector must inspect the stream dictionary instead of skipping them.
 */
@EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
class StreamMetadataRedactionTest {

    private static final String SECRET = "John Smith";
    private static final String KEEP = "Retained metadata";

    private static byte[] xmp() {
        String xml = "<?xpacket begin=\"\uFEFF\" id=\"W5M0MpCehiHzreSzNTczkc9d\"?>"
                + "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\"><rdf:RDF "
                + "xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
                + "<rdf:Description rdf:about=\"\" "
                + "xmlns:dc=\"http://purl.org/dc/elements/1.1/\">"
                + "<dc:creator><rdf:Seq><rdf:li>" + SECRET + "</rdf:li></rdf:Seq></dc:creator>"
                + "<dc:title><rdf:Alt><rdf:li xml:lang=\"x-default\">" + KEEP
                + "</rdf:li></rdf:Alt></dc:title>"
                + "<rdf:Description rdf:about=\"https://example.test/keep\">"
                + "<rdf:Description xmlns:evil=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\""
                + " evil:about=\"Structural value\">"
                + "<rdf:Description xmlns:evil=\"urn:not-rdf\" evil:about=\"" + SECRET + "\"/>"
                + "</rdf:Description></rdf:Description>"
                + "</rdf:Description></rdf:RDF></x:xmpmeta>"
                + "<!-- " + SECRET + " in an XML comment -->"
                + "<?xpacket end=\"w\"?>";
        return xml.getBytes(StandardCharsets.UTF_8);
    }

    private static COSStream metadata(PDDocument doc) throws Exception {
        COSStream stream = new COSStream();
        stream.setItem(COSName.TYPE, COSName.getPDFName("Metadata"));
        stream.setItem(COSName.SUBTYPE, COSName.getPDFName("XML"));
        try (var out = stream.createOutputStream()) {
            out.write(xmp());
        }
        return stream;
    }

    private static byte[] pdfWithStreamMetadata() throws Exception {
        try (PDDocument doc = new PDDocument()) {
            PDPage page = new PDPage(new PDRectangle(100, 100));
            doc.addPage(page);
            PDResources resources = new PDResources();

            PDImageXObject image = LosslessFactory.createFromImage(
                    doc, new BufferedImage(2, 2, BufferedImage.TYPE_INT_RGB));
            COSStream imageMetadata = metadata(doc);
            image.getCOSObject().setItem(COSName.METADATA, imageMetadata);
            // A second key to the same stream: rewriting only /Metadata would
            // leave this alias holding the unredacted packet.
            image.getCOSObject().setItem(COSName.getPDFName("PrivateXmpCopy"), imageMetadata);
            resources.put(COSName.getPDFName("Im1"), image);

            PDFormXObject form = new PDFormXObject(doc);
            form.setBBox(new PDRectangle(10, 10));
            form.setResources(new PDResources());
            form.getCOSObject().setItem(COSName.METADATA, metadata(doc));
            resources.put(COSName.getPDFName("Fm1"), form);

            page.setResources(resources);
            try (PDPageContentStream content = new PDPageContentStream(doc, page)) {
                content.drawImage(image, 10, 10, 20, 20);
                content.saveGraphicsState();
                content.transform(org.apache.pdfbox.util.Matrix.getTranslateInstance(40, 40));
                content.drawForm(form);
                content.restoreGraphicsState();
            }
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            doc.save(out);
            return out.toByteArray();
        }
    }

    private static String metadataText(COSDictionary owner, COSName key, String label)
            throws Exception {
        var raw = owner.getDictionaryObject(key);
        assertTrue(raw instanceof COSStream, label + " must remain a metadata stream");
        try (var in = ((COSStream) raw).createInputStream()) {
            return new String(in.readAllBytes(), StandardCharsets.UTF_8);
        }
    }

    private static void assertCleanMetadata(COSDictionary owner, COSName key, String label)
            throws Exception {
        String text = metadataText(owner, key, label);
        assertFalse(text.contains(SECRET), label + " still carries the secret");
        assertTrue(text.contains(KEEP), label + " lost the non-matching metadata value");
        assertTrue(text.contains("https://example.test/keep"),
                label + " lost the RDF structural rdf:about attribute");
        assertTrue(text.contains("Structural value"),
                label + " lost the scoped RDF structural attribute");
    }

    private static void assertNoSecret(PDDocument doc) throws Exception {
        PDResources resources = doc.getPage(0).getResources();

        // The image originally carried /Metadata and a second alias to the same
        // stream. Both keys must exist and both must be clean; a deleted key
        // used to make this helper skip the assertion entirely.
        var imageObject = resources.getXObject(COSName.getPDFName("Im1"));
        assertTrue(imageObject instanceof PDImageXObject, "image XObject Im1 must survive");
        COSDictionary image = imageObject.getCOSObject();
        assertTrue(image.containsKey(COSName.getPDFName("PrivateXmpCopy")),
                "image alias /PrivateXmpCopy must survive");
        assertCleanMetadata(image, COSName.METADATA, "Im1 /Metadata");
        assertCleanMetadata(image, COSName.getPDFName("PrivateXmpCopy"),
                "Im1 /PrivateXmpCopy");

        var formObject = resources.getXObject(COSName.getPDFName("Fm1"));
        assertTrue(formObject instanceof PDFormXObject, "form XObject Fm1 must survive");
        assertCleanMetadata(formObject.getCOSObject(), COSName.METADATA, "Fm1 /Metadata");
    }

    @Test
    void metadataWordsHonorCaseSetting() throws Exception {
        byte[] input = pdfWithStreamMetadata();
        try (PdfDocument doc = PdfDocument.open(input)) {
            assertTrue(XmpRedactor.redactWords(doc, List.of("john smith"), false) > 0,
                    "case-insensitive metadata word must redact Author");
        }
        try (PdfDocument doc = PdfDocument.open(input)) {
            assertEquals(0, XmpRedactor.redactWords(doc, List.of("john smith"), true),
                    "case-sensitive metadata word must not match John Smith");
        }
    }

    @Test
    void structuralRdfAttributesRemainWhenMatching() throws Exception {
        byte[] input = pdfWithStreamMetadata();
        byte[] output;
        try (PdfDocument doc = PdfDocument.open(input)) {
            assertEquals(0, XmpRedactor.redactPatterns(
                            doc, true, "Structural value", "https://example\\.test/keep"),
                    "RDF structural attributes must not be treated as metadata values");
            output = doc.saveBytes();
        }
        try (PDDocument doc = Loader.loadPDF(output)) {
            var image = doc.getPage(0).getResources().getXObject(COSName.getPDFName("Im1"));
            COSDictionary dictionary = image.getCOSObject();
            String text = metadataText(dictionary, COSName.METADATA, "Im1 /Metadata");
            assertTrue(text.contains("Structural value"),
                    "scoped RDF structural value was removed");
            assertTrue(text.contains("https://example.test/keep"),
                    "RDF structural rdf:about was removed");
        }
    }

    @Test
    void redactsMetadataOnImageAndFormStreams() throws Exception {
        byte[] input = pdfWithStreamMetadata();
        byte[] output;
        try (PdfDocument doc = PdfDocument.open(input)) {
            int redacted = XmpRedactor.redactWords(doc, List.of(SECRET));
            assertTrue(redacted > 0, "expected stream metadata to be redacted");
            output = doc.saveBytes();
        }
        try (PDDocument doc = Loader.loadPDF(output)) {
            assertNoSecret(doc);
        }
    }

    @Test
    void regexMetadataHonorsCaseMode() throws Exception {
        byte[] input = pdfWithStreamMetadata();
        byte[] output;
        try (PdfDocument doc = PdfDocument.open(input)) {
            int redacted = XmpRedactor.redactPatterns(doc, false, "john sm.th");
            assertTrue(redacted > 0, "case-insensitive regex must match metadata");
            output = doc.saveBytes();
        }
        try (PdfDocument doc = PdfDocument.open(input)) {
            assertEquals(0, XmpRedactor.redactPatterns(doc, true, "john sm.th"),
                    "case-sensitive regex must not match John Smith");
        }
        try (PDDocument doc = Loader.loadPDF(output)) {
            assertNoSecret(doc);
        }
    }
}
