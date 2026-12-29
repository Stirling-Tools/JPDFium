package stirling.software.jpdfium.panama;

import java.awt.image.BufferedImage;
import java.awt.image.DataBufferInt;
import java.util.concurrent.atomic.AtomicBoolean;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.exception.PdfCorruptException;
import stirling.software.jpdfium.exception.PdfPasswordException;
import stirling.software.jpdfium.exception.RedactIncompleteException;
import stirling.software.jpdfium.exception.RedactUnverifiableException;
import stirling.software.jpdfium.exception.RedactedSaveException;
import stirling.software.jpdfium.exception.UncommittedMarksException;
import stirling.software.jpdfium.internal.PixelFormat;
import stirling.software.jpdfium.internal.RenderedPageView;
import stirling.software.jpdfium.model.RenderResult;
import stirling.software.jpdfium.model.SaveOptions;

import java.io.IOException;
import java.io.OutputStream;
import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.invoke.MethodHandle;
import java.nio.ByteBuffer;
import java.nio.channels.Channels;
import java.nio.channels.FileChannel;
import java.nio.channels.WritableByteChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.nio.file.attribute.PosixFilePermissions;
import java.util.List;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.locks.Lock;

import static java.lang.foreign.ValueLayout.ADDRESS;
import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import static java.lang.foreign.ValueLayout.JAVA_FLOAT;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_LONG;

/**
 * Thin Java-friendly wrapper around the jextract-generated {@link JpdfiumH}.
 * Handles NativeLoader bootstrap, Arena lifecycle, String/MemorySegment conversion,
 * and result-code to exception translation.
 *
 * <p>PDFium keeps process-wide mutable state, so it is not thread-safe even across
 * independent documents. Every method here submits to {@link PdfiumRuntime}, which
 * makes concurrent calls safe. A single document handle must still not be accessed
 * concurrently - the domain prevents native corruption, not logical interleaving.
 *
 * <p>Advanced feature bindings are split into focused companion classes:
 * {@link Pcre2Lib}, {@link FlashTextLib}, {@link FontLib},
 * {@link GlyphLib}, {@link XmpLib}, {@link IcuLib}.
 */
public final class JpdfiumLib {

    public static final int OK                     =   0;
    public static final int ERR_INVALID            =  -1;
    public static final int ERR_IO                 =  -2;
    public static final int ERR_PASSWORD           =  -3;
    public static final int ERR_NOT_FOUND          =  -4;
    public static final int ERR_REDACTED_SAVE      =  -5;
    public static final int ERR_UNCOMMITTED_MARKS  =  -6;
    public static final int ERR_REDACT_INCOMPLETE  =  -7;
    public static final int ERR_REDACT_UNVERIFIABLE =  -8;
    /** Output exceeded the in-memory byte budget; use a file-backed save path. */
    public static final int ERR_TOO_LARGE          =  -9;
    /** The native call modified content and then failed; the document no longer matches disk. */
    public static final int ERR_CONTENT_MUTATED    = -10;
    public static final int ERR_ALLOC              = -12;

    // Image placement positions (match JPDFIUM_POSITION_* constants and Position enum ordinals)
    public static final int POSITION_TOP_LEFT      = 0;
    public static final int POSITION_TOP_CENTER    = 1;
    public static final int POSITION_TOP_RIGHT     = 2;
    public static final int POSITION_MIDDLE_LEFT   = 3;
    public static final int POSITION_CENTER        = 4;
    public static final int POSITION_MIDDLE_RIGHT  = 5;
    public static final int POSITION_BOTTOM_LEFT   = 6;
    public static final int POSITION_BOTTOM_CENTER = 7;
    public static final int POSITION_BOTTOM_RIGHT  = 8;

    // Shared scratch outputs for leaf downcalls. Every access runs inside the
    // PdfiumRuntime domain, which is reentrant: a value must be consumed before
    // any reentrant call that reuses the same slot. Distinct slots (INT vs FLOAT
    // vs ADDR) may nest; the same slot must never be live across a nested
    // JpdfiumLib call.
    private static final Arena GLOBAL = Arena.global();
    private static final MemorySegment INT_SCRATCH    = GLOBAL.allocate(JAVA_INT);
    private static final MemorySegment INT2_SCRATCH   = GLOBAL.allocate(JAVA_INT);
    private static final MemorySegment LONG_SCRATCH   = GLOBAL.allocate(JAVA_LONG);
    private static final MemorySegment FLOAT_SCRATCH  = GLOBAL.allocate(JAVA_FLOAT);
    private static final MemorySegment FLOAT2_SCRATCH = GLOBAL.allocate(JAVA_FLOAT);
    private static final MemorySegment ADDR_SCRATCH   = GLOBAL.allocate(ADDRESS);

    /** Maps live bridge page handles to their owning document handle. */
    private static final ConcurrentHashMap<Long, Long> PAGE_TO_DOC = new ConcurrentHashMap<>();

    /** Documents that must not use the direct in-memory save path. */
    private static final Set<Long> UNSAFE_FOR_DIRECT_SAVE_DOCS = ConcurrentHashMap.newKeySet();

    private static void markDocUnsafeForDirectSave(long doc) {
        UNSAFE_FOR_DIRECT_SAVE_DOCS.add(doc);
    }

    private static void markPageDocUnsafeForDirectSave(long page) {
        Long doc = PAGE_TO_DOC.get(page);
        if (doc != null) UNSAFE_FOR_DIRECT_SAVE_DOCS.add(doc);
    }

    /**
     * Unlimited by default. Set a finite budget for untrusted documents.
     * Negative values are invalid configuration and are rejected.
     */
    private static final long DEFAULT_MAX_RENDER_PIXELS = 0L;

    static {
        NativeLoader.ensureLoaded();
        // Renderer selection is fixed for the JVM lifetime. Skia is the default
        // when the native build includes it; -Djpdfium.renderer=agg (or
        // JPDFIUM_RENDERER=agg) forces the legacy AGG backend, =skia forces
        // Skia with an AGG fallback on builds that lack it.
        String renderer = System.getProperty(
                "jpdfium.renderer", System.getenv().getOrDefault("JPDFIUM_RENDERER", ""));
        int rc;
        if ("agg".equalsIgnoreCase(renderer)) {
            rc = JpdfiumH.jpdfium_init_ex(0);
        } else if ("skia".equalsIgnoreCase(renderer)) {
            rc = JpdfiumH.jpdfium_init_ex(1);
            if (rc != OK) {
                System.err.println(
                        "jpdfium: Skia renderer requested but this native build has no Skia; using AGG");
                rc = JpdfiumH.jpdfium_init();
            }
        } else {
            rc = JpdfiumH.jpdfium_init();
        }
        if (rc != OK) throw new JPDFiumException("jpdfium_init failed: " + rc);
        RedactImageDecoder.install();
        // JVM-exit teardown quiesces first, then destroys only when no live
        // resources remain (the OS reclaims the rest). Never force-destroys an
        // active library for cosmetic teardown.
        // Platform thread required: virtual threads cannot be shutdown hooks.
        Runtime.getRuntime().addShutdownHook(Thread.ofPlatform().unstarted(PdfiumRuntime::shutdownOnJvmExit));
    }

    private JpdfiumLib() {}

    /**
     * Runs library init on first call. Document-less APIs (font registry)
     * need this: without it their process-global state is unusable.
     */
    public static void ensureInitialized() {}

    /** Active renderer after init: 0 = AGG, 1 = Skia. */
    public static int activeRenderer() {
        return JpdfiumH.jpdfium_active_renderer();
    }

    /** Whether the Skia renderer is active for this JVM. */
    public static boolean isSkiaActive() {
        return activeRenderer() == 1;
    }

    /** Bridge ABI version the loaded native library speaks (must match Java's expectation). */
    public static int abiVersion() {
        return PdfiumRuntime.executeInt(JpdfiumH::jpdfium_abi_version);
    }

    /** Native layout probe (pointer width, struct geometry); unknown ids return -1. */
    public static long abiQuery(int query) {
        return PdfiumRuntime.executeLong(() -> JpdfiumH.jpdfium_abi_query(query));
    }

    /** Expected bridge ABI version (mirrors {@code JPDFIUM_ABI_VERSION}). */
    public static final int EXPECTED_ABI_VERSION = 3;
    /** Expected native pointer width: all supported targets are 64-bit. */
    public static final long EXPECTED_PTR_SIZE = 8;
    /** Expected {@code sizeof(FS_RECTF)}: four floats, no padding. */
    public static final long EXPECTED_RECTF_SIZE = 16;
    /** Expected {@code offsetof(FS_RECTF, right)}. */
    public static final long EXPECTED_RECTF_RIGHT_OFFSET = 8;
    /**
     * Expected {@code sizeof(FPDF_FILEWRITE)}: {@code int version} plus a
     * function pointer (with padding on 64-bit). Must match the
     * {@code FPDF_FILEWRITE_LAYOUT} used for the save-with-version upcall.
     */
    public static final long EXPECTED_FILEWRITE_SIZE = 16;
    /** Query ids mirroring {@code JPDFIUM_ABI_QUERY_*}. */
    public static final int ABI_Q_PTR_SIZE = 0;
    public static final int ABI_Q_RECTF_SIZE = 1;
    public static final int ABI_Q_RECTF_RIGHT = 2;
    public static final int ABI_Q_ULONG_SIZE = 3;
    public static final int ABI_Q_RECTF_LEFT = 4;
    public static final int ABI_Q_RECTF_BOTTOM = 5;
    public static final int ABI_Q_RECTF_TOP = 6;
    public static final int ABI_Q_MATRIX_SIZE = 7;
    public static final int ABI_Q_FILEWRITE_SIZE = 8;
    public static final int ABI_Q_FILEWRITE_VERSION = 9;
    public static final int ABI_Q_HAS_SKIA = 10;
    public static final int ABI_Q_HAS_QPDF = 11;

    /**
     * ABI probes used by the loader, deliberately outside the execution domain.
     *
     * <p>{@link NativeLoader} verifies the ABI while loading the library, and
     * {@code JpdfiumLib}'s own class initializer calls
     * {@code NativeLoader.ensureLoaded()}. If these probes went through
     * {@link PdfiumRuntime}, two things break:
     *
     * <ul>
     *   <li>QPDF stops being independent of PDFium. {@code QpdfLib}'s first use
     *       resolves a symbol, which loads the library, which probes the ABI
     *       through the domain - so a QPDF operation blocks whenever any thread
     *       holds the domain, which is the opposite of the intended split.</li>
     *   <li>A class-initialization cycle: loader waits on {@code JpdfiumLib}
     *       while {@code JpdfiumLib}'s initializer waits on the loader.</li>
     * </ul>
     *
     * <p>Safe because these are constant getters that touch no document, page
     * or mutable state. They read the same values the domain-guarded
     * {@link #abiVersion()} and {@link #abiQuery(int)} do; the domain adds
     * nothing to a constant read.
     */
    static int abiVersionUnguarded() {
        return JpdfiumH.jpdfium_abi_version();
    }

    /** Unguarded {@link #abiQuery(int)}; see {@link #abiVersionUnguarded()}. */
    static long abiQueryUnguarded(int query) {
        return JpdfiumH.jpdfium_abi_query(query);
    }

    /**
     * Verifies the packaged Java/native combination against every exposed ABI
     * probe: version, pointer width, {@code unsigned long} width (platform
     * dependent in {@code FPDF_FILEACCESS}/{@code FPDF_FILEWRITE}), PDFium
     * struct geometry, {@code FPDF_FILEWRITE} version (must be 1 per
     * {@code fpdf_save.h}), and feature/build identity (Skia/QPDF presence).
     *
     * <p>Called by {@link NativeLoader} during loading, so it uses the
     * unguarded probes: see {@link #abiVersionUnguarded()} for why acquiring the
     * execution domain here would be wrong. A mismatch fails before any
     * document is processed.
     *
     * @throws JPDFiumException on any mismatch, naming the offending component
     */
    public static void checkAbiCompatible() {
        checkAbiCompatible(abiVersionUnguarded(), abiQueryUnguarded(0),
                abiQueryUnguarded(1), abiQueryUnguarded(2), abiQueryUnguarded(3),
                abiQueryUnguarded(4), abiQueryUnguarded(5), abiQueryUnguarded(6),
                abiQueryUnguarded(7), abiQueryUnguarded(8), abiQueryUnguarded(9),
                abiQueryUnguarded(10), abiQueryUnguarded(11));
    }

    /**
     * Testable ABI verification over explicit actual values (no native call).
     *
     * @param version   native {@code jpdfium_abi_version()} result
     * @param ptrSize   native pointer-width probe result
     * @param rectfSize native {@code FS_RECTF} size probe result
     * @param rightOff  native {@code FS_RECTF.right} offset probe result
     * @param ulongSize native {@code sizeof(unsigned long)} probe result
     * @param leftOff   native {@code FS_RECTF.left} offset probe result
     * @param bottomOff native {@code FS_RECTF.bottom} offset probe result
     * @param topOff    native {@code FS_RECTF.top} offset probe result
     * @param matrixSize native {@code sizeof(FS_MATRIX)} probe result
     * @param fileWriteSize native {@code sizeof(FPDF_FILEWRITE)} probe result
     * @param fileWriteVersion native {@code FPDF_FILEWRITE} version probe (must be 1)
     * @param hasSkia   native Skia-build probe (0/1)
     * @param hasQpdf   native QPDF-build probe (0/1)
     * @throws JPDFiumException on any mismatch, naming the offending component
     */
    static void checkAbiCompatible(int version, long ptrSize, long rectfSize, long rightOff,
            long ulongSize, long leftOff, long bottomOff, long topOff, long matrixSize,
            long fileWriteSize, long fileWriteVersion, long hasSkia, long hasQpdf) {
        if (version != EXPECTED_ABI_VERSION) {
            throw new JPDFiumException(
                    "Unsupported native bridge ABI version " + version + " (expected "
                            + EXPECTED_ABI_VERSION + " on " + NativeLoader.detectPlatform() + ")");
        }
        if (ptrSize != EXPECTED_PTR_SIZE) {
            throw new JPDFiumException("Unsupported native pointer width " + ptrSize + " (expected "
                    + EXPECTED_PTR_SIZE + " on " + NativeLoader.detectPlatform() + ")");
        }
        if (rectfSize != EXPECTED_RECTF_SIZE) {
            throw new JPDFiumException("Unsupported FS_RECTF size " + rectfSize + " (expected "
                    + EXPECTED_RECTF_SIZE + " on " + NativeLoader.detectPlatform() + ")");
        }
        if (rightOff != EXPECTED_RECTF_RIGHT_OFFSET) {
            throw new JPDFiumException("Unsupported FS_RECTF.right offset " + rightOff + " (expected "
                    + EXPECTED_RECTF_RIGHT_OFFSET + " on " + NativeLoader.detectPlatform() + ")");
        }
        // Unsigned long is platform-dependent (LP64 vs LLP64): PDFium uses it
        // in FPDF_FILEACCESS/FPDF_FILEWRITE and signature string lengths. The
        // probe must equal the host canonical C long width that the Java FFM
        // mappings assume (see PdfVersionConverter): accepting either width
        // would pass a bridge whose C layouts disagree with this JVM, and the
        // callback would then read a truncated or over-wide size on Windows.
        long expectedUlong = Linker.nativeLinker().canonicalLayouts().get("long").byteSize();
        if (ulongSize != expectedUlong) {
            throw new JPDFiumException("Unsupported native unsigned long width " + ulongSize
                    + " (expected " + expectedUlong + " on " + NativeLoader.detectPlatform() + ")");
        }
        if (leftOff != 0) {
            throw new JPDFiumException("Unsupported FS_RECTF.left offset " + leftOff
                    + " (expected 0 on " + NativeLoader.detectPlatform() + ")");
        }
        if (topOff != 4) {
            throw new JPDFiumException("Unsupported FS_RECTF.top offset " + topOff
                    + " (expected 4 on " + NativeLoader.detectPlatform() + ")");
        }
        if (bottomOff != 12) {
            throw new JPDFiumException("Unsupported FS_RECTF.bottom offset " + bottomOff
                    + " (expected 12 on " + NativeLoader.detectPlatform() + ")");
        }
        if (matrixSize != 24) {
            throw new JPDFiumException("Unsupported FS_MATRIX size " + matrixSize
                    + " (expected 24 on " + NativeLoader.detectPlatform() + ")");
        }
        if (fileWriteVersion != 1) {
            throw new JPDFiumException("Unsupported FPDF_FILEWRITE version " + fileWriteVersion
                    + " (expected 1 per fpdf_save.h on " + NativeLoader.detectPlatform() + ")");
        }
        if (fileWriteSize != EXPECTED_FILEWRITE_SIZE) {
            throw new JPDFiumException("Unsupported FPDF_FILEWRITE size " + fileWriteSize
                    + " (expected " + EXPECTED_FILEWRITE_SIZE + " on "
                    + NativeLoader.detectPlatform() + ")");
        }
        // Feature identity is informational at handshake time (Skia/QPDF
        // absence surfaces as ERR_NOT_FOUND or renderer fallback at use time),
        // but unknown probe values (-1) mean an old bridge that predates the
        // probe and must be rejected.
        if (hasSkia < 0 || hasSkia > 1 || hasQpdf < 0 || hasQpdf > 1) {
            throw new JPDFiumException("Unsupported feature-identity probe hasSkia=" + hasSkia
                    + " hasQpdf=" + hasQpdf + " on " + NativeLoader.detectPlatform()
                    + " (bridge predates feature probes; rebuild natives)");
        }
    }

    static void checkAbiCompatible(int version, long ptrSize, long rectfSize, long rightOff) {
        // Backwards-compatible 4-tuple for older tests: expand with live
        // probes for the remaining fields so old call sites still verify the
        // full surface.
        checkAbiCompatible(version, ptrSize, rectfSize, rightOff, abiQueryUnguarded(3),
                abiQueryUnguarded(4), abiQueryUnguarded(5), abiQueryUnguarded(6),
                abiQueryUnguarded(7), abiQueryUnguarded(8), abiQueryUnguarded(9),
                abiQueryUnguarded(10), abiQueryUnguarded(11));
    }

    /**
     * Translate a native {@code JPDFIUM_ERR_*} result into the matching unchecked exception.
     *
     * @param rc native result code, {@link #OK} for success
     * @param ctx operation name included in the exception message
     */
    public static void check(int rc, String ctx) {
        if (rc == OK) return;
        throw switch (rc) {
            case ERR_PASSWORD          -> new PdfPasswordException("Password required/incorrect - " + ctx);
            case ERR_IO                -> new JPDFiumException("IO error - " + ctx);
            case ERR_INVALID           -> new PdfCorruptException("Invalid/corrupt PDF - " + ctx);
            case ERR_NOT_FOUND         -> new JPDFiumException("Resource not found - " + ctx);
            case ERR_REDACTED_SAVE     -> new RedactedSaveException(
                    "Incremental save refused after content redaction (use full save) - " + ctx);
            case ERR_UNCOMMITTED_MARKS -> new UncommittedMarksException(
                    "Save refused: document contains uncommitted REDACT annotations - " + ctx);
            case ERR_REDACT_INCOMPLETE -> new RedactIncompleteException(
                    "Redaction incomplete: the post-redaction audit found content it could not remove - " + ctx);
            case ERR_REDACT_UNVERIFIABLE -> new RedactUnverifiableException(
                    "Redaction could not run or could not be verified; no silent fallback was applied - " + ctx);
            case ERR_TOO_LARGE         -> new JPDFiumException(
                    "Output exceeded the in-memory byte budget; use a file-backed save path - " + ctx,
                    ERR_TOO_LARGE);
            case ERR_CONTENT_MUTATED   -> new JPDFiumException(
                    "Content was modified before the operation failed - " + ctx, ERR_CONTENT_MUTATED);
            case ERR_ALLOC             -> new JPDFiumException(
                    "Native output allocation failed - " + ctx, ERR_ALLOC);
            default                    -> new JPDFiumException("Native error " + rc + " - " + ctx);
        };
    }

    private static float pageWidth0(long page) {
        // Binding selected BEFORE invocation, never as a fallback. The earlier
        // shape wrapped the fast call in try/catch and re-invoked through
        // JpdfiumH when it threw, which meant an ordinary native error code
        // (check -> JPDFiumException, not an Error) silently ran the same
        // operation a second time and reported the second result. See
        // pageWidth0Fast for why that matters.
        MethodHandle fast = FastLinks.PAGE_WIDTH;
        if (fast != null) {
            return pageWidth0Fast(fast, page);
        }
        check(JpdfiumH.jpdfium_page_width(page, FLOAT_SCRATCH), "pageWidth");
        return FLOAT_SCRATCH.get(JAVA_FLOAT, 0);
    }

    /**
     * Direct-handle path for a geometry query. A failure here is the operation's
     * own outcome and must surface unchanged: {@link #check} throws
     * {@link JPDFiumException} for a non-OK return code, and that must not be
     * mistaken for "the fast binding is unusable, retry slowly". Only a JVM
     * fatal error is rethrown as-is; nothing falls back to a second invocation.
     */
    private static float pageWidth0Fast(MethodHandle fast, long page) {
        try {
            int rc = (int) fast.invokeExact(page, FLOAT_SCRATCH);
            check(rc, "pageWidth");
            return FLOAT_SCRATCH.get(JAVA_FLOAT, 0);
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            if (t instanceof JPDFiumException jpdfiumException) {
                throw jpdfiumException;
            }
            throw new JPDFiumException("pageWidth fast-path invocation failed", t);
        }
    }

    private static float pageHeight0(long page) {
        MethodHandle fast = FastLinks.PAGE_HEIGHT;
        if (fast != null) {
            try {
                int rc = (int) fast.invokeExact(page, FLOAT2_SCRATCH);
                check(rc, "pageHeight");
                return FLOAT2_SCRATCH.get(JAVA_FLOAT, 0);
            } catch (Throwable t) {
                NativeRuntime.rethrowFatal(t);
                if (t instanceof JPDFiumException jpdfiumException) {
                    throw jpdfiumException;
                }
                throw new JPDFiumException("pageHeight fast-path invocation failed", t);
            }
        }
        check(JpdfiumH.jpdfium_page_height(page, FLOAT2_SCRATCH), "pageHeight");
        return FLOAT2_SCRATCH.get(JAVA_FLOAT, 0);
    }

    private static MemorySegment pageRawHandle0(long page) {
        long raw = JpdfiumH.jpdfium_page_raw_handle(page);
        if (raw == 0) {
            throw new JPDFiumException("jpdfium_page_raw_handle returned null pointer for handle " + page);
        }
        return FfmHelper.ptrToSegment(raw);
    }

    public static long docOpen(String path) {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment cPath = a.allocateFrom(path);
            return PdfiumRuntime.executeLong(() -> {
                check(JpdfiumH.jpdfium_doc_open(cPath, LONG_SCRATCH), "docOpen: " + path);
                long handle = LONG_SCRATCH.get(JAVA_LONG, 0);
                PdfiumRuntime.documentOpened();
                return handle;
            });
        }
    }

    public static long docCreate() {
        return PdfiumRuntime.executeLong(() -> {
            check(JpdfiumH.jpdfium_doc_create(LONG_SCRATCH), "docCreate");
            long handle = LONG_SCRATCH.get(JAVA_LONG, 0);
            PdfiumRuntime.documentOpened();
            return handle;
        });
    }

    /**
     * Downcall for {@code jpdfium_doc_open_bytes}. The native side copies
     * the bytes synchronously into {@code DocCore}. Not critical, because
     * parsing is not a short call and must not pin the caller's array for
     * its duration.
     */
    private static final MethodHandle DOC_OPEN_BYTES = Symbols.downcallOptional(
            "jpdfium_doc_open_bytes",
            FunctionDescriptor.of(JAVA_INT, ADDRESS, JAVA_LONG, ADDRESS));

    public static long docOpenBytes(byte[] data) {
        // Snapshot into a confined arena: the native side reads the bytes
        // during the call, and a heap array can be mutated by other threads
        // meanwhile. Callers with stable storage use docOpenSegment.
        try (Arena a = Arena.ofConfined()) {
            return docOpenSegment(a.allocateFrom(JAVA_BYTE, data), data.length);
        }
    }

    /**
     * Open a document from a memory segment without an intermediate heap copy.
     *
     * <p>Ownership proof: {@code jpdfium_doc_open_bytes} in
     * {@code native/bridge/src/jpdfium_document.cpp} does
     * {@code malloc(len)} plus {@code memcpy} synchronously and transfers the
     * copy into {@code DocCore} (freed by its deleter in
     * {@code jpdfium_internal.h}). Upstream {@code FPDF_LoadMemDocument} keeps
     * only the bridge copy, so the caller segment must stay valid for the call
     * only. Peak Java heap cost is zero beyond the call.
     */
    public static long docOpenSegment(MemorySegment data, long len) {
        if (DOC_OPEN_BYTES == null) {
            throw new JPDFiumException("jpdfium_doc_open_bytes not in this native build");
        }
        return PdfiumRuntime.executeLong(() -> {
            int rc;
            try {
                rc = (int) DOC_OPEN_BYTES.invokeExact(data, len, LONG_SCRATCH);
            } catch (Throwable t) {
                NativeRuntime.rethrowFatal(t);
                if (t instanceof JPDFiumException jpdfiumException) {
                    throw jpdfiumException;
                }
                throw new JPDFiumException("docOpenBytes failed", t);
            }
            check(rc, "docOpenBytes");
            long handle = LONG_SCRATCH.get(JAVA_LONG, 0);
            PdfiumRuntime.documentOpened();
            return handle;
        });
    }

    public static long docOpenBytesProtected(byte[] data, String password) {
        if (JpdfiumH.jpdfium_doc_open_bytes_protected$address() == null) {
            return docOpenBytes(data);
        }
        try (Arena a = Arena.ofConfined()) {
            MemorySegment cData = a.allocateFrom(JAVA_BYTE, data);
            MemorySegment cPass = a.allocateFrom(password);
            return PdfiumRuntime.executeLong(() -> {
                check(JpdfiumH.jpdfium_doc_open_bytes_protected(cData, data.length, cPass, LONG_SCRATCH), "docOpenBytesProtected");
                long handle = LONG_SCRATCH.get(JAVA_LONG, 0);
                PdfiumRuntime.documentOpened();
                return handle;
            });
        }
    }

    public static long docOpenProtected(String path, String password) {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment cPath = a.allocateFrom(path);
            MemorySegment cPass = a.allocateFrom(password);
            return PdfiumRuntime.executeLong(() -> {
                check(JpdfiumH.jpdfium_doc_open_protected(cPath, cPass, LONG_SCRATCH), "docOpenProtected: " + path);
                long handle = LONG_SCRATCH.get(JAVA_LONG, 0);
                PdfiumRuntime.documentOpened();
                return handle;
            });
        }
    }

    public static int docPageCount(long doc) {
        // Leaf admission rather than executeInt: this runs in tight document
        // loops, and a captured lambda stays a 24-byte allocation per call
        // until C2 compiles this method, which breaks the zero-allocation
        // budget. Same admission semantics, no closure on the stack.
        PdfiumRuntime.enterLeaf();
        try {
            // Binding chosen before invocation; see pageWidth0 for why a fast
            // call must never be retried through the slow binding on failure.
            MethodHandle fast = FastLinks.DOC_PAGE_COUNT;
            if (fast != null) {
                try {
                    int rc = (int) fast.invokeExact(doc, INT_SCRATCH);
                    check(rc, "docPageCount");
                    return INT_SCRATCH.get(JAVA_INT, 0);
                } catch (Throwable t) {
                    NativeRuntime.rethrowFatal(t);
                    if (t instanceof JPDFiumException jpdfiumException) {
                        throw jpdfiumException;
                    }
                    throw new JPDFiumException("docPageCount fast-path invocation failed", t);
                }
            }
            check(JpdfiumH.jpdfium_doc_page_count(doc, INT_SCRATCH), "docPageCount");
            return INT_SCRATCH.get(JAVA_INT, 0);
        } finally {
            PdfiumRuntime.exitLeaf();
        }
    }

    public static void docSave(long doc, String path) {
        docSaveNative(doc, path, 0);
    }

    /**
     * Optional streaming file-save entry point
     * ({@code jpdfium_doc_save_to_file}): writes PDFium output straight to a
     * native {@code FILE*} via {@code FPDF_FILEWRITE} with an in-callback byte
     * budget, so large saves never materialize a document-sized native vector.
     * Admitted to the PDFium domain like every other document save.
     */
    private static final MethodHandle SAVE_TO_FILE_HANDLE = Symbols.downcallOptional(
            "jpdfium_doc_save_to_file",
            FunctionDescriptor.of(JAVA_INT, JAVA_LONG, ADDRESS, JAVA_LONG, ADDRESS));

    /** Bounded chunk used when spooling a staged save file to a channel. */
    static final int SAVE_TRANSFER_BYTES = 256 * 1024;

    /** Reusable heap copy chunk for the in-memory OutputStream save path. */
    private static final int STREAM_COPY_BYTES = 64 * 1024;

    /** Dedicated sentinel for a modified document that must keep the spool path. */
    private static final long MODIFIED_SOURCE = -2L;

    /** Default upper bound for zero-temp-file in-memory streaming saves. */
    public static final long DEFAULT_STREAM_IN_MEMORY_MAX_BYTES = 16L * 1024 * 1024;

    /** Unknown-size documents are only streamed in memory when they have few pages. */
    private static final int STREAM_IN_MEMORY_MAX_UNKNOWN_PAGES = 64;

    /**
     * Low-level guarded save to an exact filesystem path (no staging, no
     * move). Prefers the streaming native entry point when the loaded bridge
     * exports it; otherwise falls back to the buffered {@code jpdfium_doc_save}
     * plus a post-hoc size/cap check.
     */
    public static void docSaveNative(long doc, String absPath, long maxBytes) {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment cPath = a.allocateFrom(absPath);
            if (SAVE_TO_FILE_HANDLE != null) {
                MemorySegment outLen = a.allocate(JAVA_LONG);
                PdfiumRuntime.execute(() -> {
                    try {
                        check((int) SAVE_TO_FILE_HANDLE.invokeExact(doc, cPath, maxBytes, outLen),
                                "docSave: " + absPath);
                    } catch (RuntimeException re) {
                        throw re;
                    } catch (Throwable t) {
                        NativeRuntime.rethrowFatal(t);
                        throw new JPDFiumException("docSave failed", t);
                    }
                });
                return;
            }
            PdfiumRuntime.execute(() -> {
                check(JpdfiumH.jpdfium_doc_save(doc, cPath), "docSave: " + absPath);
            });
            if (maxBytes > 0) {
                try {
                    long size = Files.size(Path.of(absPath));
                    if (size > maxBytes) {
                        try {
                            Files.deleteIfExists(Path.of(absPath));
                        } catch (IOException ignored) {
                            // best-effort delete of the oversized output
                        }
                        throw new JPDFiumException("save output " + size
                                + " bytes exceeds limit " + maxBytes);
                    }
                } catch (IOException e) {
                    throw new JPDFiumException("docSave size check failed", e);
                }
            }
        }
    }

    /**
     * Transactional file save: stream to a sibling staging file under the
     * PDFium guard, then atomically publish. A failed save never replaces or
     * leaves a partial destination behind.
     */
    public static void docSaveToFile(long doc, Path destination, SaveOptions options) {
        SaveOptions opts = options == null ? SaveOptions.fast() : options;
        try (OutputTransaction tx = OutputTransaction.begin(destination, opts.durable())) {
            Lock saveLock = QpdfLib.acquireSaveReadLock();
            try {
                docSaveNative(doc, tx.staging().toAbsolutePath().toString(), opts.maxOutputBytes());
            } finally {
                QpdfLib.releaseSaveLock(saveLock);
            }
            tx.publish(opts);
        } catch (IOException e) {
            throw new JPDFiumException("docSaveToFile failed", e);
        }
    }

    public static void docSaveToFile(long doc, Path destination) {
        docSaveToFile(doc, destination, SaveOptions.fast());
    }

    /**
     * Save to an owned temporary file and hand the path to the caller (who
     * owns deletion). Backs {@code saveToTempFile()} and the channel-spool
     * path without ever exposing a staging file as a successful result.
     */
    public static Path docSaveToTempFile(long doc, SaveOptions options) {
        SaveOptions opts = options == null ? SaveOptions.fast() : options;
        Path tmp;
        try {
            try {
                tmp = Files.createTempFile("jpdfium-save-", ".pdf",
                        PosixFilePermissions.asFileAttribute(
                                PosixFilePermissions.fromString("rw-------")));
            } catch (UnsupportedOperationException e) {
                tmp = Files.createTempFile("jpdfium-save-", ".pdf");
            }
        } catch (IOException e) {
            throw new JPDFiumException("save temp creation failed", e);
        }
        try {
            Lock saveLock = QpdfLib.acquireSaveReadLock();
            try {
                docSaveNative(doc, tmp.toAbsolutePath().toString(), opts.maxOutputBytes());
            } finally {
                QpdfLib.releaseSaveLock(saveLock);
            }
            OutputTransaction.validateStaged(tmp, opts);
            return tmp;
        } catch (Throwable t) {
            OutputTransaction.deleteQuietly(tmp);
            if (t instanceof JPDFiumException jex) throw jex;
            if (t instanceof IOException ioe) throw new JPDFiumException("save failed", ioe);
            NativeRuntime.rethrowFatal(t);
            throw new JPDFiumException("save failed", t);
        }
    }

    public static byte[] docSaveBytes(long doc) {
        Lock saveLock = QpdfLib.acquireSaveReadLock();
        try {
            return docSaveBytesLocked(doc);
        } finally {
            QpdfLib.releaseSaveLock(saveLock);
        }
    }

    private static byte[] docSaveBytesLocked(long doc) {
        return PdfiumRuntime.execute(() -> {
            check(JpdfiumH.jpdfium_doc_save_bytes(doc, ADDR_SCRATCH, LONG_SCRATCH), "docSaveBytes");
            MemorySegment nativePtr = ADDR_SCRATCH.get(ADDRESS, 0);
            // Acquire the pointer in its own try-finally so the buffer is freed even when
            // checkNativeBuffer throws (e.g. jpdfium.maxSaveResultBytes exceeded).
            try {
                long byteLen = checkNativeBuffer(nativePtr, LONG_SCRATCH.get(JAVA_LONG, 0), "docSaveBytes", true);
                BridgeAlloc.alloc(BridgeAlloc.Tag.SAVE_OUTPUT, byteLen);
                try {
                    return byteLen == 0 ? new byte[0] : nativePtr.reinterpret(byteLen).toArray(JAVA_BYTE);
                } finally {
                    BridgeAlloc.freed(BridgeAlloc.Tag.SAVE_OUTPUT, byteLen);
                }
            } finally {
                JpdfiumH.jpdfium_free_buffer(nativePtr);
            }
        });
    }

    /**
     * Streams saved document bytes to a channel with bounded memory.
     *
     * <p>Unmodified documents whose known source size fits within
     * {@code jpdfium.save.streamInMemoryMaxBytes} (default 16 MiB;
     * {@code 0} disables) and without {@code verifyReopen} use the
     * zero-temp-file fast path: PDFium serializes through a bounded
     * {@code FPDF_FILEWRITE} callback that enforces the streaming threshold
     * and any explicit or global output cap during native serialization,
     * then releases the save lock and execution domain before copying the
     * bounded chunks to the channel in {@code 256 KiB} slices. An output
     * that outgrows the streaming threshold aborts the in-memory attempt and
     * falls back cleanly to the spool path; an explicit output cap throws
     * {@code ERR_TOO_LARGE} immediately.
     *
     * <p>Large documents, unknown-size documents with more than 64 pages,
     * modified documents, saves with {@code verifyReopen}, and saves when the
     * fast path is disabled via {@code jpdfium.save.streamInMemoryMaxBytes=0}
     * spool through an owned temp file (enforcing any output cap during
     * native serialization) and transfer {@code 256 KiB} chunks after
     * releasing the domain. Temp files and native buffers are released on
     * success and on every failure path; the caller's channel exception (if
     * any) is preserved.
     */
    public static void docSaveTo(long doc, WritableByteChannel channel) throws IOException {
        docSaveTo(doc, channel, SaveOptions.fast());
    }

    public static void docSaveTo(long doc, WritableByteChannel channel, SaveOptions options)
            throws IOException {
        docSaveTo(doc, channel, options, MODIFIED_SOURCE);
    }

    /**
     * Streams a saved document to a channel. Normal-sized unmodified documents
     * use the zero-temp-file in-memory path: PDFium serializes through a
     * bounded {@code FPDF_FILEWRITE} callback under the save lock and execution
     * domain (enforcing the streaming threshold and any output cap in
     * flight), both are released immediately, and only then are the bounded
     * chunks copied to the channel. Anything not eligible (large/unknown-size
     * documents without a small page count, modified documents,
     * {@code verifyReopen}, disabled fast path) keeps the bounded temp-file
     * spool; an in-memory attempt that outgrows the threshold falls back to
     * that spool cleanly.
     *
     * @param doc                  document handle
     * @param channel              target channel
     * @param options              output policy; null uses {@link SaveOptions#fast()}
     * @param estimatedSourceBytes known source size, negative when unknown,
     *                             or {@code -2} when the document was modified
     * @throws IOException if the channel fails or closes early
     */
    public static void docSaveTo(long doc, WritableByteChannel channel, SaveOptions options,
                                 long estimatedSourceBytes) throws IOException {
        if (channel == null) throw new IllegalArgumentException("channel must not be null");
        SaveOptions opts = options == null ? SaveOptions.fast() : options;
        if (canStreamSaveInMemory(doc, opts, estimatedSourceBytes)) {
            NativeSaveBuffer saved = saveToNativeBuffer(doc, opts);
            if (saved != null) {
                try {
                    writeSavedChunks(saved.chunks(), channel);
                } finally {
                    freeNativeSaveBuffer(saved);
                }
                return;
            }
        }
        spoolToChannel(doc, channel, opts);
    }

    private static void writeSavedChunks(List<MemorySegment> chunks, WritableByteChannel channel)
            throws IOException {
        int zeroSpins = 0;
        for (MemorySegment segment : chunks) {
            long length = segment.byteSize();
            long offset = 0;
            while (offset < length) {
                int chunk = (int) Math.min(SAVE_TRANSFER_BYTES, length - offset);
                ByteBuffer buf = segment.asSlice(offset, chunk).asByteBuffer();
                while (buf.hasRemaining()) {
                    int w = channel.write(buf);
                    if (w == 0) {
                        ++zeroSpins;
                        if (zeroSpins > 10_000) {
                            throw new IOException("channel is not making progress");
                        }
                    } else if (w > 0) {
                        zeroSpins = 0;
                    }
                }
                offset += chunk;
            }
        }
        if (!channel.isOpen()) {
            throw new IOException("channel closed during save");
        }
    }

    private static void spoolToChannel(long doc, WritableByteChannel channel, SaveOptions opts)
            throws IOException {
        Path tmp = docSaveToTempFile(doc, opts);
        try (FileChannel in = FileChannel.open(tmp, StandardOpenOption.READ)) {
            ByteBuffer buf = ByteBuffer.allocate(SAVE_TRANSFER_BYTES);
            int zeroSpins = 0;
            while (true) {
                buf.clear();
                int n = in.read(buf);
                if (n < 0) break;
                if (n == 0) continue;
                buf.flip();
                while (buf.hasRemaining()) {
                    int w = channel.write(buf);
                    if (w == 0) {
                        ++zeroSpins;
                        if (zeroSpins > 10_000) {
                            throw new IOException("channel is not making progress");
                        }
                    } else if (w > 0) {
                        zeroSpins = 0;
                    }
                }
            }
            if (!channel.isOpen()) {
                throw new IOException("channel closed during save");
            }
        } finally {
            OutputTransaction.deleteQuietly(tmp);
        }
    }

    /**
     * Streams a saved document to an {@link OutputStream}. See
     * {@link #docSaveTo(long, WritableByteChannel, SaveOptions, long)} for the
     * in-memory fast path; when ineligible or when the in-memory attempt
     * outgrows the streaming threshold, it delegates to the bounded
     * temp-file spool through a channel adapter.
     */
    public static void docSaveTo(long doc, OutputStream out, SaveOptions options,
                                 long estimatedSourceBytes) throws IOException {
        if (out == null) throw new IllegalArgumentException("out must not be null");
        SaveOptions opts = options == null ? SaveOptions.fast() : options;
        if (canStreamSaveInMemory(doc, opts, estimatedSourceBytes)) {
            NativeSaveBuffer saved = saveToNativeBuffer(doc, opts);
            if (saved != null) {
                try {
                    byte[] buf = new byte[STREAM_COPY_BYTES];
                    for (MemorySegment segment : saved.chunks()) {
                        long length = segment.byteSize();
                        long offset = 0;
                        while (offset < length) {
                            int chunk = (int) Math.min(buf.length, length - offset);
                            MemorySegment.copy(segment, JAVA_BYTE, offset, buf, 0, chunk);
                            out.write(buf, 0, chunk);
                            offset += chunk;
                        }
                    }
                } finally {
                    freeNativeSaveBuffer(saved);
                }
                return;
            }
        }
        spoolToChannel(doc, Channels.newChannel(out), opts);
    }

    /** In-memory save threshold ({@code jpdfium.save.streamInMemoryMaxBytes}, 0 disables). */
    public static long streamInMemoryMaxBytes() {
        long v = Long.getLong("jpdfium.save.streamInMemoryMaxBytes",
                DEFAULT_STREAM_IN_MEMORY_MAX_BYTES);
        if (v < 0) {
            throw new IllegalStateException(
                    "invalid jpdfium.save.streamInMemoryMaxBytes=" + v
                            + " (use 0 to disable in-memory streaming)");
        }
        return v;
    }

    private static boolean canStreamSaveInMemory(long doc, SaveOptions opts,
                                                 long estimatedSourceBytes) {
        if (UNSAFE_FOR_DIRECT_SAVE_DOCS.contains(doc)) return false;
        long limit = streamInMemoryMaxBytes();
        if (limit <= 0) return false;
        if (opts.verifyReopen()) return false;
        // Modified documents must always keep the spool path, even when their
        // page count is small enough for the unknown-size fallback below.
        if (estimatedSourceBytes == MODIFIED_SOURCE) return false;
        if (estimatedSourceBytes >= 0) {
            return estimatedSourceBytes <= limit;
        }
        // Unknown source size: allow only small page counts, otherwise spool safely.
        return docPageCount(doc) <= STREAM_IN_MEMORY_MAX_UNKNOWN_PAGES;
    }

    private record NativeSaveBuffer(List<MemorySegment> chunks, long length,
                                    Arena arena, MemorySegment nativePtr) {}

    /**
     * Saves the document into bounded native chunks under the save lock and
     * execution domain. Returns {@code null} when the output outgrew the
     * streaming threshold (or when a non-stub bridge lacks the direct upcall
     * path) so the caller can fall back to spooling.
     */
    @SuppressWarnings("MustBeClosedChecker") // arena ownership transfers to NativeSaveBuffer
    private static NativeSaveBuffer saveToNativeBuffer(long doc, SaveOptions opts) {
        Lock saveLock = QpdfLib.acquireSaveReadLock();
        try {
            return PdfiumRuntime.execute(() -> {
                if (DocBindings.FPDF_SaveAsCopy == null || !NativeRuntime.isFull()) {
                    return saveToNativeBufferLegacy(doc, opts);
                }
                MemorySegment rawDoc = docRawHandle(doc);
                long cap = opts.maxOutputBytes() > 0
                        ? opts.maxOutputBytes() : maxSaveResultBytes();
                long streamLimit = streamInMemoryMaxBytes();
                Arena arena = Arena.ofConfined();
                boolean handedOff = false;
                try {
                    BoundedFileWriteSink.Result result =
                            BoundedFileWriteSink.save(rawDoc, streamLimit, cap, arena);
                    if (result.failure() != null) {
                        NativeRuntime.rethrowFatal(result.failure());
                        throw new JPDFiumException("save failed", result.failure());
                    }
                    if (result.overflow() == BoundedFileWriteSink.Overflow.OUTPUT_CAP) {
                        throw new JPDFiumException(
                                "save output exceeds limit " + cap, ERR_TOO_LARGE);
                    }
                    if (result.overflow() == BoundedFileWriteSink.Overflow.STREAM_LIMIT) {
                        return null;
                    }
                    if (!result.ok()) {
                        throw new JPDFiumException("docSaveTo failed");
                    }
                    long total = result.length();
                    if (total <= 0) {
                        throw new JPDFiumException("save produced empty output");
                    }
                    BridgeAlloc.alloc(BridgeAlloc.Tag.SAVE_OUTPUT, total);
                    NativeSaveBuffer saved =
                            new NativeSaveBuffer(result.chunks(), total, arena, null);
                    handedOff = true;
                    return saved;
                } finally {
                    if (!handedOff) arena.close();
                }
            });
        } finally {
            QpdfLib.releaseSaveLock(saveLock);
        }
    }

    /** Pre-upcall fallback used by the stub bridge, which has no PDFium symbols. */
    private static NativeSaveBuffer saveToNativeBufferLegacy(long doc, SaveOptions opts) {
        check(JpdfiumH.jpdfium_doc_save_bytes(doc, ADDR_SCRATCH, LONG_SCRATCH), "docSaveTo");
        MemorySegment nativePtr = ADDR_SCRATCH.get(ADDRESS, 0);
        long byteLen = -1;
        boolean accounted = false;
        boolean handedOff = false;
        try {
            byteLen = checkNativeBuffer(nativePtr, LONG_SCRATCH.get(JAVA_LONG, 0),
                    "docSaveTo", false);
            if (byteLen <= 0) {
                throw new JPDFiumException("save produced empty output");
            }
            long cap = opts.maxOutputBytes();
            if (cap <= 0) cap = maxSaveResultBytes();
            if (cap > 0 && byteLen > cap) {
                throw new JPDFiumException("save output " + byteLen
                        + " bytes exceeds limit " + cap, ERR_TOO_LARGE);
            }
            BridgeAlloc.alloc(BridgeAlloc.Tag.SAVE_OUTPUT, byteLen);
            accounted = true;
            handedOff = true;
            MemorySegment segment = nativePtr.reinterpret(byteLen);
            return new NativeSaveBuffer(List.of(segment), byteLen, null, nativePtr);
        } finally {
            if (!handedOff) {
                if (accounted) {
                    BridgeAlloc.freed(BridgeAlloc.Tag.SAVE_OUTPUT, byteLen);
                }
                JpdfiumH.jpdfium_free_buffer(nativePtr);
            }
        }
    }

    private static void freeNativeSaveBuffer(NativeSaveBuffer saved) {
        try {
            if (saved.arena() != null) {
                saved.arena().close();
            }
            if (saved.nativePtr() != null) {
                JpdfiumH.jpdfium_free_buffer(saved.nativePtr());
            }
        } finally {
            BridgeAlloc.freed(BridgeAlloc.Tag.SAVE_OUTPUT, saved.length());
        }
    }

    /**
     * Ordered teardown, leaf first: callers close pages/progressive/text state
     * before the document, and documents before library shutdown. A second
     * close is a no-op at the wrapper layer; the native close itself runs in
     * the execution domain like every other PDFium call.
     *
     * @param doc handle previously returned by a {@code JpdfiumLib} open/create
     *     wrapper. Raw {@link JpdfiumH} handles bypass lifecycle accounting and
     *     must not be closed here: doing so would consume a live document's
     *     count (see {@link JpdfiumH}).
     */
    public static void docClose(long doc) {
        PdfiumRuntime.executeTeardown(() -> {
            try {
                // Binding selected before invocation. A cleanup handle that threw
                // and then fell back would risk closing the same native document
                // twice - exactly the corruption this wrapper exists to prevent.
                MethodHandle fast = FastLinks.DOC_CLOSE;
                if (fast != null) {
                    try {
                        fast.invokeExact(doc);
                    } catch (Throwable t) {
                        NativeRuntime.rethrowFatal(t);
                        if (t instanceof JPDFiumException jpdfiumException) {
                            throw jpdfiumException;
                        }
                        throw new JPDFiumException("docClose fast-path invocation failed", t);
                    }
                } else {
                    JpdfiumH.jpdfium_doc_close(doc);
                }
                PdfiumRuntime.documentClosed();
            } finally {
                UNSAFE_FOR_DIRECT_SAVE_DOCS.remove(doc);
                if (!PAGE_TO_DOC.isEmpty()) PAGE_TO_DOC.values().removeIf(d -> d == doc);
            }
        });
    }

    public static long pageOpen(long doc, int idx) {
        return PdfiumRuntime.executeLong(() -> {
            check(JpdfiumH.jpdfium_page_open(doc, idx, LONG_SCRATCH), "pageOpen: " + idx);
            long handle = LONG_SCRATCH.get(JAVA_LONG, 0);
            PAGE_TO_DOC.put(handle, doc);
            PdfiumRuntime.pageOpened();
            return handle;
        });
    }

    public static float pageWidth(long page) {
        return (float) PdfiumRuntime.executeDouble(() -> pageWidth0(page));
    }

    public static float pageHeight(long page) {
        return (float) PdfiumRuntime.executeDouble(() -> pageHeight0(page));
    }

    /** Width and height resolved under a single domain admission. */
    public record PageInfo(float width, float height) {}

    /**
     * Coarse page-geometry query: width plus height in one native validation
     * ({@code jpdfium_page_info}) instead of two leaf dispatches. Prefer this
     * (and its future siblings) over pairing {@link #pageWidth} with
     * {@link #pageHeight} on hot paths. Falls back to batched leaves on older
     * bridges that predate the coarse entry.
     */
    public static PageInfo pageInfo(long page) {
        return PdfiumRuntime.executeBatch(() -> {
            MethodHandle coarse = PageInfoHandle.HANDLE;
            if (coarse != null) {
                try {
                    int rc = (int) coarse.invokeExact(page, FLOAT_SCRATCH, FLOAT2_SCRATCH);
                    if (rc == OK) {
                        return new PageInfo(
                                FLOAT_SCRATCH.get(JAVA_FLOAT, 0), FLOAT2_SCRATCH.get(JAVA_FLOAT, 0));
                    }
                    // Native rejection (e.g. stale handle) is authoritative;
                    // do not fall back to leaves that would re-validate.
                    check(rc, "pageInfo");
                } catch (JPDFiumException e) {
                    throw e;
                } catch (Throwable t) {
                    NativeRuntime.rethrowFatal(t);
                    // Invocation failure (not a native error code): fall back
                    // to leaves so old bridges still work.
                }
            }
            return new PageInfo(pageWidth0(page), pageHeight0(page));
        });
    }

    /** Optional coarse geometry handle; null on bridges predating the entry. */
    private static final class PageInfoHandle {
        static final MethodHandle HANDLE = Symbols.downcallOptional("jpdfium_page_info",
                FunctionDescriptor.of(JAVA_INT, JAVA_LONG, ADDRESS, ADDRESS));
    }

    public static void pageClose(long page) {
        PdfiumRuntime.executeTeardown(() -> {
            try {
                // See docClose: no retry-on-throw, to avoid a double close.
                MethodHandle fast = FastLinks.PAGE_CLOSE;
                if (fast != null) {
                    try {
                        fast.invokeExact(page);
                    } catch (Throwable t) {
                        NativeRuntime.rethrowFatal(t);
                        if (t instanceof JPDFiumException jpdfiumException) {
                            throw jpdfiumException;
                        }
                        throw new JPDFiumException("pageClose fast-path invocation failed", t);
                    }
                } else {
                    JpdfiumH.jpdfium_page_close(page);
                }
                PdfiumRuntime.pageClosed();
            } finally {
                PAGE_TO_DOC.remove(page);
            }
        });
    }

    /**
     * Validates the caller-owned render buffer contract (address, storage, scope,
     * dimensions, overflow-safe math, pixel budget, padded-row capacity).
     * Public so {@code PdfPage} shares this single enforcement point.
     */
    public static void checkRenderIntoArgs(MemorySegment targetBitmap, int width, int height) {
        if (targetBitmap == null) {
            throw new IllegalArgumentException("targetBitmap must not be null");
        }
        if (width <= 0 || height <= 0) {
            throw new IllegalArgumentException("width and height must be > 0");
        }
        if (!targetBitmap.isNative()) {
            throw new IllegalArgumentException("targetBitmap must be a native MemorySegment");
        }
        if (targetBitmap.isReadOnly()) {
            throw new IllegalArgumentException("targetBitmap must be writable");
        }
        if (targetBitmap.address() == 0) {
            throw new IllegalArgumentException("targetBitmap must have a nonzero native address");
        }
        if (!targetBitmap.scope().isAlive()
                || !targetBitmap.isAccessibleBy(Thread.currentThread())) {
            throw new IllegalStateException("targetBitmap scope is not alive/accessible on this thread");
        }
        int stride = checkedRgbaStride(width);
        long requiredSize = (long) stride * height;
        long maxPixels = maxRenderPixels();
        if (maxPixels > 0 && (long) width * height > maxPixels) {
            throw new JPDFiumException(String.format(
                    "refusing to render %dx%d pixels - exceeds jpdfium.maxRenderPixels=%d. "
                            + "Reduce the dimensions or raise -Djpdfium.maxRenderPixels (0 disables the bound)",
                    width, height, maxPixels));
        }
        if (targetBitmap.byteSize() < requiredSize) {
            throw new IllegalArgumentException(
                    "targetBitmap too small: need " + requiredSize + " bytes");
        }
    }

    /**
     * Returns the render-pixel budget ({@code jpdfium.maxRenderPixels},
     * default 0 = unlimited). Set to a finite value for untrusted documents;
     * negative is invalid and rejected. Read per call so tests
     * can adjust it at runtime; each operation captures the value once at
     * entry and uses that snapshot throughout.
     */
    public static long maxRenderPixels() {
        long v = Long.getLong("jpdfium.maxRenderPixels", DEFAULT_MAX_RENDER_PIXELS);
        if (v < 0) {
            throw new IllegalStateException(
                    "invalid jpdfium.maxRenderPixels=" + v + " (use 0 for unlimited)");
        }
        return v;
    }

    /**
     * Post-generation save-result acceptance limit ({@code jpdfium.maxSaveResultBytes},
     * 0 = disabled). It bounds the Java copy, channel write, and reinterpretation,
     * not the transient native snapshot, which already exists when checked.
     * A negative value is a configuration bug (most often an underflowed
     * subtraction) and would otherwise silently disable the cap.
     */
    public static long maxSaveResultBytes() {
        long v = Long.getLong("jpdfium.maxSaveResultBytes", 0);
        if (v < 0) {
            throw new IllegalStateException(
                    "invalid jpdfium.maxSaveResultBytes=" + v + " (use 0 for unlimited)");
        }
        return v;
    }

    /** Overflow-safe RGBA stride with an actionable overflow error. */
    static int checkedRgbaStride(int width) {
        try {
            return Math.multiplyExact(width, 4);
        } catch (ArithmeticException ex) {
            throw new IllegalArgumentException(
                    "width is too large for a 4-byte RGBA stride: " + width, ex);
        }
    }

    /**
     * Validates a native pointer/length output pair before reinterpretation.
     * Zero length permits a null pointer; positive lengths require a nonzero
     * native address, so a native error path returning success with an invalid
     * pair fails here instead of inside {@code reinterpret}.
     */
    static long checkNativeBuffer(MemorySegment ptr, long len, String ctx, boolean applySaveCap) {
        if (len < 0) {
            throw new JPDFiumException("native returned negative byte count for " + ctx + ": " + len);
        }
        if (len > 0 && (ptr == null || ptr.address() == 0)) {
            throw new JPDFiumException("native returned no buffer for " + ctx + " (" + len + " bytes)");
        }
        if (applySaveCap) {
            long cap = maxSaveResultBytes();
            if (cap > 0 && len > cap) {
                throw new JPDFiumException("native " + ctx + " output " + len
                        + " bytes exceeds jpdfium.maxSaveResultBytes=" + cap);
            }
        }
        return len;
    }

    /** Refuse renders whose pixel dimensions exceed the configured bound. */
    private static void checkRenderBounds(long page, int dpi) {
        long maxPixels = maxRenderPixels();
        if (maxPixels <= 0) return;
        RenderBounds.check(pageWidth0(page), pageHeight0(page), dpi, maxPixels);
    }

    /**
     * Whether this native build exports the Rust SVG rasterizer. The stub
     * bridge used by the availability probe does not, so callers that require
     * resvg should skip rather than fail there.
     */
    public static boolean isSvgRasterizerAvailable() {
        if (RustBindings.jpdfium_has_rust == null) {
            return false;
        }
        try {
            return (int) RustBindings.jpdfium_has_rust.invokeExact() == 1;
        } catch (Throwable t) {
            return false;
        }
    }

    /**
     * A native straight-RGBA SVG raster. The buffer lives in native memory
     * until {@link #close()}; consumers that can take a {@link MemorySegment}
     * (libvips) avoid the Java-heap copy entirely.
     */
    public static final class SvgRaster implements AutoCloseable {
        private final MemorySegment pixels;
        private final int width;
        private final int height;
        private final AtomicBoolean closed =
                new AtomicBoolean(false);

        private SvgRaster(MemorySegment pixels, int width, int height) {
            this.pixels = pixels;
            this.width = width;
            this.height = height;
        }

        public MemorySegment pixels() {
            return pixels;
        }

        public int width() {
            return width;
        }

        public int height() {
            return height;
        }

        @Override
        public void close() {
            if (closed.compareAndSet(false, true)) {
                JpdfiumH.jpdfium_rust_free(pixels);
            }
        }
    }

    /**
     * Rasterize an SVG document to straight RGBA with the Rust resvg renderer,
     * keeping the pixels in native memory.
     *
     * @param svg    SVG bytes
     * @param width  target box width in pixels, or 0 for the natural size
     * @param height target box height in pixels, or 0 for the natural size
     */
    public static SvgRaster svgToNative(byte[] svg, int width, int height) {
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment cSvg = arena.allocateFrom(JAVA_BYTE, svg);
            MemorySegment ptrSeg = arena.allocate(ADDRESS);
            MemorySegment lenSeg = arena.allocate(JAVA_LONG);
            MemorySegment wSeg = arena.allocate(JAVA_INT);
            MemorySegment hSeg = arena.allocate(JAVA_INT);
            check(JpdfiumH.jpdfium_rust_svg_to_rgba(cSvg, svg.length, width, height,
                    ptrSeg, lenSeg, wSeg, hSeg), "svgToNative");
            MemorySegment ptr = ptrSeg.get(ADDRESS, 0);
            long len = checkNativeBuffer(ptr, lenSeg.get(JAVA_LONG, 0), "svgToNative", false);
            int w = wSeg.get(JAVA_INT, 0);
            int h = hSeg.get(JAVA_INT, 0);
            if (ptr == null) {
                throw new JPDFiumException("svgToNative returned no buffer");
            }
            return new SvgRaster(ptr.reinterpret(len), w, h);
        }
    }

    /**
     * Rasterize an SVG document to straight RGBA with the Rust resvg renderer.
     * This copies the pixels onto the Java heap; the vips path uses
     * {@link #svgToNative} to stay zero-copy.
     *
     * @param svg    SVG bytes
     * @param width  target box width in pixels, or 0 for the natural size
     * @param height target box height in pixels, or 0 for the natural size
     */
    public static RenderResult svgToRgba(byte[] svg, int width, int height) {
        try (SvgRaster raster = svgToNative(svg, width, height)) {
            return new RenderResult(
                    raster.width(), raster.height(), raster.pixels().toArray(JAVA_BYTE));
        }
    }

    /**
     * Fast path that returns a heap {@link RenderResult}. Avoids the
     * {@link RenderedPageView} wrapper (object + {@link AtomicBoolean}
     * + cleanup lambda) so the common {@code page.renderAt()} call stays allocation-lean;
     * this is the path the JMH FFM benchmarks gate on. Zero-copy consumers that need the
     * native pixel buffer (e.g. the Vips encoder) should call {@link #renderPageView}.
     */
    public static RenderResult renderPage(long page, int dpi) {
        return renderPage(page, dpi, false, 0);
    }

    public static RenderResult renderPage(long page, int dpi, boolean transparent) {
        return renderPage(page, dpi, transparent, 0);
    }

    public static RenderResult renderPage(long page, int dpi, boolean transparent, int flags) {
        if (dpi <= 0) throw new IllegalArgumentException("dpi must be > 0");
        return PdfiumRuntime.execute(() -> {
            checkRenderBounds(page, dpi);
            int nativeDpi = transparent ? -dpi : dpi;
            check(JpdfiumH.jpdfium_render_page_flags(page, nativeDpi, flags, ADDR_SCRATCH, INT_SCRATCH, INT2_SCRATCH), "renderPage");
            int w = INT_SCRATCH.get(JAVA_INT, 0);
            int h = INT2_SCRATCH.get(JAVA_INT, 0);
            MemorySegment nativePtr = ADDR_SCRATCH.get(ADDRESS, 0);
            long byteLen = (long) w * h * 4;
            BridgeAlloc.alloc(BridgeAlloc.Tag.RENDER_OUTPUT, byteLen);
            try {
                byte[] rgba = nativePtr.reinterpret(byteLen).toArray(JAVA_BYTE);
                return new RenderResult(w, h, rgba);
            } finally {
                JpdfiumH.jpdfium_free_buffer(nativePtr);
                BridgeAlloc.freed(BridgeAlloc.Tag.RENDER_OUTPUT, byteLen);
            }
        });
    }

    public static RenderedPageView renderPageView(long page, int dpi) {
        return renderPageView(page, dpi, false, 0);
    }

    public static RenderedPageView renderPageView(long page, int dpi, boolean transparent) {
        return renderPageView(page, dpi, transparent, 0);
    }

    public static RenderedPageView renderPageView(long page, int dpi, boolean transparent, int flags) {
        if (dpi <= 0) throw new IllegalArgumentException("dpi must be > 0");
        return PdfiumRuntime.execute(() -> {
            checkRenderBounds(page, dpi);
            int nativeDpi = transparent ? -dpi : dpi;
            check(JpdfiumH.jpdfium_render_page_flags(page, nativeDpi, flags, ADDR_SCRATCH, INT_SCRATCH, INT2_SCRATCH), "renderPage");
            int w = INT_SCRATCH.get(JAVA_INT, 0);
            int h = INT2_SCRATCH.get(JAVA_INT, 0);
            MemorySegment nativePtr = ADDR_SCRATCH.get(ADDRESS, 0);
            long byteLen = (long) w * h * 4;
            MemorySegment pixels = nativePtr.reinterpret(byteLen);
            BridgeAlloc.alloc(BridgeAlloc.Tag.RENDER_OUTPUT, byteLen);
            return new RenderedPageView(w, h, w * 4, 4, PixelFormat.RGBA_STRAIGHT,
                    pixels, () -> {
                        JpdfiumH.jpdfium_free_buffer(nativePtr);
                        BridgeAlloc.freed(BridgeAlloc.Tag.RENDER_OUTPUT, byteLen);
                    });
        });
    }

    private record RenderGeometry(int width, int height, int effective) {}

    /**
     * Render a page straight into a new {@link BufferedImage}'s raster, skipping the RGBA
     * {@code byte[]} pack loop of {@link #renderPage}. Real native only; the stub falls back.
     */
    public static BufferedImage renderPageImage(long page, int dpi, boolean transparent, int flags) {
        if (dpi <= 0) throw new IllegalArgumentException("dpi must be > 0");
        if (RENDER_PAGE_INTO == null) {
            // Stub or older native without the direct render entry point.
            return renderPage(page, dpi, transparent, flags).toBufferedImage(transparent);
        }
        PdfiumRuntime.Admitted<RenderGeometry> admitted = PdfiumRuntime.admitAndExecute(() -> {
            checkRenderBounds(page, dpi);
            // Same truncation and one-pixel floor as jpdfium_render_page_flags. Compute in long
            // first: without a pixel cap a huge page at high dpi would overflow int unchecked.
            long lw = Math.max(1L, (long) Math.floor(pageWidth0(page) * (double) dpi / 72.0));
            long lh = Math.max(1L, (long) Math.floor(pageHeight0(page) * (double) dpi / 72.0));
            if (lw > Integer.MAX_VALUE / 4 || lh > Integer.MAX_VALUE / 4
                    || lw > (Integer.MAX_VALUE - 8) / lh) {
                throw new JPDFiumException("render too large: " + lw + "x" + lh);
            }
            int effective = flags != 0
                    ? flags
                    : (transparent ? RenderBindings.FPDF_ANNOT
                                   : RenderBindings.FPDF_ANNOT | RenderBindings.FPDF_LCD_TEXT);
            // Straight BGRA (no byte swap) maps directly onto the int raster.
            effective &= ~RenderBindings.FPDF_REVERSE_BYTE_ORDER;
            return new RenderGeometry((int) lw, (int) lh, effective);
        });
        RenderGeometry geometry = admitted.value();
        int w = geometry.width();
        int h = geometry.height();
        int effective = geometry.effective();
        long byteLen = (long) w * h * 4;
        // Image allocation, native buffer allocation/fill, and the native->heap copy stay
        // outside the PDFium domain; per-call confined arenas avoid retaining off-heap buffers.
        int type = transparent ? BufferedImage.TYPE_INT_ARGB : BufferedImage.TYPE_INT_RGB;
        BufferedImage image = new BufferedImage(w, h, type);
        int[] raster = ((DataBufferInt) image.getRaster().getDataBuffer()).getData();
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment nativeTarget = arena.allocate(byteLen);
            if (!transparent) {
                // Match jpdfium_render_page_flags, which fills the bitmap opaque white
                // before drawing; fresh confined allocations are already zeroed for transparent.
                nativeTarget.fill((byte) 0xFF);
            }
            // Renders into native memory, so a plain downcall; the pixel copy back into the
            // raster skips renderPage's intermediate RGBA byte[] and per-pixel pack loop.
            // Geometry was already admitted under RUNNING, so allow completion if quiesce()
            // ran while the detached BufferedImage/native buffer were allocated.
            PdfiumRuntime.executeContinuation(admitted.admission(), () -> {
                long curW = Math.max(1L, (long) Math.floor(pageWidth0(page) * (double) dpi / 72.0));
                long curH = Math.max(1L, (long) Math.floor(pageHeight0(page) * (double) dpi / 72.0));
                if (curW != w || curH != h) {
                    throw new JPDFiumException(
                            "page geometry changed during render setup: " + w + "x" + h + " -> " + curW + "x" + curH);
                }
                MemorySegment rawPage = pageRawHandle0(page);
                doRenderIntoNative(rawPage, nativeTarget, w, h, effective);
            });
            MemorySegment.copy(nativeTarget, 0, MemorySegment.ofArray(raster), 0, byteLen);
        }
        return image;
    }

    public static int renderPageProgressiveStart(MemorySegment rawPage, MemorySegment targetBitmap,
                                                int width, int height, int stride, int flags,
                                                MemorySegment cancelFlag) {
        checkRenderIntoArgs(targetBitmap, width, height);
        return PdfiumRuntime.executeInt(() -> {
            int status = JpdfiumH.jpdfium_render_page_progressive_start(rawPage, targetBitmap,
                    targetBitmap.byteSize(), width, height, stride, flags, cancelFlag);
            // Registration joins the native create inside this one domain
            // operation; every exit path out of the session owner releases it.
            PdfiumRuntime.sessionStarted();
            return status;
        });
    }

    /** Release one registry session lease (idempotent pairing with start). */
    public static void releaseProgressiveSession() {
        PdfiumRuntime.sessionEnded();
    }

    public static int renderPageProgressiveContinue(MemorySegment rawPage, MemorySegment cancelFlag) {
        return PdfiumRuntime.executeInt(() ->
                JpdfiumH.jpdfium_render_page_progressive_continue(rawPage, cancelFlag));
    }

    public static void renderPageProgressiveClose(MemorySegment rawPage) {
        PdfiumRuntime.executeTeardown(() -> {
            JpdfiumH.jpdfium_render_page_progressive_close(rawPage);
        });
    }

    /**
     * Render the page directly into a caller-supplied native memory buffer.
     * Zero Java heap allocations in steady state.
     *
     * @param page           native page handle
     * @param targetBitmap   pre-allocated MemorySegment (at least width * height * 4 bytes)
     * @param width          render width in pixels
     * @param height         render height in pixels
     * @param flags          render flags (e.g. RenderBindings.FPDF_REVERSE_BYTE_ORDER | RenderBindings.FPDF_ANNOT)
     */
    public static void renderPageInto(long page, MemorySegment targetBitmap, int width, int height, int flags) {
        checkRenderIntoArgs(targetBitmap, width, height);
        PdfiumRuntime.execute(() -> {
            if (PageEditBindings.FPDFBitmap_CreateEx == null || RenderBindings.FPDF_RenderPageBitmap == null) {
                if (NativeRuntime.isStub()) {
                    return;
                }
                throw new JPDFiumException("Direct render bindings not available");
            }
            MemorySegment rawPage = pageRawHandle0(page);
            doRenderLocked(rawPage, targetBitmap, width, height, flags);
        });
    }

    /**
     * Segment-taking render path: reuses the caller's cached raw-page view instead of
     * wrapping the handle per call ({@code MemorySegment.ofAddress} allocates a heap
     * object, which only escape analysis could remove). Certified zero-alloc callers
     * must use this overload with a cached segment.
     */
    public static void renderPageIntoSegment(MemorySegment rawPage, MemorySegment targetBitmap,
                                      int width, int height, int flags) {
        // Leaf admission: four captured arguments made this a per-call
        // allocation on the certified zero-allocation render path.
        PdfiumRuntime.enterLeaf();
        try {
            if (PageEditBindings.FPDFBitmap_CreateEx == null || RenderBindings.FPDF_RenderPageBitmap == null) {
                if (NativeRuntime.isStub()) {
                    return;
                }
                throw new JPDFiumException("Direct render bindings not available");
            }
            doRenderLocked(rawPage, targetBitmap, width, height, flags);
        } finally {
            PdfiumRuntime.exitLeaf();
        }
    }

    private static final boolean HAS_RENDER_PAGE_INTO = initHasRenderPageInto();

    /**
     * Handle for {@code jpdfium_render_page_into}: a plain downcall into native memory, left
     * unguarded because the caller already holds the {@code PdfiumRuntime} domain.
     */
    private static final MethodHandle RENDER_PAGE_INTO =
            Symbols.downcallOptionalUnguarded("jpdfium_render_page_into",
                    FunctionDescriptor.of(JAVA_INT, ADDRESS, ADDRESS, JAVA_LONG,
                            JAVA_INT, JAVA_INT, JAVA_INT, JAVA_INT));

    private static boolean initHasRenderPageInto() {
        try {
            return Symbols.find("jpdfium_render_page_into").isPresent();
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static void doRenderIntoNative(MemorySegment rawPage, MemorySegment nativeTarget,
                                           int width, int height, int flags) {
        try {
            check((int) RENDER_PAGE_INTO.invokeExact(rawPage, nativeTarget,
                    nativeTarget.byteSize(), width, height, width * 4, flags), "renderPageImage");
        } catch (RuntimeException re) {
            throw re;
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            throw new JPDFiumException("renderPageImage failed", t);
        }
    }

    private static void doRenderLocked(MemorySegment rawPage, MemorySegment targetBitmap,
                                       int width, int height, int flags) {
        // Centralized in the bridge: renderer-aware bitmap format, matrix
        // rendering + unpremultiply under Skia, straight pixels for AGG.
        if (HAS_RENDER_PAGE_INTO) {
            try {
                check(JpdfiumH.jpdfium_render_page_into(rawPage, targetBitmap, targetBitmap.byteSize(),
                        width, height, width * 4, flags), "renderPageInto");
                return;
            } catch (RuntimeException re) {
                throw re;
            } catch (Throwable t) {
                throw new JPDFiumException("renderPageInto failed", t);
            }
        }
        try {
            MemorySegment bitmap = (MemorySegment) PageEditBindings.FPDFBitmap_CreateEx.invokeExact(
                    width, height, 4, targetBitmap, width * 4);
            try {
                RenderBindings.FPDF_RenderPageBitmap.invokeExact(
                        bitmap, rawPage, 0, 0, width, height, 0, flags);
            } finally {
                PageEditBindings.FPDFBitmap_Destroy.invokeExact(bitmap);
            }
        } catch (RuntimeException re) {
            throw re;
        } catch (Throwable t) {
            throw new JPDFiumException("renderPageInto failed", t);
        }
    }

    /** JSON report of the last sanitize stage ("" when none has run). */
    public static String docSanitizeReport(long doc) {
        return PdfiumRuntime.execute(() -> {
            check(JpdfiumH.jpdfium_doc_sanitize_report(doc, ADDR_SCRATCH), "docSanitizeReport");
            MemorySegment strPtr = ADDR_SCRATCH.get(ADDRESS, 0);
            try {
                return FfmHelper.readNativeString(strPtr, StandardCharsets.UTF_8);
            } finally {
                JpdfiumH.jpdfium_free_string(strPtr);
            }
        });
    }

    /** Enable or disable the QPDF sanitize pass when saving a redacted document. */
    public static void docSetSanitizeOnSave(long doc, boolean enable) {
        markDocUnsafeForDirectSave(doc);
        PdfiumRuntime.execute(() -> {
            check(JpdfiumH.jpdfium_doc_set_sanitize_on_save(doc, enable ? 1 : 0), "docSetSanitizeOnSave");
        });
    }

    private static final MethodHandle TEXT_GET_CHARS_PACKED_HANDLE = Symbols.downcallOptional(
            "jpdfium_text_get_chars_packed",
            FunctionDescriptor.of(JAVA_INT, JAVA_LONG, ADDRESS, ADDRESS));

    /**
     * Characters of a page in the packed layout documented on
     * {@code jpdfium_text_get_chars_packed}, or null when the loaded bridge predates it.
     */
    public static byte[] textGetCharsPacked(long page) {
        if (TEXT_GET_CHARS_PACKED_HANDLE == null) return null;
        return PdfiumRuntime.execute(() -> {
            try (Arena a = Arena.ofConfined()) {
                MemorySegment dataOut = a.allocate(ADDRESS);
                MemorySegment lenOut = a.allocate(JAVA_LONG);
                check((int) TEXT_GET_CHARS_PACKED_HANDLE.invokeExact(page, dataOut, lenOut),
                        "textGetCharsPacked");
                MemorySegment data = dataOut.get(ADDRESS, 0);
                long len = lenOut.get(JAVA_LONG, 0);
                try {
                    return data.reinterpret(len).toArray(JAVA_BYTE);
                } finally {
                    JpdfiumH.jpdfium_free_buffer(data);
                }
            } catch (RuntimeException re) {
                throw re;
            } catch (Throwable t) {
                NativeRuntime.rethrowFatal(t);
                throw new JPDFiumException("textGetCharsPacked failed", t);
            }
        });
    }

    public static String textGetChars(long page) {
        return PdfiumRuntime.execute(() -> {
            check(JpdfiumH.jpdfium_text_get_chars(page, ADDR_SCRATCH), "textGetChars");
            MemorySegment strPtr = ADDR_SCRATCH.get(ADDRESS, 0);
            try {
                return FfmHelper.readNativeString(strPtr, StandardCharsets.UTF_8);
            } finally {
                JpdfiumH.jpdfium_free_string(strPtr);
            }
        });
    }

    public static String textFind(long page, String query) {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment cQuery = a.allocateFrom(query);
            return PdfiumRuntime.execute(() -> {
                check(JpdfiumH.jpdfium_text_find(page, cQuery, ADDR_SCRATCH), "textFind");
                MemorySegment strPtr = ADDR_SCRATCH.get(ADDRESS, 0);
                try {
                    return FfmHelper.readNativeString(strPtr, StandardCharsets.UTF_8);
                } finally {
                    JpdfiumH.jpdfium_free_string(strPtr);
                }
            });
        }
    }

    public static void redactRegion(long page, float x, float y, float w, float h, int argb, boolean removeContent) {
        PdfiumRuntime.execute(() -> {
            markPageDocUnsafeForDirectSave(page);
            check(JpdfiumH.jpdfium_redact_region(page, x, y, w, h, argb, removeContent ? 1 : 0), "redactRegion");
        });
    }

    /**
     * Hard crop: physically remove content wholly outside the crop rectangle.
     * Words touching the crop edge keep their outside glyphs, and margin-kept
     * content remains in the file; both are clipped only by the page boxes.
     * Straddling words and objects are kept whole, straddling images are
     * pixel-erased outside (soft masks kept when the image can be rendered,
     * nested images promoted), fully outside objects are removed. A
     * straddling image that cannot be erased safely or promoted without
     * reordering form content is kept whole and clipped by the page boxes.
     * A post-pass audit returns {@code JPDFIUM_ERR_REDACT_INCOMPLETE} or
     * {@code JPDFIUM_ERR_REDACT_UNVERIFIABLE} when content survives or the
     * audit cannot run.
     *
     * @param page bridge page handle
     * @param x    crop rect left (PDF points)
     * @param y    crop rect bottom (PDF points)
     * @param w    crop rect width
     * @param h    crop rect height
     */
    public static void cropRemoveContent(long page, float x, float y, float w, float h) {
        cropRemoveContent(page, x, y, w, h, 0.0f);
    }

    /**
     * Hard crop with a content-removal margin. A zero margin is AUTO: only
     * content wholly outside the crop is removed; anything touching the crop
     * survives. A positive margin keeps content within that many PDF points of
     * the crop edge, so content is removed only once it is wholly outside the
     * expanded rectangle. The page boxes are still set to the unexpanded crop,
     * so margin-kept content remains clipped from view.
     *
     * @param page   bridge page handle
     * @param x      crop rect left (PDF points)
     * @param y      crop rect bottom (PDF points)
     * @param w      crop rect width
     * @param h      crop rect height
     * @param margin content-removal margin in PDF points; {@code 0} is AUTO
     */
    public static void cropRemoveContent(long page, float x, float y, float w, float h,
                                         float margin) {
        // Leaf admission: five captured arguments made this one of the hottest
        // allocating call sites (see docPageCount).
        markPageDocUnsafeForDirectSave(page);
        PdfiumRuntime.enterLeaf();
        try {
            check(JpdfiumH.jpdfium_crop_remove_content_ex(page, x, y, w, h, margin),
                    "cropRemoveContent");
        } finally {
            PdfiumRuntime.exitLeaf();
        }
    }

    private static final MethodHandle jpdfium_page_mark_redacted =
            Symbols.downcallOptional("jpdfium_page_mark_redacted",
                    FunctionDescriptor.of(JAVA_INT, JAVA_LONG));

    public static void pageMarkRedacted(long page) {
        if (jpdfium_page_mark_redacted == null) {
            throw new UnsupportedOperationException(
                    "jpdfium_page_mark_redacted is not supported by this native build");
        }
        markPageDocUnsafeForDirectSave(page);
        try {
            int rc = (int) jpdfium_page_mark_redacted.invokeExact(page);
            check(rc, "pageMarkRedacted");
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            throw new JPDFiumException("jpdfium_page_mark_redacted failed", t);
        }
    }

    private static final MethodHandle jpdfium_page_mark_redaction_incomplete =
            Symbols.downcallOptional("jpdfium_page_mark_redaction_incomplete",
                    FunctionDescriptor.of(JAVA_INT, JAVA_LONG));

    public static void pageMarkRedactionIncomplete(long page) {
        if (jpdfium_page_mark_redaction_incomplete == null) {
            throw new UnsupportedOperationException(
                    "jpdfium_page_mark_redaction_incomplete is not supported by this native build");
        }
        markPageDocUnsafeForDirectSave(page);
        try {
            int rc = (int) jpdfium_page_mark_redaction_incomplete.invokeExact(page);
            check(rc, "pageMarkRedactionIncomplete");
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            throw new JPDFiumException("jpdfium_page_mark_redaction_incomplete failed", t);
        }
    }

    private static final MethodHandle jpdfium_page_clear_strict_crop_incomplete =
            Symbols.downcallOptional("jpdfium_page_clear_strict_crop_incomplete",
                    FunctionDescriptor.of(JAVA_INT, JAVA_LONG));

    /**
     * Whether this build can both arm and clear the strict-crop incomplete
     * marker. Both symbols are required: a bridge that only exports the mark
     * would leave the page unsavable after a later successful audit.
     */
    public static boolean isStrictCropIncompleteSupported() {
        return jpdfium_page_mark_redaction_incomplete != null
                && jpdfium_page_clear_strict_crop_incomplete != null;
    }

    public static void pageClearRedactionIncomplete(long page) {
        // Clearing is only meaningful after this branch's marking API armed the
        // strict-crop state; older builds have nothing to clear.
        if (jpdfium_page_clear_strict_crop_incomplete == null) return;
        try {
            int rc = (int) jpdfium_page_clear_strict_crop_incomplete.invokeExact(page);
            check(rc, "pageClearRedactionIncomplete");
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            throw new JPDFiumException("jpdfium_page_clear_strict_crop_incomplete failed", t);
        }
    }

    public static void redactPattern(long page, String pattern, int argb, boolean removeContent) {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment cPattern = a.allocateFrom(pattern);
            PdfiumRuntime.execute(() -> {
                markPageDocUnsafeForDirectSave(page);
                check(JpdfiumH.jpdfium_redact_pattern(page, cPattern, argb, removeContent ? 1 : 0), "redactPattern");
            });
        }
    }

    public static void redactWords(long page, String[] words, int argb, float padding,
                                    boolean wholeWord, boolean useRegex, boolean removeContent) {
        if (words == null || words.length == 0) return;
        try (Arena a = Arena.ofConfined()) {
            MemorySegment ptrs = a.allocate(ADDRESS, words.length);
            for (int i = 0; i < words.length; i++) {
                MemorySegment s = a.allocateFrom(words[i]);
                ptrs.setAtIndex(ADDRESS, i, s);
            }
            PdfiumRuntime.execute(() -> {
                markPageDocUnsafeForDirectSave(page);
                check(JpdfiumH.jpdfium_redact_words(page, ptrs, words.length, argb, padding,
                        wholeWord ? 1 : 0, useRegex ? 1 : 0, removeContent ? 1 : 0), "redactWords");
            });
        }
    }

    public static MemorySegment marshalWordPointers(Arena arena, String[] words) {
        if (words == null || words.length == 0) return MemorySegment.NULL;
        MemorySegment ptrs = arena.allocate(ADDRESS, words.length);
        for (int i = 0; i < words.length; i++) {
            ptrs.setAtIndex(ADDRESS, i, arena.allocateFrom(words[i]));
        }
        return ptrs;
    }

    public static int redactWordsEx(long page, MemorySegment wordsPtrs, int wordCount, int argb, float padding,
                                     boolean wholeWord, boolean useRegex, boolean removeContent,
                                     boolean caseSensitive) {
        if (wordsPtrs == null || wordsPtrs.equals(MemorySegment.NULL) || wordCount <= 0) return 0;
        return PdfiumRuntime.executeInt(() -> {
            markPageDocUnsafeForDirectSave(page);
            check(JpdfiumH.jpdfium_redact_words_ex(page, wordsPtrs, wordCount, argb, padding,
                    wholeWord ? 1 : 0, useRegex ? 1 : 0, removeContent ? 1 : 0,
                    caseSensitive ? 1 : 0, INT_SCRATCH), "redactWordsEx");
            return INT_SCRATCH.get(JAVA_INT, 0);
        });
    }

    public static int redactWordsEx(long page, String[] words, int argb, float padding,
                                     boolean wholeWord, boolean useRegex, boolean removeContent,
                                     boolean caseSensitive) {
        if (words == null || words.length == 0) return 0;
        try (Arena a = Arena.ofConfined()) {
            MemorySegment ptrs = marshalWordPointers(a, words);
            return redactWordsEx(page, ptrs, words.length, argb, padding,
                    wholeWord, useRegex, removeContent, caseSensitive);
        }
    }

    public static void pageFlatten(long page) {
        PdfiumRuntime.execute(() -> {
            // Binding selected before invocation; a mutation must never be
            // re-invoked through the slow binding after an error.
            MethodHandle fast = FastLinks.PAGE_FLATTEN;
            if (fast != null) {
                try {
                    int rc = (int) fast.invokeExact(page);
                    check(rc, "pageFlatten");
                    return;
                } catch (Throwable t) {
                    NativeRuntime.rethrowFatal(t);
                    if (t instanceof JPDFiumException jpdfiumException) {
                        throw jpdfiumException;
                    }
                    throw new JPDFiumException("pageFlatten fast-path invocation failed", t);
                }
            }
            check(JpdfiumH.jpdfium_page_flatten(page), "pageFlatten");
        });
    }

    /**
     * Bakes the annotations a viewer draws into page content, leaving no-view markup out. Used
     * before rasterizing a page.
     */
    public static void pageFlattenDisplay(long page) {
        PdfiumRuntime.execute(() -> {
            try {
                check(
                        (int) FlattenBindings.jpdfium_page_flatten_display.invokeExact(page),
                        "pageFlattenDisplay");
            } catch (Throwable t) {
                NativeRuntime.rethrowFatal(t);
                if (t instanceof JPDFiumException jpdfiumException) throw jpdfiumException;
                throw new JPDFiumException("pageFlattenDisplay failed", t);
            }
        });
    }

    public static String textGetCharPositions(long page) {
        return PdfiumRuntime.execute(() -> {
            check(JpdfiumH.jpdfium_text_get_char_positions(page, ADDR_SCRATCH), "textGetCharPositions");
            MemorySegment strPtr = ADDR_SCRATCH.get(ADDRESS, 0);
            try {
                return FfmHelper.readNativeString(strPtr, StandardCharsets.UTF_8);
            } finally {
                JpdfiumH.jpdfium_free_string(strPtr);
            }
        });
    }

    public static void pageToImage(long doc, int pageIndex, int dpi) {
        pageToImage(doc, pageIndex, dpi, true);
    }

    /**
     * Rasterizes one page, optionally skipping the whole-document round-trip check.
     *
     * @param verify false skips the per-page round-trip; call {@link #docVerifyRoundtrip} once after
     */
    public static void pageToImage(long doc, int pageIndex, int dpi, boolean verify) {
        if (dpi <= 0) throw new IllegalArgumentException("dpi must be > 0");
        PdfiumRuntime.execute(() -> {
            check(verify
                    ? JpdfiumH.jpdfium_page_to_image(doc, pageIndex, dpi)
                    : JpdfiumH.jpdfium_page_to_image_nv(doc, pageIndex, dpi), "pageToImage");
        });
    }

    /** Whether the loaded bridge exports {@code jpdfium_doc_rotate_pages}. */
    public static boolean supportsRotatePages() {
        return Symbols.find("jpdfium_doc_rotate_pages").isPresent();
    }

    /**
     * Rotate every page by {@code quarterTurns} (normalized mod 4). When {@code additive} is
     * true the turn is added to each page's current rotation; otherwise every page's rotation is
     * set to the given value. Validates every page before modifying any page dictionary, and
     * updates indirect pages without loading their content.
     */
    public static void docRotatePages(long doc, int quarterTurns, boolean additive) {
        PdfiumRuntime.execute(() -> {
            check(
                    JpdfiumH.jpdfium_doc_rotate_pages(doc, quarterTurns, additive ? 1 : 0),
                    "docRotatePages");
        });
    }

    public static void docRebuildClean(long doc) {
        PdfiumRuntime.execute(() -> {
            check(JpdfiumH.jpdfium_doc_rebuild_clean(doc), "docRebuildClean");
        });
    }

    public static void pageReplaceWithJpeg(long doc, int pageIndex, byte[] jpegData, float wPt, float hPt) {
        pageReplaceWithJpeg(doc, pageIndex, jpegData, wPt, hPt, true);
    }

    /**
     * Replaces a page with JPEG data, optionally verifying the document round-trip.
     *
     * @param verify round-trip-verify the document after this replacement. Batch callers pass
     *     false per page and verify once via {@link #docVerifyRoundtrip(long)} instead of paying
     *     a full document save/reopen per page.
     */
    public static void pageReplaceWithJpeg(long doc, int pageIndex, byte[] jpegData, float wPt,
                                           float hPt, boolean verify) {
        if (jpegData == null || jpegData.length == 0) {
            throw new IllegalArgumentException("jpegData must not be empty");
        }
        PdfiumRuntime.execute(() -> {
            try (Arena arena = Arena.ofConfined()) {
                MemorySegment seg = arena.allocateFrom(JAVA_BYTE, jpegData);
                int rc = verify
                        ? JpdfiumH.jpdfium_page_replace_with_jpeg(
                                doc, pageIndex, seg, jpegData.length, wPt, hPt)
                        : JpdfiumH.jpdfium_page_replace_with_jpeg_nv(
                                doc, pageIndex, seg, jpegData.length, wPt, hPt);
                check(rc, "pageReplaceWithJpeg");
            }
        });
    }

    /** Verifies the document still round-trips after unverified batch replacements. */
    public static void docVerifyRoundtrip(long doc) {
        PdfiumRuntime.execute(() -> {
            check(JpdfiumH.jpdfium_doc_verify_roundtrip(doc), "docVerifyRoundtrip");
        });
    }

    /**
     * Bakes annotations and form fields into page content on every page, in one native pass over
     * the document handle.
     */
    public static void docFlattenAnnotations(long doc) {
        PdfiumRuntime.execute(() -> {
            check(JpdfiumH.jpdfium_doc_flatten_annotations(doc), "docFlattenAnnotations");
        });
    }

    /**
     * Bakes the annotations a viewer draws on every page, leaving no-view markup out. Used before
     * rasterizing the document.
     */
    public static void docFlattenAnnotationsDisplay(long doc) {
        PdfiumRuntime.execute(() -> {
            try {
                check(
                        (int)
                                FlattenBindings.jpdfium_doc_flatten_annotations_display.invokeExact(
                                        doc),
                        "docFlattenAnnotationsDisplay");
            } catch (Throwable t) {
                NativeRuntime.rethrowFatal(t);
                if (t instanceof JPDFiumException jpdfiumException) throw jpdfiumException;
                throw new JPDFiumException("docFlattenAnnotationsDisplay failed", t);
            }
        });
    }

    /**
     * Rasterizes every page at {@code dpi} and replaces its content with that image. One render
     * frame is reused until the page size changes, when it is reallocated.
     */
    public static void docFlattenToImages(long doc, int dpi) {
        if (dpi <= 0) throw new IllegalArgumentException("dpi must be > 0");
        PdfiumRuntime.execute(() -> {
            check(JpdfiumH.jpdfium_doc_flatten_to_images(doc, dpi), "docFlattenToImages");
        });
    }

    /**
     * Mark phase: create a REDACT annotation at the given rectangle.
     * No content is modified - only an annotation is stored.
     *
     * @return the annotation index within the page's annotation array
     */
    public static int annotCreateRedact(long page, float x, float y, float w, float h, int argb) {
        return PdfiumRuntime.executeInt(() -> {
            markPageDocUnsafeForDirectSave(page);
            check(JpdfiumH.jpdfium_annot_create_redact(page, x, y, w, h, argb, INT_SCRATCH), "annotCreateRedact");
            return INT_SCRATCH.get(JAVA_INT, 0);
        });
    }

    /**
     * Mark phase: find word matches and create REDACT annotations for each.
     * No content is modified - only annotations are stored.
     *
     * @return the number of REDACT annotations created
     */
    public static int redactMarkWords(long page, MemorySegment wordsPtrs, int wordCount,
                                       float padding, boolean wholeWord, boolean useRegex,
                                       boolean caseSensitive, int argb) {
        if (wordsPtrs == null || wordsPtrs.equals(MemorySegment.NULL) || wordCount <= 0) return 0;
        return PdfiumRuntime.executeInt(() -> {
            markPageDocUnsafeForDirectSave(page);
            check(JpdfiumH.jpdfium_redact_mark_words(page, wordsPtrs, wordCount, padding,
                    wholeWord ? 1 : 0, useRegex ? 1 : 0, caseSensitive ? 1 : 0,
                    argb, INT_SCRATCH), "redactMarkWords");
            return INT_SCRATCH.get(JAVA_INT, 0);
        });
    }

    public static int redactMarkWords(long page, String[] words, float padding,
                                       boolean wholeWord, boolean useRegex,
                                       boolean caseSensitive, int argb) {
        if (words == null || words.length == 0) return 0;
        try (Arena a = Arena.ofConfined()) {
            MemorySegment ptrs = marshalWordPointers(a, words);
            return redactMarkWords(page, ptrs, words.length, padding,
                    wholeWord, useRegex, caseSensitive, argb);
        }
    }

    /** Returns the number of pending REDACT annotations on the page. */
    public static int annotCountRedacts(long page) {
        return PdfiumRuntime.executeInt(() -> {
            check(JpdfiumH.jpdfium_annot_count_redacts(page, INT_SCRATCH), "annotCountRedacts");
            return INT_SCRATCH.get(JAVA_INT, 0);
        });
    }

    /** Returns JSON array of all REDACT annotation rects. */
    public static String annotGetRedactsJson(long page) {
        return PdfiumRuntime.execute(() -> {
            check(JpdfiumH.jpdfium_annot_get_redacts_json(page, ADDR_SCRATCH), "annotGetRedactsJson");
            MemorySegment strPtr = ADDR_SCRATCH.get(ADDRESS, 0);
            try {
                return FfmHelper.readNativeString(strPtr, StandardCharsets.UTF_8);
            } finally {
                JpdfiumH.jpdfium_free_string(strPtr);
            }
        });
    }

    /** Remove a specific REDACT annotation by its index. */
    public static void annotRemoveRedact(long page, int annotIndex) {
        PdfiumRuntime.execute(() -> {
            check(JpdfiumH.jpdfium_annot_remove_redact(page, annotIndex), "annotRemoveRedact");
        });
    }

    /** Remove all REDACT annotations from the page (undo all marks). */
    public static void annotClearRedacts(long page) {
        PdfiumRuntime.execute(() -> {
            check(JpdfiumH.jpdfium_annot_clear_redacts(page), "annotClearRedacts");
        });
    }

    /**
     * Commit phase: burn all REDACT annotations on the page via Object Fission.
     * Permanently removes content, paints fill rects, removes the annotations.
     * The document handle remains valid - no reload required.
     *
     * @return the number of REDACT annotations that were committed
     */
    public static int redactCommit(long page, int argb, boolean removeContent) {
        return PdfiumRuntime.executeInt(() -> {
            markPageDocUnsafeForDirectSave(page);
            check(JpdfiumH.jpdfium_redact_commit(page, argb, removeContent ? 1 : 0, INT_SCRATCH), "redactCommit");
            return INT_SCRATCH.get(JAVA_INT, 0);
        });
    }

    /**
     * Incremental save: writes only changed objects.
     * The document handle remains valid after this call.
     */
    public static byte[] docSaveIncremental(long doc) {
        return PdfiumRuntime.execute(() -> {
            check(JpdfiumH.jpdfium_doc_save_incremental(doc, ADDR_SCRATCH, LONG_SCRATCH), "docSaveIncremental");
            MemorySegment nativePtr = ADDR_SCRATCH.get(ADDRESS, 0);
            // Acquire the pointer in its own try-finally so the buffer is freed even when
            // checkNativeBuffer throws (e.g. jpdfium.maxSaveResultBytes exceeded).
            try {
                long byteLen = checkNativeBuffer(nativePtr, LONG_SCRATCH.get(JAVA_LONG, 0), "docSaveIncremental", true);
                BridgeAlloc.alloc(BridgeAlloc.Tag.SAVE_OUTPUT, byteLen);
                try {
                    return nativePtr.reinterpret(byteLen).toArray(JAVA_BYTE);
                } finally {
                    BridgeAlloc.freed(BridgeAlloc.Tag.SAVE_OUTPUT, byteLen);
                }
            } finally {
                JpdfiumH.jpdfium_free_buffer(nativePtr);
            }
        });
    }

    /**
     * Returns the raw FPDF_DOCUMENT pointer (as a MemorySegment) from a bridge handle.
     * This enables direct FFM calls to PDFium functions not covered by the bridge.
     */
    public static MemorySegment docRawHandle(long doc) {
        return PdfiumRuntime.execute(() -> {
            long raw = JpdfiumH.jpdfium_doc_raw_handle(doc);
            if (raw == 0) {
                throw new JPDFiumException("jpdfium_doc_raw_handle returned null pointer for handle " + doc);
            }
            return FfmHelper.ptrToSegment(raw);
        });
    }

    /**
     * Returns the raw FPDF_PAGE pointer (as a MemorySegment) from a bridge handle.
     */
    public static MemorySegment pageRawHandle(long page) {
        return PdfiumRuntime.execute(() -> pageRawHandle0(page));
    }

    /**
     * Returns the raw FPDF_DOCUMENT pointer for the document that owns a page.
     */
    public static MemorySegment pageDocRawHandle(long page) {
        return PdfiumRuntime.execute(() -> {
            long raw = JpdfiumH.jpdfium_page_doc_raw_handle(page);
            if (raw == 0) {
                throw new JPDFiumException("jpdfium_page_doc_raw_handle returned null pointer for handle " + page);
            }
            return FfmHelper.ptrToSegment(raw);
        });
    }

    /**
     * Create a new PDF document containing a single image page.
     */
    public static long imageToPdf(byte[] imageData, float pageWidth, float pageHeight,
                                   float margin, int position, int imageFormat) {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment cData = a.allocateFrom(JAVA_BYTE, imageData);
            return PdfiumRuntime.executeLong(() -> {
                check(JpdfiumH.jpdfium_image_to_pdf(
                        cData, imageData.length,
                        pageWidth, pageHeight, margin, position, imageFormat, LONG_SCRATCH), "imageToPdf");
                long handle = LONG_SCRATCH.get(JAVA_LONG, 0);
                PdfiumRuntime.documentOpened();
                return handle;
            });
        }
    }

    /**
     * Append an image page to an existing document.
     *
     * @param doc            bridge document handle
     * @param imageData      raw RGBA bytes with 8-byte [width][height] header
     * @param pageWidth      output page width in PDF points
     * @param pageHeight     output page height in PDF points
     * @param margin         margin in PDF points
     * @param position       placement position (POSITION_* constant)
     * @param imageFormat    0=auto, 1=PNG, 2=JPEG, 3=raw RGBA with header
     * @param insertAtIndex  0-based page index to insert at, or -1 to append
     */
    public static void docAddImagePage(long doc, byte[] imageData, float pageWidth, float pageHeight,
                                        float margin, int position, int imageFormat, int insertAtIndex) {
        try (Arena a = Arena.ofConfined()) {
            MemorySegment cData = a.allocateFrom(JAVA_BYTE, imageData);
            PdfiumRuntime.execute(() -> {
                check(JpdfiumH.jpdfium_doc_add_image_page(
                        doc, cData, imageData.length,
                        pageWidth, pageHeight, margin, position, imageFormat, insertAtIndex),
                        "docAddImagePage");
            });
        }
    }


    public static int signatureCount(long doc) {
        return PdfiumRuntime.executeInt(() -> {
            check(JpdfiumH.jpdfium_signature_count(doc, INT_SCRATCH), "signatureCount");
            return INT_SCRATCH.get(JAVA_INT, 0);
        });
    }

    public static int signatureRevisionCount(long doc) {
        return PdfiumRuntime.executeInt(() -> {
            check(JpdfiumH.jpdfium_signature_revision_count(doc, INT_SCRATCH), "signatureRevisionCount");
            return INT_SCRATCH.get(JAVA_INT, 0);
        });
    }

    /** Flat JSON info for one signature field. */
    public static String signatureInfo(long doc, int index) {
        return PdfiumRuntime.execute(() -> {
            check(JpdfiumH.jpdfium_signature_info(doc, index, ADDR_SCRATCH), "signatureInfo");
            MemorySegment strPtr = ADDR_SCRATCH.get(ADDRESS, 0);
            try {
                return FfmHelper.readNativeString(strPtr, StandardCharsets.UTF_8);
            } finally {
                JpdfiumH.jpdfium_free_string(strPtr);
            }
        });
    }

    /** Digest of the signature /ByteRange (0=SHA1, 1=SHA256, 2=SHA384, 3=SHA512). */
    public static byte[] signatureDigest(long doc, int index, int algorithm) {
        return PdfiumRuntime.execute(() -> {
            check(JpdfiumH.jpdfium_signature_digest(doc, index, algorithm, ADDR_SCRATCH, LONG_SCRATCH),
                    "signatureDigest");
            MemorySegment nativePtr = ADDR_SCRATCH.get(ADDRESS, 0);
            try {
                long len = checkNativeBuffer(nativePtr, LONG_SCRATCH.get(JAVA_LONG, 0), "signatureDigest", false);
                return nativePtr == null ? new byte[0] : nativePtr.reinterpret(len).toArray(JAVA_BYTE);
            } finally {
                if (nativePtr != null) {
                    JpdfiumH.jpdfium_free_buffer(nativePtr);
                }
            }
        });
    }
}
