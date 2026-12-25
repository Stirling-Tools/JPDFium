package stirling.software.jpdfium.doc;

import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.common.PDRectangle;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;
import org.junit.jupiter.api.io.TempDir;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Locale;

import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.transform.PdfPageGeometry;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

/** Rotation semantics for {@link PdfPageGeometry#rotateAll}. */
@EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
class PageGeometryRotationTest {

    @Test
    void rotateAllSetsAbsoluteRotation() throws Exception {
        Path input = Path.of(getClass().getResource("/pdfs/general/minimal.pdf").toURI());
        try (PdfDocument doc = PdfDocument.open(input)) {
            PdfPageGeometry.rotateAll(doc, 90);
            assertEquals(90, PdfPageGeometry.getRotation(doc, 0));
            PdfPageGeometry.rotateAll(doc, 270);
            assertEquals(270, PdfPageGeometry.getRotation(doc, 0),
                    "rotateAll sets the requested angle instead of adding to the current one");
            PdfPageGeometry.rotateAll(doc, 0);
            assertEquals(0, PdfPageGeometry.getRotation(doc, 0));
        }
    }

    @Test
    void rotateAllRejectsNonRightAngles() throws Exception {
        Path input = Path.of(getClass().getResource("/pdfs/general/minimal.pdf").toURI());
        try (PdfDocument doc = PdfDocument.open(input)) {
            assertThrows(IllegalArgumentException.class, () -> PdfPageGeometry.rotateAll(doc, 45));
            assertThrows(IllegalArgumentException.class, () -> PdfPageGeometry.rotateAllBy(doc, 45));
        }
    }

    @Test
    void rotateAllByAddsToEachPagesExistingRotation(@TempDir Path dir) throws Exception {
        Path input = dir.resolve("mixed-rotations.pdf");
        try (PDDocument pdf = new PDDocument()) {
            for (int rotation : new int[] {0, 90, 180, 270}) {
                PDPage page = new PDPage(new PDRectangle(200, 300));
                page.setRotation(rotation);
                pdf.addPage(page);
            }
            pdf.save(input.toFile());
        }
        try (PdfDocument doc = PdfDocument.open(input)) {
            assertEquals(4, doc.pageCount());
            PdfPageGeometry.rotateAllBy(doc, 90);
            assertEquals(90, PdfPageGeometry.getRotation(doc, 0));
            assertEquals(180, PdfPageGeometry.getRotation(doc, 1));
            assertEquals(270, PdfPageGeometry.getRotation(doc, 2));
            assertEquals(0, PdfPageGeometry.getRotation(doc, 3));
            PdfPageGeometry.rotateAllBy(doc, -90);
            assertEquals(0, PdfPageGeometry.getRotation(doc, 0));
            assertEquals(90, PdfPageGeometry.getRotation(doc, 1));
            assertEquals(180, PdfPageGeometry.getRotation(doc, 2));
            assertEquals(270, PdfPageGeometry.getRotation(doc, 3));
            assertTrue(doc.isContentModified(), "a bulk rotation is a content edit");

            PdfPageGeometry.rotateAll(doc, 180);
            for (int i = 0; i < doc.pageCount(); i++) {
                assertEquals(180, PdfPageGeometry.getRotation(doc, i),
                        "rotateAll still sets an absolute angle on page " + i);
            }
        }
    }

    @Test
    void getRotationRejectsInvalidPagesAndClosedDocuments() throws Exception {
        Path input = Path.of(getClass().getResource("/pdfs/general/minimal.pdf").toURI());
        try (PdfDocument doc = PdfDocument.open(input)) {
            assertThrows(JPDFiumException.class, () -> PdfPageGeometry.getRotation(doc, -1));
            assertThrows(JPDFiumException.class,
                    () -> PdfPageGeometry.getRotation(doc, doc.pageCount()));
        }
        PdfDocument closed = PdfDocument.open(input);
        closed.close();
        assertThrows(IllegalStateException.class, () -> PdfPageGeometry.getRotation(closed, 0));
    }

    @Test
    void bulkRotationRequiresReopeningRetainedPageHandles(@TempDir Path dir) throws Exception {
        Path input = dir.resolve("non-square.pdf");
        try (PDDocument pdf = new PDDocument()) {
            pdf.addPage(new PDPage(new PDRectangle(200, 300)));
            pdf.save(input.toFile());
        }
        try (PdfDocument doc = PdfDocument.open(input);
             PdfPage retained = doc.page(0)) {
            assertEquals(200f, retained.size().width(), 0.01f);
            assertEquals(300f, retained.size().height(), 0.01f);
            PdfPageGeometry.rotateAll(doc, 90);
            assertEquals(1, retained.rotation(), "a retained handle reports the new quarter turn");
            try (PdfPage reopened = doc.page(0)) {
                assertEquals(300f, reopened.size().width(), 0.01f,
                        "a reopened page must report the rotated width");
                assertEquals(200f, reopened.size().height(), 0.01f,
                        "a reopened page must report the rotated height");
                assertEquals(200f, retained.size().width(), 0.01f,
                        "a retained handle keeps its cached width until reopened");
                assertEquals(300f, retained.size().height(), 0.01f,
                        "a retained handle keeps its cached height until reopened");
            }
        }
    }

    @Test
    void rotateAllRejectsMalformedPageTreeEntryBeforeMutating(@TempDir Path dir) throws Exception {
        for (boolean localMediaBox : new boolean[] {false, true}) {
            Path input = dir.resolve("malformed-" + localMediaBox + ".pdf");
            Files.write(input, malformedPageTreePdf(localMediaBox));
            try (PdfDocument doc = PdfDocument.open(input)) {
                assertEquals(2, doc.pageCount());
                assertThrows(JPDFiumException.class, () -> PdfPageGeometry.rotateAll(doc, 90));
                assertEquals(0, PdfPageGeometry.getRotation(doc, 0),
                        "a rejected preflight must leave earlier pages unrotated ("
                                + localMediaBox + ")");
            }
        }
    }

    private static byte[] malformedPageTreePdf(boolean localMediaBox) throws IOException {
        String malformedEntry = "<< /Type /Pages /Rotate 0"
                + (localMediaBox ? " /MediaBox [0 0 100 100]" : "") + " >>";
        String[] objects = {
            "<< /Type /Catalog /Pages 2 0 R >>",
            "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 /MediaBox [0 0 100 100] >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] >>",
            malformedEntry
        };
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        out.write("%PDF-1.4\n".getBytes(StandardCharsets.US_ASCII));
        int[] offsets = new int[objects.length];
        for (int i = 0; i < objects.length; i++) {
            offsets[i] = out.size();
            out.write(((i + 1) + " 0 obj\n" + objects[i] + "\nendobj\n")
                    .getBytes(StandardCharsets.US_ASCII));
        }
        int xref = out.size();
        StringBuilder table = new StringBuilder("xref\n0 " + (objects.length + 1) + "\n"
                + "0000000000 65535 f \n");
        for (int offset : offsets) {
            table.append(String.format(Locale.ROOT, "%010d 00000 n \n", offset));
        }
        table.append("trailer\n<< /Size ").append(objects.length + 1)
                .append(" /Root 1 0 R >>\nstartxref\n").append(xref).append("\n%%EOF\n");
        out.write(table.toString().getBytes(StandardCharsets.US_ASCII));
        return out.toByteArray();
    }

    @Test
    void rotateAllNormalizesNegativeAngles() throws Exception {
        Path input = Path.of(getClass().getResource("/pdfs/general/minimal.pdf").toURI());
        try (PdfDocument doc = PdfDocument.open(input)) {
            PdfPageGeometry.rotateAll(doc, -90);
            assertEquals(270, PdfPageGeometry.getRotation(doc, 0));
            PdfPageGeometry.rotateAll(doc, 360);
            assertEquals(0, PdfPageGeometry.getRotation(doc, 0));
        }
    }
}
