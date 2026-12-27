package stirling.software.jpdfium.doc;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.io.ByteArrayOutputStream;
import java.util.Calendar;
import java.util.List;
import java.util.Optional;
import org.apache.pdfbox.Loader;
import org.apache.pdfbox.pdmodel.PDDocument;
import org.apache.pdfbox.pdmodel.PDPage;
import org.apache.pdfbox.pdmodel.interactive.digitalsignature.ExternalSigningSupport;
import org.apache.pdfbox.pdmodel.interactive.digitalsignature.PDSignature;
import org.apache.pdfbox.pdmodel.interactive.digitalsignature.SignatureOptions;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfSystemProperty;
import stirling.software.jpdfium.PdfDocument;

@EnabledIfSystemProperty(named = "jpdfium.integration", matches = "true")
class PdfSignaturesContentsTest {

    @Test
    void returnsExactContentsBelowAndAboveScratchSizeWithReusedScratch() throws Exception {
        byte[] smallSig = patternBytes(512, 0x31);
        byte[] largeSig = patternBytes(1536, 0x5A);
        byte[] pdf = buildTwoSignaturePdf(largeSig, smallSig);

        try (PdfDocument doc = PdfDocument.open(pdf)) {
            assertEquals(2, PdfSignatures.count(doc.rawHandle()));

            // Single list() call reuses one scratch buffer across both signatures:
            // large first, then small.
            List<Signature> signatures = PdfSignatures.list(doc.rawHandle());
            assertEquals(2, signatures.size());
            assertEquals(0, signatures.get(0).index());
            assertEquals(1, signatures.get(1).index());

            assertArrayEquals(largeSig, signatures.get(0).contents());
            assertArrayEquals(smallSig, signatures.get(1).contents());

            assertEquals(Optional.of("adbe.pkcs7.detached"), signatures.get(0).subFilter());
            assertEquals(Optional.of("adbe.pkcs7.detached"), signatures.get(1).subFilter());
            assertEquals(Optional.of("First Signature With A Longer Reason"),
                    signatures.get(0).reason());
            assertEquals(Optional.of("Second"), signatures.get(1).reason());
            assertTrue(signatures.get(0).signingTime().isPresent());
            assertTrue(signatures.get(1).signingTime().isPresent());
        }
    }

    private static byte[] patternBytes(int length, int seed) {
        byte[] out = new byte[length];
        for (int i = 0; i < length; i++) {
            out[i] = (byte) ((seed + i * 7) & 0xFF);
        }
        return out;
    }

    private static byte[] buildTwoSignaturePdf(byte[] firstSig, byte[] secondSig) throws Exception {
        byte[] basePdf;
        try (PDDocument empty = new PDDocument();
                ByteArrayOutputStream baseOut = new ByteArrayOutputStream()) {
            empty.addPage(new PDPage());
            empty.addPage(new PDPage());
            empty.save(baseOut);
            basePdf = baseOut.toByteArray();
        }
        byte[] firstSigned = signIncrementally(
                basePdf, "First Signer", "First Signature With A Longer Reason", firstSig);
        return signIncrementally(firstSigned, "Second Signer", "Second", secondSig);
    }

    private static byte[] signIncrementally(byte[] pdf, String name, String reason,
                                            byte[] signatureBytes) throws Exception {
        try (PDDocument doc = Loader.loadPDF(pdf);
                ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            PDSignature sig = new PDSignature();
            sig.setFilter(PDSignature.FILTER_ADOBE_PPKLITE);
            sig.setSubFilter(PDSignature.SUBFILTER_ADBE_PKCS7_DETACHED);
            sig.setName(name);
            sig.setReason(reason);
            sig.setSignDate(Calendar.getInstance());
            try (SignatureOptions options = new SignatureOptions()) {
                options.setPreferredSignatureSize(signatureBytes.length);
                doc.addSignature(sig, options);
                ExternalSigningSupport external = doc.saveIncrementalForExternalSigning(out);
                external.getContent().readAllBytes();
                external.setSignature(signatureBytes);
            }
            return out.toByteArray();
        }
    }
}
