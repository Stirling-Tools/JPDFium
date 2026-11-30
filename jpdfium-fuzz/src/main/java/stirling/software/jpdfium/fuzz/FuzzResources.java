package stirling.software.jpdfium.fuzz;

import stirling.software.jpdfium.panama.PdfiumRuntime;

/**
 * Leak guard shared by the PDF fuzz targets. Each input must leave the
 * document/page/session registries at their pre-run value; an abandoned native
 * handle is a fuzz finding, not a benchmark footnote.
 */
final class FuzzResources {

    private static final PdfiumRuntime.LiveResources BASELINE = PdfiumRuntime.liveResources();

    private FuzzResources() {}

    static void assertNoLeak() {
        PdfiumRuntime.LiveResources live = PdfiumRuntime.liveResources();
        if (!BASELINE.equals(live)) {
            throw new AssertionError(
                    "fuzz input leaked native resources: baseline=" + BASELINE + " live=" + live);
        }
    }
}
