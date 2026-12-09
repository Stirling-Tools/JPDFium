package stirling.software.jpdfium.redact;

import static org.junit.jupiter.api.Assertions.assertFalse;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;

import org.apache.pdfbox.Loader;
import org.apache.pdfbox.cos.COSArray;
import org.apache.pdfbox.cos.COSDictionary;
import org.apache.pdfbox.cos.COSInteger;
import org.apache.pdfbox.cos.COSName;
import org.apache.pdfbox.cos.COSObjectKey;
import org.apache.pdfbox.cos.COSStream;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDFormContentStream;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.PDPageContentStream;
import org.apache.pdfbox.pdmodel.PDResources;
import org.apache.pdfbox.pdmodel.common.PDNumberTreeNode;
import org.apache.pdfbox.pdmodel.common.PDRectangle;
import org.apache.pdfbox.pdmodel.documentinterchange.logicalstructure.PDStructureElement;
import org.apache.pdfbox.pdmodel.documentinterchange.logicalstructure.PDStructureTreeRoot;
import org.apache.pdfbox.pdmodel.documentinterchange.markedcontent.PDPropertyList;
import org.apache.pdfbox.pdmodel.font.PDType1Font;
import org.apache.pdfbox.pdmodel.font.Standard14Fonts;
import org.apache.pdfbox.pdmodel.graphics.form.PDFormXObject;
import org.apache.pdfbox.pdmodel.interactive.documentnavigation.outline.PDDocumentOutline;
import org.apache.pdfbox.pdmodel.interactive.documentnavigation.outline.PDOutlineItem;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;
import org.junit.jupiter.api.io.TempDir;

import stirling.software.jpdfium.model.Rect;

@EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
class TaggedFormRedactTest {

    private static final String LINE = "Call SECRET today";

    @Test
    void redactedFormTextIsNotKeptAliveByTheStructureTree() throws Exception {
        byte[] out;
        try (RedactionSession session = RedactionSession.open(formTaggedPdf())) {
            session.markRegion(0, Rect.of(60f, 662f, 300f, 24f), 0xFF000000);
            session.commitAll();
            out = session.saveBytes();
        }
        assertNoStreamHoldsSecret(out);
    }

    @Test
    void fileSaveAlsoDropsTheUndrawnFormStream(@TempDir Path dir) throws Exception {
        Path target = dir.resolve("redacted.pdf");
        try (RedactionSession session = RedactionSession.open(formTaggedPdf())) {
            session.markRegion(0, Rect.of(60f, 662f, 300f, 24f), 0xFF000000);
            session.commitAll();
            session.save(target);
        }
        assertNoStreamHoldsSecret(Files.readAllBytes(target));
    }

    @Test
    void outlineLinkIntoTheTreeDoesNotKeepTheFormAlive() throws Exception {
        byte[] out;
        try (RedactionSession session = RedactionSession.open(formTaggedPdf(true))) {
            session.markRegion(0, Rect.of(60f, 662f, 300f, 24f), 0xFF000000);
            session.commitAll();
            out = session.saveBytes();
        }
        assertNoStreamHoldsSecret(out);
    }

    private static void assertNoStreamHoldsSecret(byte[] out) throws IOException {
        try (PDDocument doc = Loader.loadPDF(out)) {
            for (COSObjectKey key : new ArrayList<>(doc.getDocument().getXrefTable().keySet())) {
                if (doc.getDocument().getObjectFromPool(key).getObject() instanceof COSStream stream) {
                    try (InputStream in = stream.createInputStream()) {
                        String text = new String(in.readAllBytes(), StandardCharsets.ISO_8859_1);
                        assertFalse(text.contains("SECRET"), "object " + key + " still holds SECRET");
                    }
                }
            }
        }
    }

    private static byte[] formTaggedPdf() throws IOException {
        return formTaggedPdf(false);
    }

    private static byte[] formTaggedPdf(boolean outlineToElement) throws IOException {
        try (PDDocument doc = new PDDocument()) {
            PDPage page = new PDPage(PDRectangle.LETTER);
            doc.addPage(page);
            PDStructureTreeRoot root = new PDStructureTreeRoot();
            doc.getDocumentCatalog().setStructureTreeRoot(root);
            PDStructureElement document = new PDStructureElement("Document", root);
            root.appendKid(document);

            PDFormXObject form = new PDFormXObject(doc);
            form.setBBox(PDRectangle.LETTER);
            form.setResources(new PDResources());
            form.setStructParents(1);
            COSDictionary props = new COSDictionary();
            props.setInt(COSName.MCID, 0);
            try (PDFormContentStream cs = new PDFormContentStream(form)) {
                cs.beginMarkedContent(COSName.P, PDPropertyList.create(props));
                cs.beginText();
                cs.setFont(new PDType1Font(Standard14Fonts.FontName.HELVETICA), 12f);
                cs.newLineAtOffset(72f, 670f);
                cs.showText(LINE);
                cs.endText();
                cs.endMarkedContent();
            }
            try (PDPageContentStream cs = new PDPageContentStream(doc, page)) {
                cs.drawForm(form);
            }

            PDStructureElement p = new PDStructureElement("P", document);
            p.setPage(page);
            COSDictionary mcr = new COSDictionary();
            mcr.setItem(COSName.TYPE, COSName.getPDFName("MCR"));
            mcr.setItem(COSName.getPDFName("Stm"), form.getCOSObject());
            mcr.setItem(COSName.PG, page.getCOSObject());
            mcr.setInt(COSName.MCID, 0);
            COSArray k = new COSArray();
            k.add(mcr);
            p.getCOSObject().setItem(COSName.K, k);
            document.appendKid(p);

            COSArray parents = new COSArray();
            parents.add(p);
            PDNumberTreeNode parentTree = new PDNumberTreeNode(PDStructureElement.class);
            COSArray nums = new COSArray();
            nums.add(COSInteger.ONE);
            nums.add(parents);
            parentTree.getCOSObject().setItem(COSName.NUMS, nums);
            root.setParentTree(parentTree);
            root.getCOSObject().setInt(COSName.getPDFName("ParentTreeNextKey"), 2);
            if (outlineToElement) {
                PDDocumentOutline outline = new PDDocumentOutline();
                PDOutlineItem item = new PDOutlineItem();
                item.setTitle("Paragraph");
                item.getCOSObject().setItem(COSName.getPDFName("SE"), p);
                outline.addLast(item);
                doc.getDocumentCatalog().setDocumentOutline(outline);
            }
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            doc.save(out);
            return out.toByteArray();
        }
    }
}
