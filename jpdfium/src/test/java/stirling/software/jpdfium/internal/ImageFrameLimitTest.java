package stirling.software.jpdfium.internal;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.util.Base64;
import java.util.Locale;
import java.util.concurrent.TimeUnit;

import org.junit.jupiter.api.Test;

/**
 * Regression coverage for the frame guard. The probe runs in a separate JVM
 * because {@link ImageCodecs} reads its limits once at class initialization.
 */
class ImageFrameLimitTest {

    @Test
    void rejectsTwoFrameGifWhenLimitIsOne() throws Exception {
        assertProbe("two");
    }

    @Test
    void acceptsSingleFrameGifWhenLimitIsOne() throws Exception {
        assertProbe("one");
    }

    @Test
    void rejectsTwoFrameGifFileWhenLimitIsOne() throws Exception {
        assertProbe("two-path");
    }

    @Test
    void acceptsSingleFrameGifFileWhenLimitIsOne() throws Exception {
        assertProbe("one-path");
    }

    @Test
    void rejectsEmptySequenceGifAsIOException() {
        byte[] emptyGif = Base64.getDecoder().decode(
                "R0lGODlhIIAgAIEAANweHgAAAAAAAAAAACH/C05fVAAAIACgAAAINQABCBxIsKDBgwgTKlzIsKHD"
                        + "hxBKnEixosWLGDNqP0IPAAAAAACKHEkAAAAAAAAAAAg1AAEIHEiwoMGDCBMqXMiwocOH"
                        + "EDNq3Mj/CBy6FbIntYAAOw==");
        assertThrows(IOException.class, () -> ImageCodecs.decodeImage(emptyGif));
    }

    private static void assertProbe(String mode) throws Exception {
        String javaHome = System.getProperty("java.home");
        Path java = Path.of(javaHome, "bin", isWindows() ? "java.exe" : "java");
        Process process = new ProcessBuilder(
                        java.toString(),
                        "-Djpdfium.image.max_frames=1",
                        "-cp",
                        System.getProperty("java.class.path"),
                        ImageFrameLimitProbe.class.getName(),
                        mode)
                .redirectErrorStream(true)
                .start();

        String output = new String(process.getInputStream().readAllBytes(), StandardCharsets.UTF_8);
        assertTrue(process.waitFor(60, TimeUnit.SECONDS), "probe timed out: " + output);
        assertEquals(0, process.exitValue(), output);
    }

    private static boolean isWindows() {
        return System.getProperty("os.name", "").toLowerCase(Locale.ROOT).contains("win");
    }
}
