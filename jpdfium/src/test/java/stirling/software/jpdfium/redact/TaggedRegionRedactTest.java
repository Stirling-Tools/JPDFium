package stirling.software.jpdfium.redact;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertSame;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Deque;
import java.util.List;
import java.util.Map;
import java.util.TreeMap;
import java.util.zip.DeflaterOutputStream;

import org.apache.pdfbox.Loader;
import org.apache.pdfbox.contentstream.operator.Operator;
import org.apache.pdfbox.cos.COSArray;
import org.apache.pdfbox.cos.COSBase;
import org.apache.pdfbox.cos.COSDictionary;
import org.apache.pdfbox.cos.COSInteger;
import org.apache.pdfbox.cos.COSName;
import org.apache.pdfbox.cos.COSNumber;
import org.apache.pdfbox.pdfparser.PDFStreamParser;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.PDPageContentStream;
import org.apache.pdfbox.pdmodel.PDResources;
import org.apache.pdfbox.pdmodel.common.PDNumberTreeNode;
import org.apache.pdfbox.pdmodel.common.PDRectangle;
import org.apache.pdfbox.pdmodel.documentinterchange.logicalstructure.PDStructureElement;
import org.apache.pdfbox.pdmodel.documentinterchange.logicalstructure.PDStructureNode;
import org.apache.pdfbox.pdmodel.documentinterchange.logicalstructure.PDStructureTreeRoot;
import org.apache.pdfbox.pdmodel.documentinterchange.markedcontent.PDPropertyList;
import org.apache.pdfbox.pdmodel.font.PDType1Font;
import org.apache.pdfbox.pdmodel.font.Standard14Fonts;
import org.apache.pdfbox.pdmodel.graphics.image.PDImageXObject;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;

import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.model.Rect;

@EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
class TaggedRegionRedactTest {

    private static final PDType1Font FONT = new PDType1Font(Standard14Fonts.FontName.HELVETICA);
    private static final float SIZE = 12f;
    private static final float LEFT = 72f;
    private static final String CUT_LINE = "Please redact SECRET now";
    private static final String DESCRIBED_LINE = "Call SECRET today";

    @Test
    void textLeftOnEitherSideOfARegionKeepsItsTag() throws Exception {
        byte[] out = redactRegion(wordRect("Please redact ", "SECRET", 700f));
        try (PDDocument doc = Loader.loadPDF(out)) {
            List<Integer> textMcids = textShowMcids(doc.getPage(0));
            assertEquals(List.of(0, 0, 1, 2), textMcids);
        }
    }

    @Test
    void removedTextTakesItsReplacementTextWithIt() throws Exception {
        byte[] out = redactRegion(Rect.of(60f, 662f, 300f, 24f));
        try (PDDocument doc = Loader.loadPDF(out)) {
            PDStructureTreeRoot root = doc.getDocumentCatalog().getStructureTreeRoot();
            List<PDStructureElement> elements = new ArrayList<>();
            collect(root, elements);
            assertEquals(4, elements.stream().filter(e -> !"Figure".equals(e.getStructureType())).count(),
                    "structure elements are kept");
            for (PDStructureElement e : elements) {
                assertNull(e.getActualText(), e.getStructureType() + " still has ActualText");
            }
            PDResources res = doc.getPage(0).getResources();
            for (COSName name : res.getPropertiesNames()) {
                PDPropertyList props = res.getProperties(name);
                assertFalse(props.getCOSObject().containsKey(COSName.ACTUAL_TEXT),
                        "marked-content properties still have ActualText");
            }
            assertEquals(List.of(0, 2), textShowMcids(doc.getPage(0)));
        }
    }

    @Test
    void untouchedReplacementTextSurvives() throws Exception {
        byte[] out = redactRegion(wordRect("Please redact ", "SECRET", 700f));
        try (PDDocument doc = Loader.loadPDF(out)) {
            List<PDStructureElement> elements = new ArrayList<>();
            collect(doc.getDocumentCatalog().getStructureTreeRoot(), elements);
            assertTrue(elements.stream().anyMatch(e -> DESCRIBED_LINE.equals(e.getActualText())));
        }
    }

    @Test
    void regionCoverIsAnnouncedAfterTheTextItHides() throws Exception {
        assertCoverAnnouncedAfterMcid0(redactRegion(wordRect("Please redact ", "SECRET", 700f)));
    }

    @Test
    void wordCoverIsAnnouncedAfterTheTextItHides() throws Exception {
        RedactOptions options = RedactOptions.builder()
                .addWord("redact")
                .boxColor(0xFF000000)
                .removeContent(true)
                .build();
        try (PdfDocument doc = PdfDocument.open(taggedPdf())) {
            RedactResult result = PdfRedactor.redact(doc, options);
            assertEquals(1, result.totalMatches());
            assertCoverAnnouncedAfterMcid0(result.document().saveBytes());
        }
    }

    @Test
    void coverPointsAtItsPageWhenGrayCompactionRenumbersObjects() throws Exception {
        byte[] out;
        try (RedactionSession session = RedactionSession.open(sparseTaggedGrayPdf())) {
            session.markRegion(0, wordRect("Please redact ", "SECRET", 700f), 0xFF000000);
            session.markRegion(0, Rect.of(300f, 200f, 100f, 100f), 0xFF000000);
            session.commitAll();
            out = session.saveBytes();
        }
        try (PDDocument doc = Loader.loadPDF(out)) {
            PDPage page = doc.getPage(0);
            PDResources res = page.getResources();
            PDImageXObject image = (PDImageXObject) res.getXObject(res.getXObjectNames().iterator().next());
            assertEquals("DeviceGray", image.getColorSpace().getName(), "gray compaction ran");

            List<PDStructureElement> elements = new ArrayList<>();
            collect(doc.getDocumentCatalog().getStructureTreeRoot(), elements);
            List<PDStructureElement> figures = elements.stream()
                    .filter(e -> "Figure".equals(e.getStructureType()))
                    .toList();
            assertEquals(1, figures.size());
            COSDictionary figure = figures.get(0).getCOSObject();
            assertSame(page.getCOSObject(), figure.getDictionaryObject(COSName.PG));
            int coverMcid = ((COSNumber) figure.getDictionaryObject(COSName.K)).intValue();
            COSArray owners = parentTreeEntry(doc, page.getCOSObject().getInt(COSName.STRUCT_PARENTS));
            assertEquals(figure, owners.getObject(coverMcid));
            assertTrue(fillMcids(page).contains(coverMcid));
        }
    }


    // Identity comparison intended: the figure object itself must be the kid.
    @SuppressWarnings("ReferenceEquality")
    private static void assertCoverAnnouncedAfterMcid0(byte[] pdf) throws IOException {
        try (PDDocument doc = Loader.loadPDF(pdf)) {
            PDStructureTreeRoot root = doc.getDocumentCatalog().getStructureTreeRoot();
            List<PDStructureElement> elements = new ArrayList<>();
            collect(root, elements);
            List<PDStructureElement> figures = elements.stream()
                    .filter(e -> "Figure".equals(e.getStructureType()))
                    .toList();
            assertEquals(1, figures.size());
            PDStructureElement figure = figures.get(0);
            assertEquals("Redacted", figure.getAlternateDescription());

            COSArray kids = (COSArray) figure.getParent().getCOSObject().getDictionaryObject(COSName.K);
            int anchorAt = -1;
            int figureAt = -1;
            for (int i = 0; i < kids.size(); i++) {
                COSBase kid = kids.getObject(i);
                if (kid instanceof COSInteger n && n.intValue() == 0) anchorAt = i;
                if (kid == figure.getCOSObject()) figureAt = i;
            }
            assertTrue(anchorAt >= 0, "the text keeps its structure reference");
            assertEquals(anchorAt + 1, figureAt, "figure follows the text it hides");

            int coverMcid = ((COSNumber) figure.getCOSObject().getDictionaryObject(COSName.K)).intValue();
            COSArray nums = (COSArray) root.getParentTree().getCOSObject().getDictionaryObject(COSName.NUMS);
            COSArray owners = (COSArray) nums.getObject(1);
            assertEquals(figure.getCOSObject(), owners.getObject(coverMcid));
            assertEquals(List.of(coverMcid), fillMcids(doc.getPage(0)));
        }
    }

    private static byte[] redactRegion(Rect rect) throws IOException {
        try (RedactionSession session = RedactionSession.open(taggedPdf())) {
            session.markRegion(0, rect, 0xFF000000);
            session.commitAll();
            return session.saveBytes();
        }
    }

    private static Rect wordRect(String before, String word, float baseline)
            throws IOException {
        float x = LEFT + width(before);
        return Rect.of(x - 0.3f, baseline - 5f, width(word) + 0.6f, 18f);
    }

    private static float width(String s) throws IOException {
        return FONT.getStringWidth(s) / 1000f * SIZE;
    }

    private static List<Integer> textShowMcids(PDPage page) throws IOException {
        List<Object> tokens = new PDFStreamParser(page).parse();
        Deque<Integer> open = new ArrayDeque<>();
        List<COSBase> operands = new ArrayList<>();
        List<Integer> mcids = new ArrayList<>();
        PDResources res = page.getResources();
        for (Object token : tokens) {
            if (!(token instanceof Operator operator)) {
                operands.add((COSBase) token);
                continue;
            }
            switch (operator.getName()) {
                case "BMC" -> open.push(-1);
                case "BDC" -> open.push(mcid(operands.get(1), res));
                case "EMC" -> open.pop();
                case "Tj", "TJ", "'", "\"" -> {
                    assertFalse(open.isEmpty(), "text shown outside marked content");
                    mcids.add(open.peek());
                }
                default -> {}
            }
            operands.clear();
        }
        assertTrue(open.isEmpty(), "unbalanced marked content");
        return mcids;
    }

    private static List<Integer> fillMcids(PDPage page) throws IOException {
        Deque<Integer> open = new ArrayDeque<>();
        List<COSBase> operands = new ArrayList<>();
        List<Integer> mcids = new ArrayList<>();
        for (Object token : new PDFStreamParser(page).parse()) {
            if (!(token instanceof Operator operator)) {
                operands.add((COSBase) token);
                continue;
            }
            switch (operator.getName()) {
                case "BMC" -> open.push(-1);
                case "BDC" -> open.push(COSName.getPDFName("Figure").equals(operands.get(0))
                        ? mcid(operands.get(1), page.getResources())
                        : -1);
                case "EMC" -> open.pop();
                case "f", "F", "f*" -> {
                    if (open.isEmpty()) {
                        mcids.add(-1);
                    } else {
                        mcids.add(open.peek());
                    }
                }
                default -> {}
            }
            operands.clear();
        }
        return mcids;
    }

    private static int mcid(COSBase props, PDResources res) throws IOException {
        COSDictionary dict = props instanceof COSName name
                ? res.getProperties(name).getCOSObject()
                : (COSDictionary) props;
        COSBase id = dict.getDictionaryObject(COSName.MCID);
        return id instanceof COSNumber n ? n.intValue() : -1;
    }

    private static void collect(PDStructureNode node, List<PDStructureElement> out) {
        for (Object kid : node.getKids()) {
            if (kid instanceof PDStructureElement e) {
                out.add(e);
                collect(e, out);
            }
        }
    }

    private static byte[] taggedPdf() throws IOException {
        try (PDDocument doc = new PDDocument()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            doc.addPage(page);
            PDStructureTreeRoot root = new PDStructureTreeRoot();
            doc.getDocumentCatalog().setStructureTreeRoot(root);
            PDStructureElement document = new PDStructureElement("Document", root);
            root.appendKid(document);
            COSArray parents = new COSArray();
            try (PDPageContentStream cs = new PDPageContentStream(doc, page)) {
                tagged(cs, document, page, parents, 0, null, CUT_LINE, 700f);
                tagged(cs, document, page, parents, 1, DESCRIBED_LINE, DESCRIBED_LINE, 670f);
                tagged(cs, document, page, parents, 2, null, "Keep this line", 640f);
            }
            page.getCOSObject().setInt(COSName.STRUCT_PARENTS, 0);
            PDNumberTreeNode parentTree = new PDNumberTreeNode(PDStructureElement.class);
            COSArray nums = new COSArray();
            nums.add(COSInteger.ZERO);
            nums.add(parents);
            parentTree.getCOSObject().setItem(COSName.NUMS, nums);
            root.setParentTree(parentTree);
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            doc.save(out);
            return out.toByteArray();
        }
    }

    private static void tagged(PDPageContentStream cs, PDStructureElement parent, PDPage page,
            COSArray parents, int mcid, String actualText, String text, float baseline)
            throws IOException {
        PDStructureElement p = new PDStructureElement("P", parent);
        p.setPage(page);
        p.getCOSObject().setItem(COSName.K, COSInteger.get(mcid));
        parent.appendKid(p);
        parents.add(p);
        COSDictionary props = new COSDictionary();
        props.setInt(COSName.MCID, mcid);
        if (actualText != null) {
            p.setActualText(actualText);
            props.setString(COSName.ACTUAL_TEXT, actualText);
        }
        cs.beginMarkedContent(COSName.P, PDPropertyList.create(props));
        cs.beginText();
        cs.setFont(FONT, SIZE);
        cs.newLineAtOffset(LEFT, baseline);
        cs.showText(text);
        cs.endText();
        cs.endMarkedContent();
    }

    private static COSArray parentTreeEntry(PDDocument doc, int key) {
        PDStructureTreeRoot root = doc.getDocumentCatalog().getStructureTreeRoot();
        COSArray nums = (COSArray) root.getParentTree().getCOSObject().getDictionaryObject(COSName.NUMS);
        for (int i = 0; i + 1 < nums.size(); i += 2) {
            if (((COSNumber) nums.getObject(i)).intValue() == key) return (COSArray) nums.getObject(i + 1);
        }
        throw new AssertionError("no ParentTree entry " + key);
    }

    private static byte[] sparseTaggedGrayPdf() throws IOException {
        byte[] gray = new byte[100 * 100];
        for (int i = 0; i < gray.length; i++) gray[i] = (byte) ((i / 100) < 50 ? 0x40 : 0xC0);
        ByteArrayOutputStream packed = new ByteArrayOutputStream();
        try (DeflaterOutputStream deflate = new DeflaterOutputStream(packed)) {
            deflate.write(gray);
        }
        String content = "/P <</MCID 0>> BDC BT /F1 12 Tf 72 700 Td (" + CUT_LINE + ") Tj ET EMC\n"
                + "/Artifact BMC q 200 0 0 200 300 100 cm /Im0 Do Q EMC\n";

        Map<Integer, byte[]> objects = new TreeMap<>();
        objects.put(1, latin1("<< /Type /Catalog /Pages 9 0 R /StructTreeRoot 25 0 R"
                + " /MarkInfo << /Marked true >> >>"));
        objects.put(9, latin1("<< /Type /Pages /Kids [40 0 R] /Count 1 >>"));
        objects.put(17, latin1("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"));
        objects.put(25, latin1("<< /Type /StructTreeRoot /K [26 0 R] /ParentTree 30 0 R"
                + " /ParentTreeNextKey 1 >>"));
        objects.put(26, latin1("<< /Type /StructElem /S /Document /P 25 0 R /K [27 0 R] >>"));
        objects.put(27, latin1("<< /Type /StructElem /S /P /P 26 0 R /Pg 40 0 R /K 0 >>"));
        objects.put(30, latin1("<< /Nums [0 [27 0 R]] >>"));
        objects.put(40, latin1("<< /Type /Page /Parent 9 0 R /MediaBox [0 0 612 792] /Resources"
                + " << /Font << /F1 17 0 R >> /XObject << /Im0 63 0 R >> >> /Contents 41 0 R"
                + " /StructParents 0 >>"));
        objects.put(41, stream("", latin1(content)));
        objects.put(63, stream("/Type /XObject /Subtype /Image /Width 100 /Height 100"
                + " /ColorSpace /DeviceGray /BitsPerComponent 8 /Filter /FlateDecode", packed.toByteArray()));

        ByteArrayOutputStream out = new ByteArrayOutputStream();
        out.writeBytes(latin1("%PDF-1.7\n"));
        Map<Integer, Integer> offsets = new TreeMap<>();
        for (Map.Entry<Integer, byte[]> e : objects.entrySet()) {
            offsets.put(e.getKey(), out.size());
            out.writeBytes(latin1(e.getKey() + " 0 obj\n"));
            out.writeBytes(e.getValue());
            out.writeBytes(latin1("\nendobj\n"));
        }
        int size = 64;
        int xref = out.size();
        StringBuilder sb = new StringBuilder("xref\n0 ").append(size).append('\n');
        for (int n = 0; n < size; n++) {
            Integer offset = offsets.get(n);
            sb.append(offset == null
                    ? "0000000000 65535 f \n"
                    : String.format("%010d 00000 n \n", offset));
        }
        sb.append("trailer\n<< /Size ").append(size).append(" /Root 1 0 R >>\nstartxref\n")
                .append(xref).append("\n%%EOF\n");
        out.writeBytes(latin1(sb.toString()));
        return out.toByteArray();
    }

    private static byte[] stream(String dict, byte[] data) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        out.writeBytes(latin1("<< " + dict + " /Length " + data.length + " >>\nstream\n"));
        out.writeBytes(data);
        out.writeBytes(latin1("\nendstream"));
        return out.toByteArray();
    }

    private static byte[] latin1(String s) {
        return s.getBytes(StandardCharsets.ISO_8859_1);
    }

}
