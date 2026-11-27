package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.panama.QpdfLib;
import stirling.software.jpdfium.panama.RustBridgeBindings;

import java.awt.image.BufferedImage;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Objects;
import java.util.Optional;
import java.util.function.BiFunction;
import java.util.zip.DataFormatException;
import java.util.zip.Inflater;

/**
 * PDF compression and file size reduction.
 *
 * <p>Combines compression strategies in an optimal pipeline:
 * <ol>
 *   <li><strong>Signed PDFs</strong>: documents containing digital signatures are
 *       returned byte-for-byte unchanged - any rewrite invalidates the signature.</li>
 *   <li><strong>Images</strong> (in-process): downsampling by effective DPI or longest
 *       pixel edge, and JPEG re-encoding via {@link PdfImageOptimizer} (skipped for
 *       PDF/A documents)</li>
 *   <li><strong>qpdf</strong> (in-process FFM): structural optimization via object streams,
 *       cross-reference stream compression, and unreferenced object removal</li>
 *   <li><strong>PDFium</strong>: metadata stripping via {@link PdfSecurity}
 *       (skipped for PDF/A documents)</li>
 *   <li><strong>Rust/zopfli</strong> (optional opt-in): lopdf reloads the output
 *       and recompresses every FlateDecode stream with zopfli. Enabled via
 *       {@link CompressOptions.Builder#useZopfliDeflate(boolean)}.</li>
 * </ol>
 *
 * <p>The result is <strong>monotonic</strong> for a document that has not been
 * modified since it was opened: the returned bytes are never larger than the
 * input. If in-memory edits make the serialized document exceed the input, the
 * larger bytes are returned and a warning is recorded. Every skipped or
 * downgraded step is reported in {@link CompressResult#warnings()}.
 *
 * <pre>{@code
 * try (PdfDocument doc = PdfDocument.open(Path.of("large.pdf"))) {
 *     var result = PdfCompressor.compress(doc, CompressOptions.builder()
 *         .preset(CompressPreset.WEB)
 *         .build());
 *     Files.write(Path.of("compressed.pdf"), result.bytes());
 *     System.out.println(result.summary());
 * }
 *
 * // One-liner:
 * byte[] small = PdfCompressor.forWeb(doc);
 * }</pre>
 */
public final class PdfCompressor {

    // PDF/A conformance claim markers - an actual claim, not the generic XMP
    // schema description that every Adobe-produced XMP block embeds. Both the
    // element form (pdfaid:part>) and the attribute form (pdfaid:part=") count.
    private static final byte[][] PDFA_MARKERS = {
            "pdfaid:part>".getBytes(StandardCharsets.US_ASCII),
            "pdfaid:part=\"".getBytes(StandardCharsets.US_ASCII),
            "pdfaid:part='".getBytes(StandardCharsets.US_ASCII),
            "pdfaid:conformance>".getBytes(StandardCharsets.US_ASCII),
            "pdfaid:conformance=\"".getBytes(StandardCharsets.US_ASCII),
            "pdfaid:conformance='".getBytes(StandardCharsets.US_ASCII),
            "GTS_PDFA1".getBytes(StandardCharsets.US_ASCII),
    };
    // PDF/A-1 forbids object streams and cross-reference streams; later parts allow them.
    private static final byte[][] PDFA_PART1_MARKERS = {
            "pdfaid:part>1<".getBytes(StandardCharsets.US_ASCII),
            "pdfaid:part=\"1\"".getBytes(StandardCharsets.US_ASCII),
            "pdfaid:part='1'".getBytes(StandardCharsets.US_ASCII),
            "GTS_PDFA1".getBytes(StandardCharsets.US_ASCII),
    };
    // Catalog /Metadata reference. XMP streams are often Flate-compressed, so a
    // raw scan can miss the claim; presence of this key triggers a scan of the
    // catalog's metadata stream only.
    private static final byte[] METADATA_MARKER = "/Metadata".getBytes(StandardCharsets.US_ASCII);
    // PDF/X version claim. ISO 15930-1/-3 (PDF/X-1a, PDF/X-3) are PDF 1.3
    // profiles and forbid JBIG2; only PDF/X-4 (15930-7) and later allow it.
    private static final byte[] PDFX_VERSION_MARKER =
            "GTS_PDFXVersion".getBytes(StandardCharsets.US_ASCII);

    // Object-stream marker: its presence means dictionaries can be hidden
    // from the raw sweep, which gates the native catalog fallback in
    // resolvePdfaPart.
    private static final byte[] OBJSTM_MARKER = "/ObjStm".getBytes(StandardCharsets.US_ASCII);

    // Upper bound on an inflated metadata stream: a crafted /Metadata Flate bomb
    // must not be able to exhaust the heap.
    private static final int MAX_XMP_BYTES = 4 << 20;
    private static final byte[] FILTER_KEY = "/Filter".getBytes(StandardCharsets.US_ASCII);
    private static final byte[] FLATE_FILTER = "/FlateDecode".getBytes(StandardCharsets.US_ASCII);
    private static final byte[] STREAM_KEY = "stream".getBytes(StandardCharsets.US_ASCII);
    private static final byte[] ENDSTREAM_KEY = "endstream".getBytes(StandardCharsets.US_ASCII);
    private static final byte[] DICT_END = ">>".getBytes(StandardCharsets.US_ASCII);
    // Signature-dictionary markers. /ByteRange is exclusive to signature
    // dictionaries; PDFium's FPDF_GetSignatureCount can miss signatures that are
    // not reachable through the AcroForm (observed on signed IRS forms).
    private static final byte[] BYTE_RANGE = "/ByteRange".getBytes(StandardCharsets.US_ASCII);
    private static final byte[][] SIG_MARKERS = {
            "/Type/Sig".getBytes(StandardCharsets.US_ASCII),
            "/Type /Sig".getBytes(StandardCharsets.US_ASCII),
            "/SubFilter".getBytes(StandardCharsets.US_ASCII),
    };

    // One forward sweep records the first offset of every signed/PDF-A marker,
    // instead of a full pass per marker.
    private static final int N_PDFA_PART = 0;
    private static final int N_PDFA_PART_ATTR = 1;
    private static final int N_PDFA_PART_SQ = 2;
    private static final int N_PDFA_CONF = 3;
    private static final int N_PDFA_CONF_ATTR = 4;
    private static final int N_PDFA_CONF_SQ = 5;
    private static final int N_GTS_PDFA1 = 6;
    private static final int N_PDFA1_PART = 7;
    private static final int N_PDFA1_PART_ATTR = 8;
    private static final int N_PDFA1_PART_SQ = 9;
    private static final int N_METADATA = 10;
    private static final int N_BYTE_RANGE = 11;
    private static final int N_TYPE_SIG = 12;
    private static final int N_TYPE_SPACE_SIG = 13;
    private static final int N_SUBFILTER = 14;
    private static final int N_OBJSTM = 15;
    private static final int N_NEEDLES = 16;

    // The /ID key is matched byte-by-byte and its range is packed into a long, so the
    // signed fast path performs no allocation of its own.
    private static final int ID_KEY_LEN = 3;
    private static final long NO_ID = -1L;

    // Cap on retained /Metadata offsets: bounds memory on a file that repeats
    // "/Metadata", while still covering the catalog stream in any real document.
    private static final int MAX_METADATA_REFS = 256;

    private static final byte[][] SCAN_NEEDLES = {
            PDFA_MARKERS[0],
            PDFA_MARKERS[1],
            PDFA_MARKERS[2],
            PDFA_MARKERS[3],
            PDFA_MARKERS[4],
            PDFA_MARKERS[5],
            PDFA_MARKERS[6],
            PDFA_PART1_MARKERS[0],
            PDFA_PART1_MARKERS[1],
            PDFA_PART1_MARKERS[2],
            METADATA_MARKER,
            BYTE_RANGE,
            SIG_MARKERS[0],
            SIG_MARKERS[1],
            SIG_MARKERS[2],
            OBJSTM_MARKER,
    };

    private static final int[] NO_NEEDLES = new int[0];
    // First-byte dispatch: only needles whose first byte matches are tested at a
    // position, so the sweep stays a single cache-friendly pass.
    private static final int[][] NEEDLES_BY_FIRST = buildFirstIndex();

    private PdfCompressor() {}

    /**
     * Compress a document using the given options. See the class documentation
     * for the pipeline; for a document that has not been modified since it was
     * opened the result is never larger than the input.
     *
     * @param doc  the source document
     * @param opts compression options
     * @return compression result with statistics, warnings, and the compressed PDF bytes
     */
    public static CompressResultWithBytes compress(PdfDocument doc, CompressOptions opts) {
        return compress(doc, opts, RustBridgeBindings::rustCompressPdf);
    }

    // Package-private seam so tests can inject a failing zopfli compressor and
    // exercise the verify/reject branch without the native backend.
    static CompressResultWithBytes compress(PdfDocument doc, CompressOptions opts,
            BiFunction<byte[], Integer, byte[]> zopfliCompressor) {
        List<String> actions = new ArrayList<>();
        List<String> warnings = new ArrayList<>();

        // Read the true original bytes once: needed for the signed/PDF-A gates,
        // as the byte-for-byte starting point for a lossless pass, and to decide
        // whether the result grew. Prefer the open-time snapshot retained at the
        // document boundary so the bytes can never come from a path replaced
        // after the document was opened.
        Path sourcePath = doc.sourcePath();
        byte[] sourceBytes;
        boolean originalBytesKnown;
        byte[] retained = doc.sourceBytes();
        if (retained != null) {
            originalBytesKnown = true;
            sourceBytes = retained;
        } else if (sourcePath != null) {
            byte[] read;
            try {
                read = Files.readAllBytes(sourcePath);
            } catch (IOException _) {
                read = null;
            }
            originalBytesKnown = read != null;
            sourceBytes = read != null ? read : doc.saveBytes();
        } else {
            sourceBytes = doc.saveBytes();
            originalBytesKnown = false;
        }

        // Snapshot of the live document carrying any in-memory edits, so the size
        // guarantee can fall back to it without discarding them.
        byte[] openStateBytes = originalBytesKnown ? doc.saveBytes() : sourceBytes;

        // 0. Signed documents are never rewritten: recompression would
        //    invalidate the signature's /ByteRange coverage.
        //    One marker sweep answers both the signed and PDF/A checks.
        Markers markers = scanMarkers(sourceBytes);
        int pdfiumSignatures = signatureCount(doc);
        boolean signed = pdfiumSignatures > 0 || looksSignedByBytes(markers);
        if (signed && originalBytesKnown && !doc.isContentModified()
                && serializesIdentically(doc, sourceBytes, openStateBytes)) {
            // The true original bytes are available and the caller has not edited
            // the document since it was opened, so return them byte-for-byte.
            String detail = pdfiumSignatures > 0
                    ? "%d digital signature(s)".formatted(pdfiumSignatures)
                    : "a digital signature";
            warnings.add(("Document contains %s; returned the original unchanged "
                    + "to preserve the signature(s)").formatted(detail));
            CompressResult signedResult = new CompressResult(
                    sourceBytes.length, sourceBytes.length, 0, 0, false,
                    List.of(), List.copyOf(warnings));
            return new CompressResultWithBytes(signedResult, sourceBytes);
        }
        if (signed) {
            if (originalBytesKnown) {
                // The caller modified a signed document after opening it, so the
                // open-time bytes no longer match the live document. Serialize the
                // edits rather than silently discarding them; the signature is
                // likely already invalid by then.
                warnings.add("Document contains a digital signature and was modified after it "
                        + "was opened; the live document is serialized and the signature may "
                        + "already be invalid.");
            } else {
                // Signed but the original bytes are unavailable (e.g. a stream/owned
                // document opened before byte retention). Warn and skip every
                // byte-changing pass so the signature is not invalidated further.
                warnings.add("Document appears to contain a digital signature, but the original "
                        + "bytes are unavailable so the signature cannot be preserved; "
                        + "byte-changing compression passes are skipped.");
            }
        }

        // 1. A PDF/A conformance claim pins the file's structure and colour
        //    handling; lossy image passes and metadata removal would break it,
        //    so preserve conformance instead.
        int pdfPart = resolvePdfaPart(sourceBytes, pdfaPart(sourceBytes, markers), markers);
        boolean pdfA = pdfPart >= 1;
        boolean pdfA1 = pdfPart == 1;
        if (pdfA) {
            warnings.add("PDF/A conformance claim detected; preserving conformance "
                    + "(image downsampling and metadata removal disabled)");
        }

        // JBIG2 is forbidden by PDF/X-1a and PDF/X-3 (PDF 1.3 profiles) and only
        // allowed from PDF/X-4 on. CCITT G4 is permitted by every PDF/X part.
        boolean jbig2 = opts.jbig2();
        if (jbig2 && !pdfxAllowsJbig2(sourceBytes)) {
            jbig2 = false;
            warnings.add("JBIG2 requested but the PDF/X profile forbids it; "
                    + "bilevel images keep their existing encoding");
        }

        // Preserved documents (PDF/A, or a signed doc opened from memory) skip
        // every lossy/mutating pass and get structural optimization only.
        // EXACT mode forbids every lossy/mutating pass; PDF/A and signed
        // documents are preserved for correctness, not size.
        PreservationMode mode = opts.preservationMode();
        boolean preserve = pdfA || signed || mode == PreservationMode.EXACT;
        boolean wantImagePass = !preserve && mode.lossyAllowed()
                && (opts.imageQuality() > 0 || opts.maxImageDpi() > 0
                    || opts.maxImageEdgePx() > 0 || opts.convertPngToJpeg());
        boolean removeMetadata = opts.removeMetadata() && !preserve;
        if (wantImagePass && !PdfImageOptimizer.isSupported()) {
            warnings.add("image optimization was requested but is unavailable on this platform");
        }

        // Prefer the on-disk size: it is the true original.
        long originalSize = sourceBytes.length;

        int metadataRemoved = 0;
        int imagesOptimized = 0;
        int expectedPages = doc.pageCount();

        // Bytes carrying every pass so far. Passes run on copies opened from these,
        // never on the caller's live document, so its open pages stay valid.
        byte[] baseBytes = openStateBytes;

        // 2. Remove metadata if requested, before serializing.
        if (removeMetadata) {
            try (PdfDocument working = PdfDocument.open(baseBytes)) {
                PdfSecurity.Result sec = PdfSecurity.builder()
                        .removeXmpMetadata(true)
                        .removeDocumentMetadata(true)
                        .build()
                        .execute(working);
                metadataRemoved =
                        sec.xmpMetadataFieldsRemoved() + sec.documentMetadataFieldsRemoved();
                if (metadataRemoved > 0) {
                    baseBytes = working.saveBytes();
                    actions.add("Removed %d metadata fields".formatted(metadataRemoved));
                }
            }
        }

        // 3. Native image pass: downsample images above the DPI threshold.
        //    The pass is verified-and-rolled-back: for lossy modes with a finite
        //    fidelity tolerance, the before/after pages are rendered at low DPI
        //    and compared, and the pass is discarded when the mean absolute
        //    per-channel difference exceeds the mode's tolerance. The pre-image
        //    snapshot also lets a failed pass fall back to the pre-image bytes.
        byte[] imageRollbackBytes = null;
        byte[] imagePostBytes = null;
        if (wantImagePass && PdfImageOptimizer.isSupported() && PdfImageOptimizer.hasImages(doc)) {
            boolean verify = mode.lossyAllowed() && mode.maxMeanAbsDiff() < 255.0;
            // The pre-image captures every pass so far (e.g. metadata removal).
            // The image pass runs on a working copy opened from that snapshot so
            // a rejected pass can never leave the caller's live document holding
            // images the result reports as rolled back.
            byte[] preImage = baseBytes;
            int n;
            try (PdfDocument working = PdfDocument.open(preImage)) {
                // A DPI/edge threshold alone must not degrade an image that is
                // already below it: existing callers of a preset or of
                // maxImageDpi(150) keep the downsampling-only behaviour. An
                // explicit opt-in, or a quality-only request with no resize
                // threshold at all, enables in-place re-encoding.
                boolean allowQualityOnly = opts.reencodeWithoutResize()
                        || (opts.maxImageDpi() <= 0 && opts.maxImageEdgePx() <= 0
                                && opts.imageQuality() > 0);
                n = PdfImageOptimizer.optimize(
                        working, opts.maxImageDpi(), opts.imageQuality(),
                        opts.maxImageEdgePx(), opts.convertPngToJpeg(),
                        opts.jpegProgressive(), allowQualityOnly);
                if (n > 0) {
                    imagePostBytes = working.saveBytes();
                }
            } catch (RuntimeException ex) {
                imageRollbackBytes = preImage;
                imagePostBytes = null;
                warnings.add("image pass failed: " + ex.getMessage());
                n = 0;
            }
            if (n > 0) {
                String constraints = "quality=" + opts.imageQuality()
                        + (opts.maxImageDpi() > 0 ? ", max DPI=" + opts.maxImageDpi() : "")
                        + (opts.maxImageEdgePx() > 0
                                ? ", max edge=" + opts.maxImageEdgePx() + "px" : "");
                // Only keep rewritten images when they actually shrink the file;
                // an inflated image pass is dropped so it cannot throw away the
                // savings the structural passes earned.
                if (imagePostBytes.length >= preImage.length) {
                    imageRollbackBytes = preImage;
                    imagePostBytes = null;
                    warnings.add("image pass discarded: rewritten images were not smaller");
                } else if (!verify) {
                    imagesOptimized = n;
                    actions.add("Native: optimized %d image(s) (%s)"
                            .formatted(n, constraints));
                } else {
                    double mad = maxPreviewMeanAbsDiff(preImage, imagePostBytes, expectedPages);
                    if (mad <= mode.maxMeanAbsDiff()) {
                        imagesOptimized = n;
                        actions.add(("Native: optimized %d image(s) (%s, "
                                + "verified mean-abs-diff=%.2f)").formatted(
                                        n, constraints, mad));
                    } else {
                        imageRollbackBytes = preImage;
                        imagePostBytes = null;
                        warnings.add(("image pass rolled back: preview mean-abs-diff %.2f "
                                + "exceeds %s tolerance %.2f").formatted(
                                        mad, mode, mode.maxMeanAbsDiff()));
                    }
                }
            }
        }

        // 4. Serialize once, then run the structural passes on the bytes.
        //    Always serialize the live document so in-memory edits are never
        //    dropped; the monotonic clamp below keeps the result <= the input.
        byte[] resultBytes;
        if (imageRollbackBytes != null) {
            resultBytes = imageRollbackBytes;
        } else if (imagePostBytes != null) {
            resultBytes = imagePostBytes;
        } else {
            resultBytes = baseBytes;
        }
        boolean streamsOptimized = false;

        // 5. Subset already-embedded TrueType/OpenType programs. Run before the
        //    structural pass so qpdf recompresses the smaller font streams.
        if (!preserve && opts.subsetFonts() && QpdfLib.isSubsetFontsSupported()) {
            try {
                QpdfLib.FontSubsetResult sub = QpdfLib.subsetFonts(resultBytes,
                        opts.reSubsetTaggedFonts());
                if (sub != null && sub.fontsSubset() > 0 && sub.pdf() != null
                        && sub.pdf().length < resultBytes.length) {
                    // A smaller file is not enough: the subset must keep the
                    // same text and the same rendered page, otherwise the
                    // caller's original bytes stay authoritative.
                    boolean sameText = sameText(resultBytes, sub.pdf(), expectedPages);
                    double mad = sameText
                            ? maxPreviewMeanAbsDiff(resultBytes, sub.pdf(), expectedPages)
                            : Double.POSITIVE_INFINITY;
                    if (valid(sub.pdf(), expectedPages) && sameText && mad <= 0.0) {
                        resultBytes = sub.pdf();
                        actions.add("Subsetted %d embedded font(s)".formatted(sub.fontsSubset()));
                    } else {
                        warnings.add("font subsetting rolled back: text or render changed");
                    }
                }
            } catch (Exception e) {
                warnings.add("font subsetting failed; kept original bytes: " + e.getMessage());
            }
        }

        // 6. qpdf pass: recompress streams, generate object/xref streams.
        //    Only adopt when strictly smaller so small PDFs are never inflated.
        if (!signed && opts.optimizeStreams()) {
            // PDF/A-1 forbids object streams and cross-reference streams, so a
            // generated-xref result would break the conformance it claims.
            byte[] opt = pdfA1
                    ? PdfOptimizer.optimize(resultBytes,
                            PdfOptimizer.RECOMPRESS_FLATE | PdfOptimizer.COMPRESS_STREAMS, 9,
                            PdfOptimizer.OBJECT_STREAMS_DISABLE,
                            PdfOptimizer.STREAM_DATA_COMPRESS,
                            PdfOptimizer.DECODE_LEVEL_GENERALIZED)
                    : PdfOptimizer.optimize(resultBytes,
                            PdfOptimizer.RECOMPRESS_FLATE | PdfOptimizer.COMPRESS_STREAMS
                                    | PdfOptimizer.DEDUPLICATE_IMAGES
                                    | (jbig2 ? PdfOptimizer.JBIG2 : 0)
                                    | (opts.ccittG4() ? PdfOptimizer.CCITT_G4 : 0),
                            9,
                            PdfOptimizer.OBJECT_STREAMS_GENERATE,
                            PdfOptimizer.STREAM_DATA_COMPRESS,
                            PdfOptimizer.DECODE_LEVEL_GENERALIZED);
            if (opt != null && opt.length < resultBytes.length) {
                resultBytes = opt;
                streamsOptimized = true;
                actions.add(pdfA1
                        ? "qpdf: recompressed streams (object streams disabled for PDF/A-1)"
                        : "qpdf: recompressed streams and generated object streams");
            } else {
                warnings.add("qpdf stream pass did not reduce size; kept original bytes");
            }
        } else if (!signed && opts.removeUnusedObjects()) {
            // Compact without restructuring object streams (disable for PDF/A-1).
            // Explicit flags are required: the all-DEFAULT form measured worse than the
            // source on some inputs (inflating streams instead of recompressing them).
            byte[] opt = PdfOptimizer.optimize(resultBytes,
                    PdfOptimizer.RECOMPRESS_FLATE | PdfOptimizer.COMPRESS_STREAMS
                            | PdfOptimizer.DEDUPLICATE_IMAGES
                            | (jbig2 ? PdfOptimizer.JBIG2 : 0)
                            | (opts.ccittG4() ? PdfOptimizer.CCITT_G4 : 0), 9,
                    pdfA1 ? PdfOptimizer.OBJECT_STREAMS_DISABLE
                            : PdfOptimizer.OBJECT_STREAMS_PRESERVE,
                    PdfOptimizer.STREAM_DATA_COMPRESS,
                    PdfOptimizer.DECODE_LEVEL_GENERALIZED);
            if (opt != null && opt.length < resultBytes.length) {
                resultBytes = opt;
                streamsOptimized = true;
                actions.add("qpdf: compacted (removed unreferenced objects)");
            } else {
                warnings.add("qpdf compact pass did not reduce size; kept original bytes");
            }
        }

        // 7. Rust/zopfli post-processing pass (optional opt-in).
        if (!signed && opts.useZopfliDeflate()) {
            if (opts.zopfliMaxInputBytes() <= 0
                    || resultBytes.length <= opts.zopfliMaxInputBytes()) {
                byte[] zopfliResult = zopfliCompressor.apply(
                        resultBytes, opts.zopfliIterations());
                if (zopfliResult != null && zopfliResult.length < resultBytes.length) {
                    if (valid(zopfliResult, expectedPages)) {
                        resultBytes = zopfliResult;
                        actions.add("Rust/zopfli: recompressed FlateDecode streams (%d iterations)"
                                .formatted(opts.zopfliIterations()));
                    } else {
                        warnings.add("Rust/zopfli: rejected (output failed validation)");
                    }
                } else if (zopfliResult != null) {
                    warnings.add("Rust/zopfli: skipped (output not smaller)");
                } else {
                    warnings.add("Rust/zopfli: skipped (Rust integration unavailable)");
                }
            } else {
                warnings.add("Rust/zopfli: skipped (input exceeds %d bytes)"
                        .formatted(opts.zopfliMaxInputBytes()));
            }
        }

        // 8. Monotonic guarantee: never return more than the live document. Fall back
        //    to the in-memory snapshot, never the open-time bytes, so an edit survives.
        if (resultBytes.length > originalSize) {
            if (resultBytes.length > openStateBytes.length) {
                resultBytes = openStateBytes;
                streamsOptimized = false;
                imagesOptimized = 0;
                metadataRemoved = 0;
                actions.clear();
                warnings.add("compressed output was larger than the input; "
                        + "returned the document unchanged");
            } else {
                warnings.add("compressed output is larger than the input; "
                        + "the size guarantee does not hold for this document");
            }
        }

        CompressResult result = new CompressResult(
                originalSize, resultBytes.length,
                imagesOptimized, metadataRemoved, streamsOptimized,
                List.copyOf(actions), List.copyOf(warnings)
        );

        return new CompressResultWithBytes(result, resultBytes);
    }

    // Edit tracking cannot see writes made through an untracked handle, so before
    // returning the open-time bytes of a signed document, confirm that a fresh open
    // of them serializes to the same bytes as the live document. Any doubt means
    // "edited": an unneeded re-save is recoverable, a dropped redaction is not.
    private static boolean serializesIdentically(PdfDocument doc, byte[] sourceBytes, byte[] liveBytes) {
        if (isEncrypted(doc)) {
            // PDFium re-encrypts on every save with a fresh key, so two serializations
            // of the same protected document are never byte-comparable (and a
            // password-free reopen of the source is rejected outright). The tracking
            // flag is the only signal available there, and the caller has already
            // proved the document was not flagged as edited.
            return true;
        }
        try (PdfDocument pristine = PdfDocument.open(sourceBytes)) {
            return equalIgnoringInstanceId(pristine.saveBytes(), liveBytes);
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return false;
        }
    }

    /** True when the document carries an encryption dictionary; never throws. */
    private static boolean isEncrypted(PdfDocument doc) {
        try {
            return PdfEncryption.isEncrypted(doc.rawHandleForRead());
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return false;
        }
    }

    // Byte equality except for the second trailer /ID string, which PDFium regenerates
    // on every save (ISO 32000-1 14.4: it changes whenever the file is saved).
    static boolean equalIgnoringInstanceId(byte[] a, byte[] b) {
        if (a.length != b.length) {
            return false;
        }
        long idA = instanceIdRange(a);
        if (idA == NO_ID || idA != instanceIdRange(b)) {
            return Arrays.equals(a, b);
        }
        int start = (int) (idA >>> 32);
        int end = (int) idA;
        return Arrays.equals(a, 0, start, b, 0, start)
                && Arrays.equals(a, end, a.length, b, end, b.length);
    }

    // [start, end) of the second hex string in the last /ID array, packed into a long
    // (or NO_ID). Packing keeps the comparison allocation-free: the range is compared
    // positionally, never materialised as an array.
    private static long instanceIdRange(byte[] pdf) {
        int id = lastIndexOfIdKey(pdf);
        if (id < 0) {
            return NO_ID;
        }
        int firstOpen = indexOfByte(pdf, (byte) '<', id + ID_KEY_LEN);
        int firstClose = firstOpen < 0 ? -1 : indexOfByte(pdf, (byte) '>', firstOpen + 1);
        int secondOpen = firstClose < 0 ? -1 : indexOfByte(pdf, (byte) '<', firstClose + 1);
        int secondClose = secondOpen < 0 ? -1 : indexOfByte(pdf, (byte) '>', secondOpen + 1);
        return secondClose < 0 ? NO_ID : ((long) secondOpen << 32) | (secondClose + 1);
    }

    // Offset of the last "/ID" key, scanning backwards: it is in the trailer, so this
    // touches a handful of bytes on any real document.
    private static int lastIndexOfIdKey(byte[] pdf) {
        for (int i = pdf.length - ID_KEY_LEN; i >= 0; i--) {
            if (pdf[i] == '/' && pdf[i + 1] == 'I' && pdf[i + 2] == 'D') {
                return i;
            }
        }
        return -1;
    }

    private static int indexOfByte(byte[] haystack, byte needle, int from) {
        for (int i = Math.max(from, 0); i < haystack.length; i++) {
            if (haystack[i] == needle) {
                return i;
            }
        }
        return -1;
    }

    // Signature count PDFium reports; 0 when unavailable.
    private static int signatureCount(PdfDocument doc) {
        try {
            return doc.signatureCount();
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return 0;
        }
    }

    // PDF/A conformance part: -1 none, 1 PDF/A-1, 2 PDF/A-2 or later. The raw
    // file is scanned first; when that misses (Flate-compressed XMP) only the
    // catalog's /Metadata stream is inflated, never the whole file, so a large
    // embedded image is not decompressed just to look for a claim.
    static int pdfaPart(byte[] pdf) {
        Markers m = scanMarkers(pdf);
        return resolvePdfaPart(pdf, pdfaPart(pdf, m), m);
    }

    // Final PDF/A part resolution: raw-scan result plus a structural fallback.
    // When the raw sweep and the metadata-stream scan both miss but the file
    // uses object streams, the catalog (and its /Metadata reference) may be
    // compressed where the sweep cannot see it - and this pipeline's own qpdf
    // stage writes exactly that layout, so re-compressing a PDF/A file must
    // not lose its claim. The native side reads the parsed catalog, which is
    // object-stream and Flate aware; unparseable input answers -1, so the
    // fallback never fails a claim open.
    private static int resolvePdfaPart(byte[] pdf, int rawPart, Markers m) {
        if (rawPart >= 0) return rawPart;
        if (pdf == null || m.first[N_OBJSTM] < 0) return -1;
        if (!QpdfLib.isPdfaPartSupported()) return -1;
        try {
            return QpdfLib.pdfaPart(pdf);
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return -1;
        }
    }

    private static int pdfaPart(byte[] pdf, Markers m) {
        if (pdf == null) {
            return -1;
        }
        boolean rawPart = m.first[N_PDFA_PART] >= 0 || m.first[N_PDFA_PART_ATTR] >= 0
                || m.first[N_PDFA_PART_SQ] >= 0 || m.first[N_GTS_PDFA1] >= 0;
        boolean rawPart1 = m.first[N_PDFA1_PART] >= 0 || m.first[N_PDFA1_PART_ATTR] >= 0
                || m.first[N_PDFA1_PART_SQ] >= 0 || m.first[N_GTS_PDFA1] >= 0;
        boolean rawClaim = rawPart || m.first[N_PDFA_CONF] >= 0
                || m.first[N_PDFA_CONF_ATTR] >= 0 || m.first[N_PDFA_CONF_SQ] >= 0;
        if (rawPart) {
            // An explicit raw part marker is authoritative; metadata cannot
            // downgrade a visible part-2 claim to part 1.
            return rawPart1 ? 1 : 2;
        }
        // A conformance-only marker (for example an Info string) establishes
        // that this is PDF/A but not which part. Read the catalog XMP before
        // choosing the structural policy; compressed XMP can carry part 1
        // while the raw sweep sees only conformance.
        byte[] xmp = catalogMetadata(pdf, m);
        if (xmp != null && containsAny(xmp, PDFA_MARKERS)) {
            return containsAny(xmp, PDFA_PART1_MARKERS) ? 1 : 2;
        }
        return rawClaim ? 2 : -1;
    }

    // Reads only the catalog's /Metadata stream: resolves the "/Metadata N 0 R"
    // reference, extracts that object's stream, and inflates it if Flate-encoded.
    // Returns null when it cannot be read (missing, encrypted, or filtered with
    // an unsupported codec), in which case the file is not treated as PDF/A.
    private static byte[] catalogMetadata(byte[] pdf, Markers m) {
        // A page, image or font /Metadata entry can precede the catalog's, so scan
        // every /Metadata reference and return the first stream that carries a
        // PDF/A claim, falling back to the first decodable stream.
        byte[] firstDecoded = null;
        for (int k = 0; k < m.metadataCount(); k++) {
            byte[] decoded = decodeMetadata(pdf, m.metadata()[k]);
            if (decoded != null) {
                if (containsAny(decoded, PDFA_MARKERS)) {
                    return decoded;
                }
                if (firstDecoded == null) {
                    firstDecoded = decoded;
                }
            }
        }
        return firstDecoded;
    }

    private static byte[] decodeMetadata(byte[] pdf, int at) {
        int[] ref = indirectRef(pdf, at + METADATA_MARKER.length);
        if (ref == null) {
            return null;
        }
        ObjectStream s = objectStream(pdf, ref[0], ref[1]);
        if (s == null) {
            return null;
        }
        if (indexOf(s.dict(), FLATE_FILTER) >= 0) {
            return inflate(s.data());
        }
        // Any other declared filter (DCTDecode, etc.) is not decodable here.
        return indexOf(s.dict(), FILTER_KEY) >= 0 ? null : s.data();
    }

    private record ObjectStream(byte[] dict, byte[] data) {}

    // Parses "N G R" starting at or after p; returns {N, G} or null.
    private static int[] indirectRef(byte[] pdf, int p) {
        long[] a = readInt(pdf, p);
        if (a == null) {
            return null;
        }
        long[] b = readInt(pdf, (int) a[1]);
        if (b == null) {
            return null;
        }
        int q = skipWs(pdf, (int) b[1]);
        if (q < pdf.length && pdf[q] == 'R') {
            return new int[] {(int) a[0], (int) b[0]};
        }
        return null;
    }

    // Locates "num gen obj" and returns its dictionary and stream payload.
    private static ObjectStream objectStream(byte[] pdf, int num, int gen) {
        byte[] header = ("%d %d obj".formatted(num, gen)).getBytes(StandardCharsets.US_ASCII);
        int at = indexOf(pdf, header);
        while (at >= 0) {
            if (at == 0 || isWhitespace(pdf[at - 1])) {
                int dictStart = skipWs(pdf, at + header.length);
                if (dictStart + 1 < pdf.length
                        && pdf[dictStart] == '<' && pdf[dictStart + 1] == '<') {
                    int dictEnd = indexOf(pdf, DICT_END, dictStart + 2);
                    if (dictEnd >= 0) {
                        int sp = skipWs(pdf, dictEnd + 2);
                        if (startsWith(pdf, sp, STREAM_KEY)) {
                            int dataStart = sp + STREAM_KEY.length;
                            if (dataStart < pdf.length && pdf[dataStart] == '\r') {
                                dataStart++;
                            }
                            if (dataStart < pdf.length && pdf[dataStart] == '\n') {
                                dataStart++;
                            }
                            int end = indexOf(pdf, ENDSTREAM_KEY, dataStart);
                            if (end < 0) {
                                return null;
                            }
                            return new ObjectStream(
                                    Arrays.copyOfRange(pdf, dictStart, dictEnd + 2),
                                    Arrays.copyOfRange(pdf, dataStart, end));
                        }
                    }
                }
            }
            at = indexOf(pdf, header, at + 1);
        }
        return null;
    }

    // Reads a non-negative integer starting at or after p; returns {value, next}.
    private static long[] readInt(byte[] pdf, int p) {
        int q = skipWs(pdf, p);
        if (q >= pdf.length || pdf[q] < '0' || pdf[q] > '9') {
            return null;
        }
        long v = 0;
        while (q < pdf.length && pdf[q] >= '0' && pdf[q] <= '9') {
            v = v * 10 + (pdf[q] - '0');
            q++;
        }
        return new long[] {v, q};
    }

    private static int skipWs(byte[] pdf, int p) {
        while (p < pdf.length && isWhitespace(pdf[p])) {
            p++;
        }
        return p;
    }

    private static boolean isWhitespace(byte b) {
        return b == ' ' || b == '\n' || b == '\r' || b == '\t' || b == '\f' || b == 0;
    }

    private static boolean startsWith(byte[] haystack, int at, byte[] needle) {
        if (at < 0 || at + needle.length > haystack.length) {
            return false;
        }
        for (int i = 0; i < needle.length; i++) {
            if (haystack[at + i] != needle[i]) {
                return false;
            }
        }
        return true;
    }

    // Inflates a FlateDecode stream; null on malformed data.
    private static byte[] inflate(byte[] data) {
        try (Inflater inflater = new Inflater()) {
            inflater.setInput(data);
            ByteArrayOutputStream out = new ByteArrayOutputStream(Math.max(64, data.length));
            byte[] buf = new byte[8192];
            while (!inflater.finished()) {
                int n = inflater.inflate(buf);
                if (n > 0) {
                    if (out.size() + n > MAX_XMP_BYTES) {
                        return null;
                    }
                    out.write(buf, 0, n);
                } else if (inflater.needsInput() || inflater.needsDictionary()) {
                    break;
                }
            }
            return out.toByteArray();
        } catch (DataFormatException e) {
            return null;
        }
    }

    // Marker sweep over the raw bytes: one forward pass records the first offset
    // of every needle and every /Metadata offset. -1 means absent.
    private record Markers(int[] first, int[] metadata, int metadataCount) {}

    private static Markers scanMarkers(byte[] pdf) {
        if (pdf == null) {
            int[] none = new int[N_NEEDLES];
            Arrays.fill(none, -1);
            return new Markers(none, NO_NEEDLES, 0);
        }
        int[] first = new int[N_NEEDLES];
        Arrays.fill(first, -1);
        int[] metadata = NO_NEEDLES;
        int metadataCount = 0;
        int n = pdf.length;
        for (int i = 0; i < n; i++) {
            int[] ids = NEEDLES_BY_FIRST[pdf[i] & 0xFF];
            for (int id : ids) {
                byte[] needle = SCAN_NEEDLES[id];
                if (i + needle.length <= n && matchesAt(pdf, i, needle)) {
                    if (first[id] < 0) {
                        first[id] = i;
                    }
                    if (id == N_METADATA && metadataCount < MAX_METADATA_REFS) {
                        if (metadataCount == metadata.length) {
                            metadata = Arrays.copyOf(metadata, Math.max(4, metadataCount * 2));
                        }
                        metadata[metadataCount++] = i;
                    }
                }
            }
        }
        return new Markers(first, metadata, metadataCount);
    }

    private static boolean matchesAt(byte[] pdf, int at, byte[] needle) {
        for (int j = 1; j < needle.length; j++) {
            if (pdf[at + j] != needle[j]) {
                return false;
            }
        }
        return true;
    }

    private static int[][] buildFirstIndex() {
        int[] counts = new int[256];
        for (byte[] needle : SCAN_NEEDLES) {
            counts[needle[0] & 0xFF]++;
        }
        int[][] index = new int[256][];
        int[] fill = new int[256];
        for (int b = 0; b < 256; b++) {
            index[b] = counts[b] == 0 ? NO_NEEDLES : new int[counts[b]];
        }
        for (int id = 0; id < SCAN_NEEDLES.length; id++) {
            int b = SCAN_NEEDLES[id][0] & 0xFF;
            index[b][fill[b]++] = id;
        }
        return index;
    }

    // Signature-dictionary detection over the raw bytes (see SIG_MARKERS).
    private static boolean looksSignedByBytes(Markers m) {
        return m.first[N_BYTE_RANGE] >= 0 && (m.first[N_TYPE_SIG] >= 0
                || m.first[N_TYPE_SPACE_SIG] >= 0 || m.first[N_SUBFILTER] >= 0);
    }

    // Package-private byte[] seam for the detection tests, mirroring pdfaPart(byte[]):
    // it exercises the same single-pass marker scan the compress pipeline uses.
    static boolean looksSignedByBytes(byte[] pdf) {
        return looksSignedByBytes(scanMarkers(pdf));
    }

    // Whether a JBIG2 stream is allowed by this document's PDF/X claim. A file
    // with no PDF/X claim, or one that claims PDF/X-4 or later, may use JBIG2;
    // PDF/X-1a, PDF/X-3 and any unrecognised/older claim must not. The raw file
    // is scanned first, then the catalog metadata stream, mirroring the PDF/A
    // claim detection above.
    static boolean pdfxAllowsJbig2(byte[] pdf) {
        if (pdf == null) {
            return true;
        }
        Optional<Boolean> claim = pdfxVersionAllowsJbig2(pdf);
        if (claim.isPresent()) {
            return claim.get();
        }
        byte[] xmp = catalogMetadata(pdf, scanMarkers(pdf));
        if (xmp == null) {
            return true;
        }
        Optional<Boolean> xmpClaim = pdfxVersionAllowsJbig2(xmp);
        return xmpClaim.isEmpty() || xmpClaim.get();
    }

    // Reads the version token that follows the first GTS_PDFXVersion marker.
    // Empty when the buffer carries no claim.
    private static Optional<Boolean> pdfxVersionAllowsJbig2(byte[] buf) {
        int at = indexOf(buf, PDFX_VERSION_MARKER);
        if (at < 0) {
            return Optional.empty();
        }
        int start = at + PDFX_VERSION_MARKER.length;
        int end = Math.min(buf.length, start + 64);
        StringBuilder version = new StringBuilder();
        boolean started = false;
        for (int i = start; i < end; i++) {
            char c = (char) (buf[i] & 0xFF);
            if (!started) {
                // Skip the separator between the key and the value: an XMP
                // attribute (="...") or an element (>...<).
                if (c == ' ' || c == '\t' || c == '>' || c == '=' || c == '"' || c == '\''
                        || c == '(') {
                    continue;
                }
                started = true;
            }
            if (c == '<' || c == '"' || c == ')' || c == '\n' || c == '\r') {
                break;
            }
            version.append(c);
        }
        String v = version.toString();
        return Optional.of(
                v.contains("PDF/X-4") || v.contains("PDF/X-5") || v.contains("PDF/X-6"));
    }

    private static boolean containsAny(byte[] haystack, byte[][] needles) {
        if (haystack == null) {
            return false;
        }
        for (byte[] needle : needles) {
            if (indexOf(haystack, needle) >= 0) {
                return true;
            }
        }
        return false;
    }

    private static int indexOf(byte[] haystack, byte[] needle) {
        return indexOf(haystack, needle, 0);
    }

    private static int indexOf(byte[] haystack, byte[] needle, int from) {
        if (needle.length == 0 || haystack.length < needle.length || from < 0) {
            return -1;
        }
        int first = needle[0];
        int last = haystack.length - needle.length;
        outer:
        for (int i = from; i <= last; i++) {
            if (haystack[i] != first) {
                continue;
            }
            for (int j = 1; j < needle.length; j++) {
                if (haystack[i + j] != needle[j]) {
                    continue outer;
                }
            }
            return i;
        }
        return -1;
    }

    // Worst per-tile mean absolute per-channel difference between two documents; a
    // localized change is not averaged away, and +INF (unverifiable) rolls back the pass.
    private static double maxPreviewMeanAbsDiff(byte[] before, byte[] after, int expectedPages) {
        if (before == null || after == null) {
            return Double.POSITIVE_INFINITY;
        }
        try (PdfDocument db = PdfDocument.open(before);
             PdfDocument da = PdfDocument.open(after)) {
            if (db.pageCount() != da.pageCount() || db.pageCount() != expectedPages) {
                return Double.POSITIVE_INFINITY;
            }
            double max = 0.0;
            for (int i = 0; i < expectedPages; i++) {
                int previewDpi = previewDpi(db, i);
                double d = worstTileMeanAbsDiff(
                        db.renderImage(i, previewDpi), da.renderImage(i, previewDpi));
                if (d > max) {
                    max = d;
                }
            }
            return max;
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return Double.POSITIVE_INFINITY;
        }
    }

    // Preview DPI. A low 96 DPI preview hid JPEG ringing around text on pages
    // that were re-encoded but not resized, so the fidelity gate accepted
    // visibly degraded output. 150 DPI keeps glyph edges sharp enough to catch
    // that ringing while staying cheap on ordinary pages.
    private static final int PREVIEW_DPI = 150;

    // Preview resolution is capped so a huge page is not rendered at print
    // resolution just to compare it. 2400 px still resolves text ringing that
    // 1200 px missed. Comic archives lay out one image pixel as one PDF point,
    // so a 1600x2400 px page is 22x33 in; the cap keeps such a page at a
    // manageable height instead of 4950 px at 150 DPI.
    private static final int PREVIEW_MAX_EDGE_PX = 2400;

    private static int previewDpi(PdfDocument doc, int pageIndex) {
        try (PdfPage page = doc.page(pageIndex)) {
            float longEdgeInches = Math.max(page.size().width(), page.size().height()) / 72f;
            if (longEdgeInches <= 0f) return PREVIEW_DPI;
            int capped = Math.round(PREVIEW_MAX_EDGE_PX / longEdgeInches);
            return Math.max(24, Math.min(PREVIEW_DPI, capped));
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return PREVIEW_DPI;
        }
    }

    // Worst per-tile mean absolute difference over a page; a size mismatch fails
    // outright (falling back to the pre-image), never a merely large value.
    private static double worstTileMeanAbsDiff(BufferedImage a, BufferedImage b) {
        if (a == null || b == null) {
            return Double.POSITIVE_INFINITY;
        }
        if (a.getWidth() != b.getWidth() || a.getHeight() != b.getHeight()) {
            return Double.POSITIVE_INFINITY;
        }
        int w = a.getWidth();
        int h = a.getHeight();
        int tile = Math.max(16, Math.min(64, Math.min(w, h)));
        double worst = 0.0;
        for (int ty = 0; ty < h; ty += tile) {
            int th = Math.min(tile, h - ty);
            for (int tx = 0; tx < w; tx += tile) {
                int tw = Math.min(tile, w - tx);
                double d = meanAbsDiff(a, b, tx, ty, tw, th);
                if (d > worst) {
                    worst = d;
                }
            }
        }
        return worst;
    }

    private static double meanAbsDiff(
            BufferedImage a, BufferedImage b, int x0, int y0, int tw, int th) {
        long sum = 0;
        long count = 0;
        for (int y = y0; y < y0 + th; y++) {
            for (int x = x0; x < x0 + tw; x++) {
                int pa = a.getRGB(x, y);
                int pb = b.getRGB(x, y);
                sum += Math.abs(((pa >> 16) & 0xFF) - ((pb >> 16) & 0xFF));
                sum += Math.abs(((pa >> 8) & 0xFF) - ((pb >> 8) & 0xFF));
                sum += Math.abs((pa & 0xFF) - (pb & 0xFF));
                count += 3;
            }
        }
        return count == 0 ? 0.0 : (double) sum / count;
    }

    // Reopens both documents and requires identical extracted text on every page.
    private static boolean sameText(byte[] before, byte[] after, int expectedPages) {
        try (PdfDocument db = PdfDocument.open(before);
             PdfDocument da = PdfDocument.open(after)) {
            if (db.pageCount() != expectedPages || da.pageCount() != expectedPages) return false;
            for (int i = 0; i < expectedPages; i++) {
                try (PdfPage beforePage = db.page(i); PdfPage afterPage = da.page(i)) {
                    if (!Objects.equals(beforePage.extractText(), afterPage.extractText()))
                        return false;
                }
            }
            return true;
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return false;
        }
    }

    // Reopens the candidate and checks it still parses with the expected page count.
    private static boolean valid(byte[] candidate, int expectedPages) {
        try (PdfDocument check = PdfDocument.open(candidate)) {
            return check.pageCount() == expectedPages;
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return false;
        }
    }

    /**
     * Convenience: compress for web delivery (moderate image quality).
     */
    public static byte[] forWeb(PdfDocument doc) {
        return compress(doc, CompressOptions.builder()
                .preset(CompressPreset.WEB)
                .build()).bytes();
    }

    /**
     * Convenience: lossless compression (qpdf structural optimization only).
     */
    public static byte[] lossless(PdfDocument doc) {
        return compress(doc, CompressOptions.builder()
                .preset(CompressPreset.LOSSLESS)
                .build()).bytes();
    }

    /**
     * Convenience: maximum compression (aggressive image optimization + qpdf).
     */
    public static byte[] maximum(PdfDocument doc) {
        return compress(doc, CompressOptions.builder()
                .preset(CompressPreset.MAXIMUM)
                .build()).bytes();
    }

    /**
     * Progressive compression: steps through presets (LOSSLESS -> WEB -> SCREEN -> MAXIMUM with
     * font subsetting) until the output is at or below {@code targetBytes}, returning the smallest
     * result achieved.
     */
    public static byte[] compressToTargetSize(PdfDocument doc, long targetBytes) {
        CompressPreset[] ladder = {
                CompressPreset.LOSSLESS,
                CompressPreset.WEB,
                CompressPreset.SCREEN,
                CompressPreset.MAXIMUM
        };
        byte[] best = null;
        for (CompressPreset preset : ladder) {
            byte[] candidate = compress(doc, CompressOptions.builder()
                    .preset(preset)
                    .subsetFonts(preset != CompressPreset.LOSSLESS)
                    .build()).bytes();
            if (best == null || candidate.length < best.length) {
                best = candidate;
            }
            if (best.length <= targetBytes) {
                return best;
            }
        }
        return best;
    }

    /**
     * Compression result bundled with the compressed PDF bytes.
     */
    public record CompressResultWithBytes(CompressResult result, byte[] bytes) {
        public String summary() { return result.summary(); }
        public String toJson() { return result.toJson(); }
        public long bytesSaved() { return result.bytesSaved(); }
        public double compressionPercent() { return result.compressionPercent(); }
    }
}
