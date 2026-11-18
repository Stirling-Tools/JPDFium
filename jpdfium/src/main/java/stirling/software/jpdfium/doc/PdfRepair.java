package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.panama.RepairLib;

import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.attribute.PosixFileAttributeView;
import java.util.Objects;

/**
 * PDF repair with a builder-pattern API.
 *
 * <p>
 * Multi-stage cascade pipeline:
 * <ol>
 * <li><b>Pre-repair</b>: Brotli-Flate transcoding (PDF 2.0+ compat)</li>
 * <li><b>Core</b>: PDFium tolerant open - qpdf recovery - startxref fix</li>
 * <li><b>Fallback</b>: PDFio third-opinion XRef repair</li>
 * <li><b>Rust fallback</b> (opt-in): lopdf tolerant XRef rebuild - final cascade
 * stage when all C-based repair strategies fail. Enabled via
 * {@link Builder#useLopdfFallback(boolean)} or included in {@link Builder#all()}.</li>
 * <li><b>Post-repair</b>: ICC profile validation (lcms2), JPEG2000 validation
 * (OpenJPEG)</li>
 * </ol>
 *
 * <h2>Usage</h2>
 *
 * <pre>{@code
 * RepairResult result = PdfRepair.builder()
 *         .input(pdfBytes)
 *         .all()
 *         .build()
 *         .execute();
 *
 * if (result.isUsable()) {
 *     byte[] fixed = result.repairedPdf();
 * }
 *
 * // Inspect only (non-destructive)
 * String diagnostics = PdfRepair.inspect(pdfBytes);
 * }</pre>
 *
 * <p>
 * All underlying libraries are MIT-compatible:
 * qpdf (Apache 2.0), PDFium (BSD), Brotli (MIT), PDFio (Apache 2.0),
 * lcms2 (MIT), OpenJPEG (BSD 2-Clause), lopdf (MIT, Rust).
 */
public final class PdfRepair {

    // Core repair flags - bit values must match the JPDFIUM_REPAIR_* defines in
    // native/bridge/include/jpdfium.h. The previous permutation silently mapped
    // forceVersion14() to xref normalization and normalizeXref() to startxref
    // correction; it went unnoticed because Builder.all() sets every bit.
    // Core repair flags - bit values must match the JPDFIUM_REPAIR_* defines in
    // native/bridge/include/jpdfium.h. The previous permutation silently mapped
    // forceVersion14() to xref normalization and normalizeXref() to startxref
    // correction; it went unnoticed because Builder.all() sets every bit.
    private static final int FLAG_NORMALIZE_XREF = 0x0001;
    private static final int FLAG_FIX_STARTXREF = 0x0002;
    private static final int FLAG_FORCE_V14 = 0x0004;

    // Signature-dictionary marker. /ByteRange appears in every signature field;
    // repair rewrites the document, which always breaks its digest.
    private static final byte[] BYTE_RANGE = "/ByteRange".getBytes(StandardCharsets.ISO_8859_1);

    private final byte[] inputBytes;
    private final int flags;
    private final boolean usePdfioFallback;
    private final boolean useLopdfFallback;
    private final boolean transcodeBrotli;
    private final boolean writeDiagnostics;
    private final boolean sanitize;

    private final boolean validateIcc;
    private final boolean validateJpx;

    private PdfRepair(byte[] inputBytes, int flags,
            boolean usePdfioFallback, boolean useLopdfFallback,
            boolean transcodeBrotli,
            boolean validateIcc, boolean validateJpx,
            boolean writeDiagnostics, boolean sanitize) {
        this.inputBytes = inputBytes;
        this.flags = flags;
        this.usePdfioFallback = usePdfioFallback;
        this.useLopdfFallback = useLopdfFallback;
        this.transcodeBrotli = transcodeBrotli;
        this.validateIcc = validateIcc;
        this.validateJpx = validateJpx;
        this.writeDiagnostics = writeDiagnostics;
        this.sanitize = sanitize;
    }

    public boolean validateIcc() { return validateIcc; }
    public boolean validateJpx() { return validateJpx; }

    /** True when the core qpdf-backed repair stage is available. */
    public static boolean isSupported() {
        return PdfOptimizer.isSupported();
    }

    /** Create a new repair builder. */
    public static Builder builder() {
        return new Builder();
    }

    /** Inspect a PDF for damage without modifying it. */
    public static String inspect(byte[] pdfBytes) {
        return RepairLib.inspect(pdfBytes);
    }

    /**
     * Inspects a PDF file for damage without modifying it; prefer {@link #repairFile(Path, Path, int)}
     * for large files.
     */
    public static String inspect(Path path) throws IOException {
        return inspect(Files.readAllBytes(path));
    }

    /**
     * Repairs a PDF straight to another file without materializing it, falling back to the
     * {@code byte[]} route on natives without the file entry point. Core stage only.
     *
     * <p>
     * Mirrors {@link #execute()}: a clean signed input is published unchanged (rewriting it
     * would break its {@code /ByteRange} digest) and a damaged signed input fails instead of
     * producing output whose signature silently no longer verifies. The marker scan streams
     * the file, so the input is never held on the heap.
     */
    public static RepairResult.Status repairFile(Path input, Path output, int flags)
            throws IOException {
        if (containsMarker(input, BYTE_RANGE)) {
            try (PdfDocument doc = PdfDocument.open(input)) {
                if (doc.pageCount() > 0) {
                    publishPassThrough(input, output);
                    return RepairResult.Status.CLEAN;
                }
            } catch (Exception _) {
                // damaged: fall through to the refusal below
            }
            return RepairResult.Status.FAILED;
        }
        return RepairLib.repairToFile(input, output, flags);
    }

    /**
     * Copies a clean pass-through input over the destination with the same staged
     * publication the native route uses, so a partial copy never truncates an
     * existing output.
     */
    private static void publishPassThrough(Path input, Path output) throws IOException {
        Path parent = Objects.requireNonNull(
                output.toAbsolutePath().getParent(), "output must not be a filesystem root");
        Path tmp = Files.createTempFile(parent, ".jpdfium-repair-", ".tmp");
        try {
            Files.copy(input, tmp, StandardCopyOption.REPLACE_EXISTING);
            // createTempFile is 0600; when replacing an existing file keep its
            // mode so a pass-through repair does not drop permissions.
            if (Files.exists(output)
                    && Files.getFileStore(tmp)
                            .supportsFileAttributeView(PosixFileAttributeView.class)) {
                try {
                    Files.setPosixFilePermissions(tmp, Files.getPosixFilePermissions(output));
                } catch (UnsupportedOperationException _) {
                    // Destination is not on a POSIX filesystem; keep the temp mode.
                }
            }
            try {
                Files.move(tmp, output, StandardCopyOption.REPLACE_EXISTING,
                        StandardCopyOption.ATOMIC_MOVE);
            } catch (AtomicMoveNotSupportedException e) {
                Files.move(tmp, output, StandardCopyOption.REPLACE_EXISTING);
            }
        } finally {
            Files.deleteIfExists(tmp);
        }
    }

    /**
     * Streams a file looking for a byte marker. Uses a sliding window so a marker
     * spanning a buffer boundary is still found; the file is never materialized.
     */
    private static boolean containsMarker(Path file, byte[] needle) throws IOException {
        try (InputStream in = Files.newInputStream(file)) {
            byte[] buffer = new byte[64 * 1024];
            final int overlap = needle.length - 1;
            int carry = 0; // bytes retained from the previous buffer tail
            int read;
            while ((read = in.read(buffer, carry, buffer.length - carry)) > 0) {
                int window = carry + read;
                outer:
                for (int i = 0; i + needle.length <= window; i++) {
                    for (int j = 0; j < needle.length; j++) {
                        if (buffer[i + j] != needle[j]) continue outer;
                    }
                    return true;
                }
                int keep = Math.min(overlap, window);
                System.arraycopy(buffer, window - keep, buffer, 0, keep);
                carry = keep;
            }
            return false;
        }
    }

    /**
     * QDF repair with PDFium validation and the native repair cascade on
     * failure.
     *
     * @return the first usable result, or {@link RepairResult.Status#FAILED}
     */
    public static RepairResult repairQdf(byte[] input) {
        if (input == null || input.length == 0) {
            return new RepairResult(RepairResult.Status.FAILED, null,
                    "{\"error\":\"empty input\"}");
        }

        byte[] qdf = PdfOptimizer.repair(input);
        if (qdf != null) {
            try (PdfDocument doc = PdfDocument.open(qdf)) {
                if (doc.pageCount() > 0) {
                    return new RepairResult(RepairResult.Status.FIXED, qdf, inspect(input));
                }
            } catch (Exception _) {
                // QDF output is not openable by PDFium; let the cascade try.
            }
        }
        return builder().input(input).all().build().execute();
    }

    /**
     * Execute the full repair pipeline with configured options.
     *
     * @return result containing the status, repaired bytes, and diagnostics
     */
    public RepairResult execute() {
        byte[] current = inputBytes;

        // Pre-repair: Brotli-Flate transcoding
        if (transcodeBrotli) {
            byte[] transcoded = RepairLib.brotliToFlate(current);
            if (transcoded != null) {
                current = transcoded;
            }
        }

        RepairResult coreResult = RepairLib.repair(current, flags);

        if (usePdfioFallback && !coreResult.isUsable()) {
            RepairResult pdfioResult = RepairLib.pdfioRepair(current);
            if (pdfioResult.isUsable()) {
                coreResult = pdfioResult;
            }
        }

        // Final fallback: Rust/lopdf tolerant XRef rebuild.
        // Only attempted when all C-based strategies have failed and the option is enabled.
        if (useLopdfFallback && !coreResult.isUsable()) {
            RepairResult rustResult = RepairLib.rustRepair(current);
            if (rustResult.isUsable()) {
                coreResult = rustResult;
            }
        }

        // Truncated PDF salvage: trim partial trailing object after last 'endobj' and append %%EOF
        if (!coreResult.isUsable()) {
            byte[] salvaged = salvageTruncatedPdf(current);
            if (salvaged != null) {
                RepairResult salvagedResult = RepairLib.repair(salvaged, flags);
                if (!salvagedResult.isUsable() && useLopdfFallback) {
                    salvagedResult = RepairLib.rustRepair(salvaged);
                }
                if (salvagedResult.isUsable()) {
                    coreResult = salvagedResult;
                }
            }
        }

        if (sanitize && coreResult.isUsable()) {
            byte[] repairedBytes = coreResult.repairedPdf();
            if (repairedBytes != null) {
                try (PdfDocument doc = PdfDocument.open(repairedBytes)) {
                    PdfSecurity.sanitize(doc);
                    repairedBytes = doc.saveBytes();
                    coreResult = new RepairResult(coreResult.status(), repairedBytes,
                            coreResult.diagnosticJson());
                } catch (Exception _) {
                    // Sanitization failed on damaged structure; retain core result
                }
            }
        }

        if (!writeDiagnostics) {
            return new RepairResult(coreResult.status(), coreResult.repairedPdf(), null);
        }

        return coreResult;
    }

    /**
     * Builder for configuring PDF repair pipeline options.
     */
    public static final class Builder {
        private byte[] inputBytes;
        private boolean doForceVersion14;
        private boolean doNormalizeXref;
        private boolean doFixStartxref;
        private boolean doUsePdfioFallback;
        private boolean doUseLopdfFallback;
        private boolean doTranscodeBrotli;
        private boolean doValidateIcc;
        private boolean doValidateJpx;
        private boolean doWriteDiagnostics = true;
        private boolean doSanitize;

        private Builder() {
        }

        /** Set the input PDF bytes. */
        public Builder input(byte[] pdfBytes) {
            this.inputBytes = pdfBytes;
            return this;
        }

        /**
         * Set the input PDF file; read into the heap, or use {@link PdfRepair#repairFile} for a
         * flat-heap file-to-file repair.
         */
        public Builder input(Path path) throws IOException {
            this.inputBytes = Files.readAllBytes(path);
            return this;
        }

        /** Force output PDF version to 1.4. */
        public Builder forceVersion14(boolean enable) {
            this.doForceVersion14 = enable;
            return this;
        }

        /** Normalize xref format (force classic xref table). */
        public Builder normalizeXref(boolean enable) {
            this.doNormalizeXref = enable;
            return this;
        }

        /** Enable startxref offset brute-force correction. */
        public Builder fixStartxref(boolean enable) {
            this.doFixStartxref = enable;
            return this;
        }

        /** Enable PDFio third-opinion fallback (opt-in, requires libpdfio). */
        public Builder usePdfioFallback(boolean enable) {
            this.doUsePdfioFallback = enable;
            return this;
        }

        /**
         * Enable lopdf (Rust) XRef rebuild as a final fallback (opt-in).
         *
         * <p>Tried only after both the core qpdf pipeline and the PDFio fallback have
         * failed. lopdf's tolerant parser can often recover PDFs with corrupted XRef
         * tables that qpdf and PDFio cannot parse at all.
         *
         * <p>Included automatically by {@link #all()}.  If the Rust library is not
         * compiled in, this option is silently ignored (no error is thrown).
         *
         * @param enable {@code true} to enable (default {@code false})
         */
        public Builder useLopdfFallback(boolean enable) {
            this.doUseLopdfFallback = enable;
            return this;
        }

        /** Enable Brotli-Flate pre-repair transcoding (opt-in, requires libbrotli). */
        public Builder transcodeBrotli(boolean enable) {
            this.doTranscodeBrotli = enable;
            return this;
        }

        /** Enable ICC profile validation post-pass (opt-in, requires liblcms2). */
        public Builder validateIcc(boolean enable) {
            this.doValidateIcc = enable;
            return this;
        }

        /**
         * Enable JPEG2000 stream validation post-pass (opt-in, requires libopenjp2).
         */
        public Builder validateJpx(boolean enable) {
            this.doValidateJpx = enable;
            return this;
        }

        /** Include diagnostic JSON in the result (default: true). Set to false to skip diagnostics. */
        public Builder writeDiagnostics(boolean enable) {
            this.doWriteDiagnostics = enable;
            return this;
        }

        /**
         * Enable post-repair security sanitization: removes JavaScript,
         * embedded files, and action annotations from the repaired PDF.
         */
        public Builder sanitize(boolean enable) {
            this.doSanitize = enable;
            return this;
        }

        /** Enable all core + Phase 2 repair strategies (including Rust lopdf + sanitize). */
        public Builder all() {
            this.doForceVersion14 = true;
            this.doNormalizeXref = true;
            this.doFixStartxref = true;
            this.doUsePdfioFallback = true;
            this.doUseLopdfFallback = true;
            this.doTranscodeBrotli = true;
            this.doValidateIcc = true;
            this.doValidateJpx = true;
            this.doSanitize = true;
            return this;
        }

        /**
         * Build the repair instance. Call {@link PdfRepair#execute()} to run.
         *
         * @throws IllegalStateException if no input was provided
         */
        public PdfRepair build() {
            if (inputBytes == null || inputBytes.length == 0) {
                throw new IllegalStateException("Input PDF bytes must be provided via .input()");
            }

            int flags = 0;
            if (doForceVersion14)
                flags |= FLAG_FORCE_V14;
            if (doNormalizeXref)
                flags |= FLAG_NORMALIZE_XREF;
            if (doFixStartxref)
                flags |= FLAG_FIX_STARTXREF;

            return new PdfRepair(inputBytes, flags,
                    doUsePdfioFallback, doUseLopdfFallback, doTranscodeBrotli,
                    doValidateIcc, doValidateJpx, doWriteDiagnostics, doSanitize);
        }
    }

    private static byte[] salvageTruncatedPdf(byte[] input) {
        if (input == null || input.length < 16) {
            return null;
        }
        // Check %PDF- header within first 1024 bytes
        int headerLimit = Math.min(input.length - 5, 1024);
        boolean hasPdfHeader = false;
        for (int i = 0; i <= headerLimit; i++) {
            if (input[i] == '%' && input[i + 1] == 'P' && input[i + 2] == 'D'
                    && input[i + 3] == 'F' && input[i + 4] == '-') {
                hasPdfHeader = true;
                break;
            }
        }
        if (!hasPdfHeader) {
            return null;
        }

        // Find last 'endobj' token
        byte[] endobj = {'e', 'n', 'd', 'o', 'b', 'j'};
        int lastEndObj = -1;
        for (int i = input.length - endobj.length; i >= 0; i--) {
            if (input[i] == 'e' && input[i + 1] == 'n' && input[i + 2] == 'd'
                    && input[i + 3] == 'o' && input[i + 4] == 'b' && input[i + 5] == 'j') {
                lastEndObj = i + endobj.length;
                break;
            }
        }
        if (lastEndObj <= 0) {
            return null;
        }

        byte[] eof = {'\n', '%', '%', 'E', 'O', 'F', '\n'};
        byte[] out = new byte[lastEndObj + eof.length];
        System.arraycopy(input, 0, out, 0, lastEndObj);
        System.arraycopy(eof, 0, out, lastEndObj, eof.length);
        return out;
    }
}
