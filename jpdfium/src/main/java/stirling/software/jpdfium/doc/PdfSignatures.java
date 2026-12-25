package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.panama.FfmHelper;
import stirling.software.jpdfium.panama.JpdfiumLib;
import stirling.software.jpdfium.panama.SignatureBindings;
import stirling.software.jpdfium.util.NativeJsonParser;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Optional;
import stirling.software.jpdfium.exception.JPDFiumException;

/**
 * Inspect digital signatures in a PDF document.
 *
 * <p>PDFium provides read-only access to signatures - it cannot create or verify them.
 * For verification, extract the contents bytes and use a cryptographic library
 * (e.g., BouncyCastle) to validate the PKCS#7 data.
 *
 * <pre>{@code
 * try (var doc = PdfDocument.open(Path.of("signed.pdf"))) {
 *     MemorySegment rawDoc = JpdfiumLib.docRawHandle(doc.nativeHandle());
 *     List<Signature> sigs = PdfSignatures.list(rawDoc);
 *     for (Signature sig : sigs) {
 *         System.out.printf("  Signature %d: %s, time=%s%n",
 *             sig.index(), sig.subFilter().orElse("unknown"),
 *             sig.signingTime().orElse("unknown"));
 *     }
 * }
 * }</pre>
 */
public final class PdfSignatures {

    private PdfSignatures() {}

    /**
     * Returns the number of signatures in the document.
     */
    public static int count(MemorySegment rawDocSegment) {
        if (SignatureBindings.FPDF_GetSignatureCount == null) {
            return 0;
        }
        try {
            return (int) SignatureBindings.FPDF_GetSignatureCount.invokeExact(rawDocSegment);
        } catch (Throwable t) {
            throw new JPDFiumException("FPDF_GetSignatureCount failed", t);
        }
    }

    /**
     * List all signatures in the document.
     *
     * @param rawDocSegment raw FPDF_DOCUMENT segment
     * @return all signatures with their properties
     */
    public static List<Signature> list(MemorySegment rawDocSegment) {
        int signatureCount = count(rawDocSegment);
        if (signatureCount <= 0) return Collections.emptyList();

        try (Arena arena = Arena.ofConfined()) {
            List<Signature> result = new ArrayList<>(signatureCount);
            for (int i = 0; i < signatureCount; i++) {
                result.add(get(rawDocSegment, i, arena));
            }
            return Collections.unmodifiableList(result);
        }
    }

    /**
     * Get a specific signature by index.
     *
     * @param rawDocSegment raw FPDF_DOCUMENT segment
     * @param index         0-based signature index
     * @return the signature
     */
    public static Signature get(MemorySegment rawDocSegment, int index) {
        try (Arena arena = Arena.ofConfined()) {
            return get(rawDocSegment, index, arena);
        }
    }

    private static Signature get(MemorySegment rawDocSegment, int index, Arena arena) {
        MemorySegment signatureSegment;
        try {
            signatureSegment = (MemorySegment) SignatureBindings.FPDF_GetSignatureObject.invokeExact(rawDocSegment, index);
        } catch (Throwable t) {
            throw new JPDFiumException("FPDF_GetSignatureObject failed", t);
        }

        if (signatureSegment.equals(MemorySegment.NULL)) {
            throw new IndexOutOfBoundsException("Signature index " + index + " not found");
        }

        return new Signature(
                index,
                getSubFilter(signatureSegment, arena),
                getReason(signatureSegment, arena),
                getTime(signatureSegment, arena),
                getContents(signatureSegment, arena),
                getPermission(signatureSegment)
        );
    }

    private static Optional<String> getSubFilter(MemorySegment signatureSegment, Arena arena) {
        long needed;
        try {
            needed = (long) SignatureBindings.FPDFSignatureObj_GetSubFilter.invokeExact(signatureSegment,
                    MemorySegment.NULL, 0L);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (needed <= 1) return Optional.empty();

        MemorySegment bufferSegment = arena.allocate(needed);
        long written;
        try {
            written = (long) SignatureBindings.FPDFSignatureObj_GetSubFilter.invokeExact(signatureSegment, bufferSegment, needed);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (written < 0) throw new JPDFiumException("FPDFSignatureObj_GetSubFilter failed");
        return Optional.of(FfmHelper.fromByteString(bufferSegment, needed));
    }

    private static Optional<String> getReason(MemorySegment signatureSegment, Arena arena) {
        long needed;
        try {
            needed = (long) SignatureBindings.FPDFSignatureObj_GetReason.invokeExact(signatureSegment,
                    MemorySegment.NULL, 0L);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (needed <= 2) return Optional.empty();

        MemorySegment bufferSegment = arena.allocate(needed);
        long written;
        try {
            written = (long) SignatureBindings.FPDFSignatureObj_GetReason.invokeExact(signatureSegment, bufferSegment, needed);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (written < 0) throw new JPDFiumException("FPDFSignatureObj_GetReason failed");
        return Optional.of(FfmHelper.fromWideString(bufferSegment, needed));
    }

    private static Optional<String> getTime(MemorySegment signatureSegment, Arena arena) {
        long needed;
        try {
            needed = (long) SignatureBindings.FPDFSignatureObj_GetTime.invokeExact(signatureSegment,
                    MemorySegment.NULL, 0L);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (needed <= 1) return Optional.empty();

        MemorySegment bufferSegment = arena.allocate(needed);
        long written;
        try {
            written = (long) SignatureBindings.FPDFSignatureObj_GetTime.invokeExact(signatureSegment, bufferSegment, needed);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (written < 0) throw new JPDFiumException("FPDFSignatureObj_GetTime failed");
        return Optional.of(FfmHelper.fromByteString(bufferSegment, needed));
    }

    private static final byte[] EMPTY_BYTES = new byte[0];

    private static byte[] getContents(MemorySegment signatureSegment, Arena arena) {
        long needed;
        try {
            needed = (long) SignatureBindings.FPDFSignatureObj_GetContents.invokeExact(signatureSegment,
                    MemorySegment.NULL, 0L);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (needed <= 0) return EMPTY_BYTES;
        if (needed > 4096) {
            // Keep large PKCS#7 / LTV signature blobs out of the hoisted arena.
            try (Arena blobArena = Arena.ofConfined()) {
                return readContents(signatureSegment, needed, blobArena);
            }
        }
        return readContents(signatureSegment, needed, arena);
    }

    private static byte[] readContents(MemorySegment signatureSegment, long needed, Arena arena) {
        MemorySegment bufferSegment = arena.allocate(needed);
        long written;
        try {
            written = (long) SignatureBindings.FPDFSignatureObj_GetContents.invokeExact(signatureSegment, bufferSegment, needed);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (written < 0) throw new JPDFiumException("FPDFSignatureObj_GetContents failed");
        return bufferSegment.toArray(ValueLayout.JAVA_BYTE);
    }

    private static int getPermission(MemorySegment signatureSegment) {
        if (SignatureBindings.FPDFSignatureObj_GetDocMDPPermission == null) {
            return 0;
        }
        try {
            return (int) SignatureBindings.FPDFSignatureObj_GetDocMDPPermission.invokeExact(signatureSegment);
        } catch (Throwable t) {
            return 0;
        }
    }

    /**
     * Number of byte revisions in the loaded document. Each revision is a byte
     * prefix closed by an %%EOF; a signature that covers a whole revision seals
     * exactly that prefix. Returns -1 when the revision chain is indeterminate.
     */
    public static int revisionCount(long docHandle) {
        return JpdfiumLib.signatureRevisionCount(docHandle);
    }

    /**
     * Verification-oriented details for one signature field, including the
     * /ByteRange coverage and the revision the signature seals.
     *
     * @param docHandle bridge document handle ({@code doc.nativeHandle()})
     * @param index     0-based signature field index
     */
    public static SignatureDetails details(long docHandle, int index) {
        String json = JpdfiumLib.signatureInfo(docHandle, index);
        long[] range = null;
        if (NativeJsonParser.longField(json, "br0") >= 0) {
            range = new long[] {
                NativeJsonParser.longField(json, "br0"),
                NativeJsonParser.longField(json, "br1"),
                NativeJsonParser.longField(json, "br2"),
                NativeJsonParser.longField(json, "br3")
            };
        }
        return new SignatureDetails(
                index,
                NativeJsonParser.stringField(json, "fieldName"),
                NativeJsonParser.boolField(json, "signed"),
                NativeJsonParser.intField(json, "kind"),
                NativeJsonParser.intField(json, "coverage"),
                NativeJsonParser.intField(json, "revisionIndex"),
                range,
                NativeJsonParser.intField(json, "docMdpPermission"),
                NativeJsonParser.boolField(json, "catalogCertification"),
                NativeJsonParser.boolField(json, "revisionChainValid"),
                NativeJsonParser.stringField(json, "filter"),
                NativeJsonParser.stringField(json, "subFilter"),
                NativeJsonParser.stringField(json, "name"),
                NativeJsonParser.stringField(json, "reason"),
                NativeJsonParser.stringField(json, "location"),
                NativeJsonParser.stringField(json, "contactInfo"),
                NativeJsonParser.stringField(json, "signingTime"),
                NativeJsonParser.longField(json, "contentsLength"));
    }

    /**
     * Digest of the signature's /ByteRange, computed over the document's own
     * bytes. Use it with the signature's CMS contents to verify the signature
     * in a cryptographic library.
     *
     * @param docHandle bridge document handle ({@code doc.nativeHandle()})
     * @param index     0-based signature field index
     * @param algorithm 0=SHA1, 1=SHA256, 2=SHA384, 3=SHA512
     */
    public static byte[] digest(long docHandle, int index, int algorithm) {
        return JpdfiumLib.signatureDigest(docHandle, index, algorithm);
    }
}
