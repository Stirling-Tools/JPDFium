package stirling.software.jpdfium.fuzz;

import stirling.software.jpdfium.panama.PdfiumRuntime;

/**
 * Leak guard shared by the PDF fuzz targets. Each input must leave the
 * document/page/session registries at their pre-run value; an abandoned native
 * handle is a fuzz finding, not a benchmark footnote.
 */
final class FuzzResources {

    private static PdfiumRuntime.LiveResources baseline;

    private FuzzResources() {}

    /**
     * Capture the baseline before the first input opens any native resource.
     * Doing this lazily in {@link #assertNoLeak()} would record the first
     * input's abandoned handles as the baseline and hide that leak forever.
     */
    static void initializeBaseline() {
        if (baseline == null) baseline = PdfiumRuntime.liveResources();
    }

    static void assertNoLeak() {
        initializeBaseline();
        PdfiumRuntime.LiveResources live = PdfiumRuntime.liveResources();
        if (!baseline.equals(live)) {
            throw new AssertionError(
                    "fuzz input leaked native resources: baseline=" + baseline + " live=" + live);
        }
    }
}
