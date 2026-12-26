package stirling.software.jpdfium.internal;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Locale;
import java.util.concurrent.TimeUnit;
import org.junit.jupiter.api.Test;

/**
 * Regression coverage for no-codec {@code encodeView} dimension and pixel guards.
 * Runs in a subprocess because {@link ImageCodecs} reads its limits once at init.
 */
class ImageViewLimitTest {

    @Test
    void rejectsViewExceedingMaxDimension() throws Exception {
        assertProbe("max_dimension", "-Djpdfium.image.max_dimension=2");
    }

    @Test
    void rejectsViewExceedingMaxPixels() throws Exception {
        assertProbe("max_pixels", "-Djpdfium.image.max_pixels=4");
    }

    @Test
    void acceptsViewWithinConfiguredLimits() throws Exception {
        assertProbe("ok", "-Djpdfium.image.max_dimension=2", "-Djpdfium.image.max_pixels=4");
    }

    private static void assertProbe(String mode, String... props) throws Exception {
        String javaHome = System.getProperty("java.home");
        Path java = Path.of(javaHome, "bin", isWindows() ? "java.exe" : "java");
        var cmd = new ArrayList<String>();
        cmd.add(java.toString());
        Collections.addAll(cmd, props);
        cmd.add("-cp");
        cmd.add(System.getProperty("java.class.path"));
        cmd.add(ImageViewLimitProbe.class.getName());
        cmd.add(mode);
        Path log = Files.createTempFile("image-view-limit-", ".log");
        Process process = null;
        try {
            process = new ProcessBuilder(cmd)
                    .redirectErrorStream(true)
                    .redirectOutput(log.toFile())
                    .start();
            boolean finished = process.waitFor(60, TimeUnit.SECONDS);
            if (!finished) {
                process.destroyForcibly();
                process.waitFor(5, TimeUnit.SECONDS);
            }
            String output = Files.readString(log, StandardCharsets.UTF_8);
            assertTrue(finished, "probe timed out: " + output);
            assertEquals(0, process.exitValue(), output);
        } finally {
            if (process != null && process.isAlive()) {
                process.destroyForcibly();
            }
            Files.deleteIfExists(log);
        }
    }

    private static boolean isWindows() {
        return System.getProperty("os.name", "").toLowerCase(Locale.ROOT).contains("win");
    }
}
