package stirling.software.jpdfium.fuzz;

import stirling.software.jpdfium.doc.PdfFontEmbedder;
import stirling.software.jpdfium.exception.JPDFiumException;

import java.io.File;
import java.io.IOException;
import java.nio.file.Path;
import java.util.Arrays;

/**
 * Jazzer target for the embedded-font cmap expansion path.
 *
 * <p>Malformed PDFs, missing donors and unsupported font programs are expected; only
 * unexpected runtime failures and native resource leaks are findings.
 */
public final class PdfFontCmapFuzzTarget {

    private static final Path[] DONOR_DIRS = donorDirs();

    private PdfFontCmapFuzzTarget() {}

    public static void fuzzerTestOneInput(byte[] data) {
        if (data.length < 8 || data.length > 8 * 1024 * 1024) {
            return;
        }
        try {
            PdfFontEmbedder.Result result =
                    PdfFontEmbedder.expandBasicAlnumCoverage(data, DONOR_DIRS);
            byte[] out = result.pdf();
            if (!hasPdfHeader(out)) {
                throw new AssertionError("cmap expansion returned a non-PDF output");
            }
        } catch (JPDFiumException | IOException | IllegalArgumentException expected) {
            // Malformed input, unavailable donors and unsupported fonts are expected.
        } finally {
            FuzzResources.assertNoLeak();
        }
    }

    private static boolean hasPdfHeader(byte[] data) {
        if (data == null || data.length < 5) return false;
        int limit = Math.min(data.length - 5, 1024);
        for (int i = 0; i <= limit; i++) {
            if (data[i] == '%' && data[i + 1] == 'P' && data[i + 2] == 'D'
                    && data[i + 3] == 'F' && data[i + 4] == '-') {
                return true;
            }
        }
        return false;
    }

    private static Path[] donorDirs() {
        String configured = System.getProperty("jpdfium.fuzz.fontDirs");
        if (configured == null || configured.isBlank()) return new Path[0];
        return Arrays.stream(configured.split(java.util.regex.Pattern.quote(File.pathSeparator)))
                .filter(value -> !value.isBlank())
                .map(Path::of)
                .toArray(Path[]::new);
    }
}
