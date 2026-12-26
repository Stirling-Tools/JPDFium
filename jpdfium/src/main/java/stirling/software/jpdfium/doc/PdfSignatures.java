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

    private static final int SCRATCH_BYTES = 1024;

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
            MemorySegment scratch = arena.allocate(SCRATCH_BYTES);
            for (int i = 0; i < signatureCount; i++) {
                result.add(get(rawDocSegment, i, scratch));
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
            MemorySegment scratch = arena.allocate(SCRATCH_BYTES);
            return get(rawDocSegment, index, scratch);
        }
    }

    private static Signature get(MemorySegment rawDocSegment, int index, MemorySegment scratch) {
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
                getSubFilter(signatureSegment, scratch),
                getReason(signatureSegment, scratch),
                getTime(signatureSegment, scratch),
                getContents(signatureSegment, scratch),
                getPermission(signatureSegment)
        );
    }

    private static Optional<String> getSubFilter(MemorySegment signatureSegment, MemorySegment scratch) {
        long needed;
        try {
            needed = (long) SignatureBindings.FPDFSignatureObj_GetSubFilter.invokeExact(signatureSegment,
                    MemorySegment.NULL, 0L);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (needed <= 1) return Optional.empty();

        if (needed <= scratch.byteSize()) {
            return readSubFilter(signatureSegment, scratch, needed);
        }
        try (Arena tmp = Arena.ofConfined()) {
            return readSubFilter(signatureSegment, tmp.allocate(needed), needed);
        }
    }

    private static Optional<String> readSubFilter(MemorySegment signatureSegment,
                                                   MemorySegment bufferSegment, long needed) {
        long written;
        try {
            written = (long) SignatureBindings.FPDFSignatureObj_GetSubFilter.invokeExact(
                    signatureSegment, bufferSegment, needed);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (written <= 0 || written > needed) {
            throw new JPDFiumException("FPDFSignatureObj_GetSubFilter failed");
        }
        return Optional.of(FfmHelper.fromByteString(bufferSegment, written));
    }

    private static Optional<String> getReason(MemorySegment signatureSegment, MemorySegment scratch) {
        long needed;
        try {
            needed = (long) SignatureBindings.FPDFSignatureObj_GetReason.invokeExact(signatureSegment,
                    MemorySegment.NULL, 0L);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (needed <= 2) return Optional.empty();

        if (needed <= scratch.byteSize()) {
            return readReason(signatureSegment, scratch, needed);
        }
        try (Arena tmp = Arena.ofConfined()) {
            return readReason(signatureSegment, tmp.allocate(needed), needed);
        }
    }

    private static Optional<String> readReason(MemorySegment signatureSegment,
                                                MemorySegment bufferSegment, long needed) {
        long written;
        try {
            written = (long) SignatureBindings.FPDFSignatureObj_GetReason.invokeExact(
                    signatureSegment, bufferSegment, needed);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (written <= 0 || written > needed) {
            throw new JPDFiumException("FPDFSignatureObj_GetReason failed");
        }
        return Optional.of(FfmHelper.fromWideString(bufferSegment, written));
    }

    private static Optional<String> getTime(MemorySegment signatureSegment, MemorySegment scratch) {
        long needed;
        try {
            needed = (long) SignatureBindings.FPDFSignatureObj_GetTime.invokeExact(signatureSegment,
                    MemorySegment.NULL, 0L);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (needed <= 1) return Optional.empty();

        if (needed <= scratch.byteSize()) {
            return readTime(signatureSegment, scratch, needed);
        }
        try (Arena tmp = Arena.ofConfined()) {
            return readTime(signatureSegment, tmp.allocate(needed), needed);
        }
    }

    private static Optional<String> readTime(MemorySegment signatureSegment,
                                              MemorySegment bufferSegment, long needed) {
        long written;
        try {
            written = (long) SignatureBindings.FPDFSignatureObj_GetTime.invokeExact(
                    signatureSegment, bufferSegment, needed);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (written <= 0 || written > needed) {
            throw new JPDFiumException("FPDFSignatureObj_GetTime failed");
        }
        return Optional.of(FfmHelper.fromByteString(bufferSegment, written));
    }

    private static final byte[] EMPTY_BYTES = new byte[0];

    private static byte[] getContents(MemorySegment signatureSegment, MemorySegment scratch) {
        long needed;
        try {
            needed = (long) SignatureBindings.FPDFSignatureObj_GetContents.invokeExact(signatureSegment,
                    MemorySegment.NULL, 0L);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (needed <= 0) return EMPTY_BYTES;
        if (needed <= scratch.byteSize()) {
            return readContents(signatureSegment, needed, scratch.asSlice(0, needed));
        }
        try (Arena blobArena = Arena.ofConfined()) {
            return readContents(signatureSegment, needed, blobArena.allocate(needed));
        }
    }

    private static byte[] readContents(MemorySegment signatureSegment, long needed,
                                        MemorySegment bufferSegment) {
        long written;
        try {
            written = (long) SignatureBindings.FPDFSignatureObj_GetContents.invokeExact(
                    signatureSegment, bufferSegment, needed);
        } catch (Throwable t) {
            throw new JPDFiumException(t);
        }
        if (written <= 0 || written > needed) {
            throw new JPDFiumException("FPDFSignatureObj_GetContents failed");
        }
        return bufferSegment.asSlice(0, written).toArray(ValueLayout.JAVA_BYTE);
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
