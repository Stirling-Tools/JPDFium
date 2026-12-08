package stirling.software.jpdfium.redact;

import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.awt.image.BufferedImage;
import java.io.ByteArrayOutputStream;
import java.nio.charset.StandardCharsets;
import java.util.List;

import org.apache.pdfbox.Loader;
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

    private static byte[] xmp() {
        String xml = "<?xpacket begin=\"\uFEFF\" id=\"W5M0MpCehiHzreSzNTczkc9d\"?>"
                + "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\"><rdf:RDF "
                + "xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
                + "<rdf:Description rdf:about=\"\" "
                + "xmlns:dc=\"http://purl.org/dc/elements/1.1/\">"
                + "<dc:creator><rdf:Seq><rdf:li>" + SECRET + "</rdf:li></rdf:Seq></dc:creator>"
                + "</rdf:Description></rdf:RDF></x:xmpmeta>"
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

    private static void assertNoSecret(PDDocument doc) throws Exception {
        PDResources resources = doc.getPage(0).getResources();
        for (COSName name : resources.getXObjectNames()) {
            var xobject = resources.getXObject(name);
            for (COSName key : new COSName[] {COSName.METADATA, COSName.getPDFName("PrivateXmpCopy")}) {
                var raw = xobject.getCOSObject().getDictionaryObject(key);
                if (!(raw instanceof COSStream stream)) continue;
                byte[] bytes;
                try (var in = stream.createInputStream()) {
                    bytes = in.readAllBytes();
                }
                assertFalse(new String(bytes, StandardCharsets.UTF_8).contains(SECRET),
                        key.getName() + " on " + name.getName() + " still carries the secret");
            }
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
}
