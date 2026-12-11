package stirling.software.jpdfium.bench;

import org.openjdk.jmh.annotations.Benchmark;
import org.openjdk.jmh.annotations.BenchmarkMode;
import org.openjdk.jmh.annotations.Fork;
import org.openjdk.jmh.annotations.Level;
import org.openjdk.jmh.annotations.Measurement;
import org.openjdk.jmh.annotations.Mode;
import org.openjdk.jmh.annotations.OutputTimeUnit;
import org.openjdk.jmh.annotations.Scope;
import org.openjdk.jmh.annotations.Setup;
import org.openjdk.jmh.annotations.State;
import org.openjdk.jmh.annotations.TearDown;
import org.openjdk.jmh.annotations.Warmup;
import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.model.ProgressiveStatus;
import stirling.software.jpdfium.model.RenderQuality;

import java.io.IOException;
import java.io.InputStream;
import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.util.Objects;
import java.util.concurrent.TimeUnit;

/**
 * JMH microbenchmarks for JPDFium's FFM / Panama layer.
 *
 * <p>These benchmarks are deliberately <em>stub-safe</em>: they measure the Java
 * call path (FFM downcall wiring, Arena allocation, Java object construction)
 * rather than actual PDFium rendering performance. That makes them portable to
 * CI runners that do not have a real PDFium binary, while still catching
 * regressions in:
 * <ul>
 *   <li>jextract-generated downcall overhead
 *   <li>Arena / MemorySegment allocation cost
 *   <li>Object construction cost for {@code PdfDocument}, {@code PdfPage}, {@code RenderResult}
 *   <li>String serialisation cost for JSON text extraction
 * </ul>
 *
 * <p>Run with: {@code ./gradlew :jpdfium:jmh}
 * <p>Results land in {@code jpdfium/build/results/jmh/results.json}
 */
@BenchmarkMode(Mode.AverageTime)
@OutputTimeUnit(TimeUnit.MILLISECONDS)
@Warmup(iterations = 2, time = 2, timeUnit = TimeUnit.SECONDS)
@Measurement(iterations = 3, time = 2, timeUnit = TimeUnit.SECONDS)
@Fork(1)
@State(Scope.Benchmark)
public class BenchmarkSuite {

    /** Number of downcalls per iteration in {@link #ffmDowncallOverheadBatch}. */
    private static final int DOWNCCALL_BATCH = 1_000;

    private byte[] pdfBytes;

    @Setup(Level.Trial)
    public void loadPdf() throws IOException {
        try (InputStream in = BenchmarkSuite.class
                .getResourceAsStream("/pdfs/general/minimal.pdf")) {
            if (in == null) {
                throw new IOException(
                    "minimal.pdf not found on classpath. "
                    + "Ensure the jpdfium test resources are on the jmh classpath.");
            }
            pdfBytes = in.readAllBytes();
        }
    }

    /**
     * Measures the round-trip cost of opening a PDF from bytes, reading its
     * page count, and closing it. This exercises:
     * - FFM downcall to jpdfium_doc_open_bytes
     * - jpdfium_doc_page_count
     * - jpdfium_doc_close
     * - Java object construction/destruction overhead
     */
    @Benchmark
    public int docOpenPageCountClose() throws Exception {
        try (PdfDocument doc = PdfDocument.open(pdfBytes.clone())) {
            return doc.pageCount();
        }
    }

    /**
     * Measures the round-trip cost of opening a doc, opening page 0, rendering
     * it at 72 DPI, and closing everything. This exercises:
     * - jpdfium_page_open, jpdfium_render_page, jpdfium_free_buffer, jpdfium_page_close
     * - RenderResult object construction and byte array allocation
     */
    @Benchmark
    public int renderAt72Dpi() throws Exception {
        try (PdfDocument doc = PdfDocument.open(pdfBytes.clone())) {
            try (PdfPage page = doc.page(0)) {
                var result = page.renderAt(72);
                // Return something to prevent dead-code elimination.
                return result.width() * result.height();
            }
        }
    }

    @Benchmark
    public int renderAt72DpiFast() throws Exception {
        try (PdfDocument doc = PdfDocument.open(pdfBytes.clone())) {
            try (PdfPage page = doc.page(0)) {
                var result = page.renderAt(72, RenderQuality.FAST);
                return result.width() * result.height();
            }
        }
    }

    @Benchmark
    public int renderAt72DpiScreen() throws Exception {
        try (PdfDocument doc = PdfDocument.open(pdfBytes.clone())) {
            try (PdfPage page = doc.page(0)) {
                var result = page.renderAt(72, RenderQuality.SCREEN);
                return result.width() * result.height();
            }
        }
    }


    @Benchmark
    public int renderAt150Dpi() throws Exception {
        try (PdfDocument doc = PdfDocument.open(pdfBytes.clone())) {
            try (PdfPage page = doc.page(0)) {
                var result = page.renderAt(150);
                return result.width() * result.height();
            }
        }
    }

    /**
     * Measures the cost of extracting page text as JSON. This exercises:
     * - jpdfium_text_get_chars
     * - JSON serialisation in the native bridge
     * - String unmarshalling from native memory
     */
    @Benchmark
    public int extractTextJson() throws Exception {
        try (PdfDocument doc = PdfDocument.open(pdfBytes.clone())) {
            try (PdfPage page = doc.page(0)) {
                String json = page.extractTextJson();
                return json.length();
            }
        }
    }

    /**
     * Measures the cost of serialising the document back to a PDF byte array.
     * This exercises jpdfium_doc_save_bytes and the buffer copy path.
     */
    @Benchmark
    public int saveToBytes() throws Exception {
        try (PdfDocument doc = PdfDocument.open(pdfBytes.clone())) {
            byte[] saved = doc.saveBytes();
            return saved.length;
        }
    }

    /**
     * State for benchmarks that keep a document open across iterations so
     * only the page lifecycle cost is measured.
     */
    @State(Scope.Thread)
    public static class OpenDocState {
        public PdfDocument doc;
        public Arena arena;
        public MemorySegment targetBuffer;
        public int width;
        public int height;

        @Setup(Level.Trial)
        @SuppressWarnings("MustBeClosedChecker") // arena/doc are trial state, closed in @TearDown
        public void openDoc() throws Exception {
            byte[] bytes;
            try (InputStream in = BenchmarkSuite.class
                    .getResourceAsStream("/pdfs/general/minimal.pdf")) {
                bytes = Objects.requireNonNull(in).readAllBytes();
            }
            doc = PdfDocument.open(bytes);
            arena = Arena.ofConfined();
            try (PdfPage page = doc.page(0)) {
                width = (int) page.size().width();
                height = (int) page.size().height();
                targetBuffer = arena.allocate((long) width * height * 4);
            }
        }

        @TearDown(Level.Trial)
        public void closeDoc() throws Exception {
            arena.close();
            doc.close();
        }
    }

    @Benchmark
    public int renderIntoZeroAllocFast(OpenDocState state) throws Exception {
        try (PdfPage page = state.doc.page(0)) {
            page.renderInto(state.targetBuffer, state.width, state.height, RenderQuality.FAST);
            return state.width * state.height;
        }
    }

    @Benchmark
    public int renderIntoZeroAllocPrint(OpenDocState state) throws Exception {
        try (PdfPage page = state.doc.page(0)) {
            page.renderInto(state.targetBuffer, state.width, state.height, RenderQuality.PRINT);
            return state.width * state.height;
        }
    }

    @Benchmark
    public int renderProgressiveComplete(OpenDocState state) throws Exception {
        try (PdfPage page = state.doc.page(0);
             var session = page.startProgressiveRender(state.targetBuffer, state.width, state.height, RenderQuality.FAST)) {
            var status = session.step();
            while (status == ProgressiveStatus.TO_BE_CONTINUED) {
                status = session.step();
            }
            return status.code();
        }
    }

    @Benchmark
    public int pageOpenRenderClose(OpenDocState state) throws Exception {
        try (PdfPage page = state.doc.page(0)) {
            var result = page.renderAt(72);
            return result.rgba().length;
        }
    }

    /**
     * Measures the Java-to-FFM downcall path cost by calling
     * {@code jpdfium_doc_page_count} in a batch on an already-open document
     * handle. Each call is a single native downcall with no allocation.
     *
     * <p>The calls are batched because a single downcall (~10-20ns) is below the
     * resolution that a shared CI runner can measure reliably: at that scale the
     * result is dominated by scheduler jitter and CPU frequency scaling rather
     * than the downcall itself. Batching averages per-call jitter away and brings
     * the measurement into the microsecond range, where a regression in the
     * jextract/Arena path is actually observable.
     */
    @Benchmark
    public int ffmDowncallOverheadBatch(OpenDocState state) {
        int sum = 0;
        for (int i = 0; i < DOWNCCALL_BATCH; i++) {
            sum += state.doc.pageCount();
        }
        return sum;
    }
}
