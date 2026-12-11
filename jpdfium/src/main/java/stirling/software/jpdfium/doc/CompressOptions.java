package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.ProcessingMode;

import java.util.Objects;

/**
 * Options for PDF compression (builder pattern).
 *
 * <pre>{@code
 * CompressOptions opts = CompressOptions.builder()
 *     .imageQuality(75)
 *     .maxImageDpi(150)
 *     .optimizeStreams(true)
 *     .removeUnusedObjects(true)
 *     .removeMetadata(true)
 *     .preset(CompressPreset.WEB)
 *     .build();
 * }</pre>
 */
public final class CompressOptions {

    private final int imageQuality;       // JPEG quality 1-100, -1 = skip
    private final int maxImageDpi;        // max DPI for downsampling, -1 = skip
    private final int maxImageEdgePx;     // longest image edge in pixels, 0 = skip
    private final boolean convertPngToJpeg;
    private final boolean reencodeWithoutResize;
    private final boolean jpegProgressive;
    private final boolean ccittG4;
    private final boolean jbig2;
    private final boolean optimizeStreams;
    private final boolean removeUnusedObjects;
    private final boolean removeMetadata;
    private final PreservationMode preservationMode;
    private final ProcessingMode processingMode;
    private final boolean useZopfliDeflate;  // Rust: zopfli post-processing pass
    private final int zopfliIterations;      // Rust: zopfli iteration count
    private final int zopfliMaxInputBytes;   // Rust: skip zopfli above this size, 0 = unlimited
    private final boolean subsetFonts;       // Subset already-embedded TrueType/OpenType fonts
    private final boolean reSubsetTaggedFonts; // Re-subset fonts that already carry a subset tag

    private CompressOptions(Builder b) {
        this.imageQuality = b.imageQuality;
        this.maxImageDpi = b.maxImageDpi;
        this.maxImageEdgePx = b.maxImageEdgePx;
        this.convertPngToJpeg = b.convertPngToJpeg;
        this.reencodeWithoutResize = b.reencodeWithoutResize;
        this.jpegProgressive = b.jpegProgressive;
        this.ccittG4 = b.ccittG4;
        this.jbig2 = b.jbig2;
        this.optimizeStreams = b.optimizeStreams;
        this.removeUnusedObjects = b.removeUnusedObjects;
        this.removeMetadata = b.removeMetadata;
        this.preservationMode = b.preservationMode;
        this.processingMode = b.processingMode;
        this.useZopfliDeflate = b.useZopfliDeflate;
        this.zopfliIterations = b.zopfliIterations;
        this.zopfliMaxInputBytes = b.zopfliMaxInputBytes;
        this.subsetFonts = b.subsetFonts;
        this.reSubsetTaggedFonts = b.reSubsetTaggedFonts;
    }

    public int imageQuality() { return imageQuality; }
    public int maxImageDpi() { return maxImageDpi; }
    /**
     * Longest allowed image edge in pixels. Images above it are downsampled
     * regardless of their effective DPI, which is the only usable size signal
     * for documents whose pages are sized 1 image pixel = 1 PDF point (comic
     * archives and many image-only PDFs report 72 DPI on every page).
     * {@code 0} disables the cap.
     */
    public int maxImageEdgePx() { return maxImageEdgePx; }
    /**
     * Whether 8-bit gray/RGB images stored with a non-JPEG filter are
     * re-encoded as JPEG at {@link #imageQuality()}. Unlike earlier releases
     * this is honoured: the option previously only gated whether the image
     * pass ran. Requires {@code imageQuality > 0}; an image is only rewritten
     * when the JPEG is smaller than its current encoded stream.
     */
    public boolean convertPngToJpeg() { return convertPngToJpeg; }
    /**
     * Whether an image that is not downsampled may still be lossily re-encoded
     * (JPEG quality-only re-encoding, and non-JPEG to JPEG conversion).
     * <p>Defaults to {@code false}: existing callers that only set a DPI or edge
     * threshold keep the historic downsampling-only behaviour and never degrade
     * a below-threshold image. Enable this, or ask for a quality with no resize
     * threshold at all ({@code maxImageDpi <= 0 && maxImageEdgePx <= 0}), to
     * opt in.
     */
    public boolean reencodeWithoutResize() { return reencodeWithoutResize; }
    /**
     * Encode rewritten images as progressive JPEG. Saves a further 4-5% on
     * photographic scans; baseline remains the default for maximum reader
     * compatibility.
     */
    public boolean jpegProgressive() { return jpegProgressive; }
    /**
     * Re-encode bilevel images as CCITT G4. Disabled by default: the existing
     * compressed stream is preserved unless this is explicitly enabled.
     */
    public boolean ccittG4() { return ccittG4; }
    /**
     * Re-encode bilevel images as JBIG2. Disabled by default because it
     * allocates one byte per pixel during encoding; enable only when the
     * smaller output is worth the cost.
     */
    public boolean jbig2() { return jbig2; }
    public boolean optimizeStreams() { return optimizeStreams; }
    public boolean removeUnusedObjects() { return removeUnusedObjects; }
    public boolean removeMetadata() { return removeMetadata; }
    /**
     * Preservation contract for this run: which actions are allowed and how
     * much preview drift the verify-and-rollback pass tolerates. Defaults to
     * {@link PreservationMode#VISUALLY_CONSTRAINED}; a preset sets it and an
     * explicit call overrides the preset.
     */
    public PreservationMode preservationMode() { return preservationMode; }
    /** Processing mode for batch operations (streaming, parallel, or both). */
    public ProcessingMode processingMode() { return processingMode; }
    /**
     * Whether to run a Rust/zopfli post-processing pass on the compressed PDF.
     * When {@code true}, lopdf + zopfli recompresses all FlateDecode streams,
     * typically saving an additional 10-25% compared to standard DEFLATE.
     * Requires Rust integration compiled into the native library; if unavailable
     * (returns {@code JPDFIUM_ERR_NATIVE}) the step is silently skipped.
     * Default: {@code false}.
     */
    public boolean useZopfliDeflate() { return useZopfliDeflate; }
    /**
     * Number of zopfli iterations for the DEFLATE recompression pass.
     * Higher values produce smaller output at the cost of more CPU time.
     * Typical values: 5 (fast), 15 (default), 100 (maximum quality).
     * Only used when {@link #useZopfliDeflate()} is {@code true}.
     */
    public int zopfliIterations() { return zopfliIterations; }
    /**
     * Skip the Rust/zopfli pass when the input exceeds this many bytes.
     * {@code 0} means unlimited. Use to bound worst-case zopfli cost on large
     * files. Only used when {@link #useZopfliDeflate()} is {@code true}.
     */
    public int zopfliMaxInputBytes() { return zopfliMaxInputBytes; }
    /**
     * Whether to subset already-embedded TrueType/OpenType fonts in-place.
     * Default: {@code false}. This pass rewrites font programs, so callers opt
     * in after deciding their text/render contract.
     */
    public boolean subsetFonts() { return subsetFonts; }
    /**
     * Whether to re-subset fonts that already carry a subset tag (e.g. {@code ABCDEF+FontName}).
     * Default: {@code false}.
     */
    public boolean reSubsetTaggedFonts() { return reSubsetTaggedFonts; }

    /**
     * @deprecated the option was removed; the lossless path no longer recompresses
     *     images separately. Always returns {@code false}.
     */
    @Deprecated
    public boolean recompressLossless() { return false; }

    /**
     * @deprecated the option was removed; page thumbnails are no longer stripped.
     *     Always returns {@code false}.
     */
    @Deprecated
    public boolean removeThumbnails() { return false; }

    public static Builder builder() { return new Builder(); }

    public static final class Builder {
        private int imageQuality = -1;
        private int maxImageDpi = -1;
        private int maxImageEdgePx;
        private boolean convertPngToJpeg;
        private boolean reencodeWithoutResize;
        private boolean jpegProgressive;
        private boolean ccittG4;
        private boolean jbig2;
        private boolean optimizeStreams = true;
        private boolean removeUnusedObjects = true;
        private boolean removeMetadata;
        private PreservationMode preservationMode = PreservationMode.VISUALLY_CONSTRAINED;
        private ProcessingMode processingMode = ProcessingMode.DEFAULT;
        private boolean useZopfliDeflate;
        private int zopfliIterations = 15;
        private int zopfliMaxInputBytes;
        private boolean subsetFonts;
        private boolean reSubsetTaggedFonts;

        private Builder() {}

        /** JPEG compression quality (1-100). -1 to skip image recompression. */
        public Builder imageQuality(int q) {
            this.imageQuality = q;
            return this;
        }
        /** Maximum image DPI. Images above this will be downsampled. -1 to skip. */
        public Builder maxImageDpi(int dpi) {
            this.maxImageDpi = dpi;
            return this;
        }
        /**
         * Longest allowed image edge in pixels; images above it are downsampled
         * even when their effective DPI is below {@link #maxImageDpi(int)}.
         * {@code 0} disables the cap.
         */
        public Builder maxImageEdgePx(int px) {
            this.maxImageEdgePx = Math.max(0, px);
            return this;
        }
        /**
         * Re-encode 8-bit gray/RGB images that are not already JPEG as JPEG at
         * {@link #imageQuality(int)}. Only applied when the result is smaller
         * than the current encoded stream.
         */
        public Builder convertPngToJpeg(boolean v) {
            this.convertPngToJpeg = v;
            return this;
        }
        /**
         * Allow lossy re-encoding of images that are not downsampled. Disabled
         * by default so a DPI/edge threshold alone never degrades an image that
         * is already below it. A quality-only request (no resize threshold at
         * all) also opts in.
         */
        public Builder reencodeWithoutResize(boolean v) {
            this.reencodeWithoutResize = v;
            return this;
        }
        /**
         * Encode rewritten images as progressive JPEG. Requires
         * {@code imageQuality > 0}; baseline remains the default.
         */
        public Builder jpegProgressive(boolean v) {
            this.jpegProgressive = v;
            return this;
        }
        /** Enable or disable CCITT G4 re-encoding for bilevel images (disabled by default). */
        public Builder ccittG4(boolean v) {
            this.ccittG4 = v;
            return this;
        }
        /** Enable or disable JBIG2 re-encoding for bilevel images (disabled by default). */
        public Builder jbig2(boolean v) {
            this.jbig2 = v;
            return this;
        }
        /** Generate object streams and cross-reference streams (qpdf). */
        public Builder optimizeStreams(boolean v) {
            this.optimizeStreams = v;
            return this;
        }
        /** Remove unreferenced objects. */
        public Builder removeUnusedObjects(boolean v) {
            this.removeUnusedObjects = v;
            return this;
        }
        /** Strip XMP and document metadata. */
        public Builder removeMetadata(boolean v) {
            this.removeMetadata = v;
            return this;
        }
        /**
         * Set the preservation contract. Defaults to
         * {@link PreservationMode#VISUALLY_CONSTRAINED}; overrides the value
         * set by {@link #preset(CompressPreset)}.
         */
        public Builder preservationMode(PreservationMode mode) {
            this.preservationMode = Objects.requireNonNull(mode, "mode");
            return this;
        }
        /** Apply a preset, overriding current values. Individual setters can override after. */
        public Builder preset(CompressPreset preset) {
            this.imageQuality = preset.imageQuality();
            this.maxImageDpi = preset.maxImageDpi();
            this.convertPngToJpeg = preset.convertPngToJpeg();
            this.optimizeStreams = preset.optimizeStreams();
            this.removeMetadata = preset.removeMetadata();
            this.preservationMode = preset.preservationMode();
            this.useZopfliDeflate = preset.useZopfliDeflate();
            this.subsetFonts = preset.subsetFonts();
            return this;
        }

        /** Set processing mode for batch operations (streaming, parallel, or both). */
        public Builder processingMode(ProcessingMode mode) {
            this.processingMode = mode;
            return this;
        }

        /**
         * Enable Rust/zopfli DEFLATE recompression as a post-processing pass.
         *
         * <p>When {@code true}, after the qpdf structural pass JPDFium runs
         * lopdf + zopfli over the output to produce smaller FlateDecode streams
         * (typically 10-25% further reduction). This pass is slow - use it only
         * for archival or batch-offline workloads where CPU time is not critical.
         *
         * <p>If the Rust library is not compiled in ({@code JPDFIUM_ERR_NATIVE})
         * this option is silently ignored and the result of the existing qpdf pass
         * is returned unchanged.
         *
         * @param enable {@code true} to enable (default {@code false})
         */
        public Builder useZopfliDeflate(boolean enable) {
            this.useZopfliDeflate = enable;
            return this;
        }

        /**
         * Set the number of zopfli iterations for the DEFLATE recompression pass.
         *
         * <p>Higher values produce smaller output at the cost of more CPU time.
         * Ignored unless {@link #useZopfliDeflate(boolean)} is {@code true}.
         *
         * @param iterations iteration count (5=fast, 15=default, 100=maximum)
         */
        public Builder zopfliIterations(int iterations) {
            this.zopfliIterations = Math.max(1, iterations);
            return this;
        }

        /**
         * Skip the zopfli pass when the input exceeds {@code bytes} (0 = unlimited).
         * Bounds worst-case cost on large files. Ignored unless
         * {@link #useZopfliDeflate(boolean)} is {@code true}.
         */
        public Builder zopfliMaxInputBytes(int bytes) {
            this.zopfliMaxInputBytes = Math.max(0, bytes);
            return this;
        }

        /**
         * Subset already-embedded TrueType/OpenType fonts. Default {@code false}: the pass
         * rewrites font programs, so callers opt in after their own text/render contract.
         */
        public Builder subsetFonts(boolean v) {
            this.subsetFonts = v;
            return this;
        }

        /**
         * Whether to re-subset fonts that already carry a subset tag (e.g. {@code ABCDEF+FontName}).
         * Default {@code false}.
         */
        public Builder reSubsetTaggedFonts(boolean v) {
            this.reSubsetTaggedFonts = v;
            return this;
        }

        /**
         * @deprecated removed option; no-op retained for binary compatibility.
         */
        @Deprecated
        @SuppressWarnings("unused")
        public Builder recompressLossless(boolean ignored) { return this; }

        /**
         * @deprecated removed option; no-op retained for binary compatibility.
         */
        @Deprecated
        @SuppressWarnings("unused")
        public Builder removeThumbnails(boolean ignored) { return this; }

        public CompressOptions build() { return new CompressOptions(this); }
    }
}
