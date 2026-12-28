package stirling.software.jpdfium.panama;

import org.junit.jupiter.api.Test;
import stirling.software.jpdfium.exception.NativeLoadException;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.attribute.FileTime;
import java.util.List;
import java.util.Map;
import java.util.regex.Pattern;

import org.junit.jupiter.api.io.TempDir;

import static org.junit.jupiter.api.Assertions.assertDoesNotThrow;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;
import java.util.Arrays;

class NativeLoaderTest {

    private static final Pattern PATTERN = Pattern.compile("(linux(-musl)?|darwin|windows)-(x64|arm64)");

    @Test
    void detectsPlatformCorrectly() {
        String platform = NativeLoader.detectPlatform();
        assertTrue(
                PATTERN.matcher(platform).matches(),
                "Unexpected platform string: " + platform);
    }

    @Test
    void loadsNativeLibrary() {
        assertDoesNotThrow(NativeLoader::ensureLoaded);
    }

    @Test
    void idempotentLoad() {
        // Calling twice must not throw
        NativeLoader.ensureLoaded();
        assertDoesNotThrow(NativeLoader::ensureLoaded);
    }

    /**
     * Production loading must fail closed: a natives jar that lists libraries
     * without an integrity manifest is never extracted and loaded. This pins
     * the behaviour so a future change cannot quietly downgrade it - and is why
     * test tasks must NOT set {@code jpdfium.natives.allowUnsigned} globally.
     */
    @Test
    void refusesUnsignedNativesManifestByDefault() {
        assertFalse(Boolean.getBoolean("jpdfium.natives.allowUnsigned"),
                "tests must not globally disable the unsigned-natives guard");

        NativeLoadException ex =
                assertThrows(NativeLoadException.class,
                        () -> NativeLoader.failClosedOnMissingChecksums("linux-x64"));
        assertTrue(rootCauseMessage(ex).contains("refusing to load unverified native libraries"),
                "fail-closed must name the reason: " + rootCauseMessage(ex));
    }

    /** The explicit opt-in still bypasses the guard, for local development. */
    @Test
    void unsignedOptInIsHonouredWhenSetExplicitly() {
        String previous = System.getProperty("jpdfium.natives.allowUnsigned");
        System.setProperty("jpdfium.natives.allowUnsigned", "true");
        try {
            assertDoesNotThrow(() -> NativeLoader.failClosedOnMissingChecksums("linux-x64"));
        } finally {
            if (previous == null) {
                System.clearProperty("jpdfium.natives.allowUnsigned");
            } else {
                System.setProperty("jpdfium.natives.allowUnsigned", previous);
            }
        }
    }

    /** Every packaged library must be covered by the checksum manifest. */
    @Test
    void everyPackagedLibraryIsChecksummed() throws IOException {
        String platform = NativeLoader.detectPlatform();
        String base = "/natives/" + platform + "/";
        try (InputStream index = NativeLoader.class.getResourceAsStream(base + "native-libs.txt")) {
            List<String> libs = index == null ? List.of() : readLines(index);
            if (libs.isEmpty()) {
                return;  // stub/fallback classpath: nothing to attest
            }
            String manifest;
            try (InputStream sums = NativeLoader.class.getResourceAsStream(
                    base + "native-libs.sha256")) {
                manifest = sums == null ? "" : readText(sums);
            }
            Map<String, String> checksums = NativeCache.parseChecksums(manifest);
            assertFalse(checksums.isEmpty(), "natives jar ships libraries without checksums");
            List<String> bundleEntries;
            try (InputStream sizes = NativeLoader.class.getResourceAsStream(base + "bundle.sizes")) {
                bundleEntries = sizes == null || NativeLoader.class.getResource(base + "bundle.xz") == null
                        ? List.of()
                        : readLines(sizes).stream()
                                .map(line -> line.substring(0, line.indexOf('\t')))
                                .toList();
            }
            for (String lib : libs) {
                assertTrue(checksums.containsKey(lib), "library not in checksum manifest: " + lib);
                assertTrue(
                        NativeLoader.findResource(base + lib) != null || bundleEntries.contains(lib),
                        "missing: " + lib);
            }
        }
    }

    @Test
    void sweepDisabledPropertySkipsScheduling(@TempDir Path tmp) throws Exception {
        String previousTmp = System.getProperty("java.io.tmpdir");
        String previousSweep = System.getProperty(NativeCache.SWEEP_PROPERTY);
        NativeLoader.resetTempSweepForTests();
        try {
            Path stale = Files.createDirectories(tmp.resolve("jpdfium-disabled-stale"));
            Files.setLastModifiedTime(stale, FileTime.fromMillis(
                    System.currentTimeMillis() - 2L * 60L * 60L * 1000L));
            System.setProperty("java.io.tmpdir", tmp.toString());
            System.setProperty(NativeCache.SWEEP_PROPERTY, "false");

            Thread scheduled = NativeLoader.scheduleTempDirSweep(tmp.resolve("exclude"));

            assertNull(scheduled, "disabled sweep must not spawn a thread");
            assertTrue(Files.exists(stale), "disabled sweep must not delete stale dirs");
        } finally {
            restoreProperty("java.io.tmpdir", previousTmp);
            restoreProperty(NativeCache.SWEEP_PROPERTY, previousSweep);
            NativeLoader.resetTempSweepForTests();
        }
    }

    @Test
    void sweepRunsAsynchronouslyOnDaemonThread(@TempDir Path tmp) throws Exception {
        String previousTmp = System.getProperty("java.io.tmpdir");
        String previousSweep = System.getProperty(NativeCache.SWEEP_PROPERTY);
        NativeLoader.resetTempSweepForTests();
        try {
            Path stale = Files.createDirectories(tmp.resolve("jpdfium-async-stale"));
            Files.writeString(stale.resolve("pdfium.dll"), "x");
            Files.setLastModifiedTime(stale, FileTime.fromMillis(
                    System.currentTimeMillis() - 2L * 60L * 60L * 1000L));
            System.setProperty("java.io.tmpdir", tmp.toString());
            System.clearProperty(NativeCache.SWEEP_PROPERTY);

            Thread scheduled = NativeLoader.scheduleTempDirSweep(tmp.resolve("exclude"));

            assertNotNull(scheduled, "sweep should be scheduled once");
            assertEquals("jpdfium-temp-sweep", scheduled.getName());
            assertTrue(scheduled.isDaemon(), "background sweep must not keep the JVM alive");
            assertNull(NativeLoader.scheduleTempDirSweep(tmp.resolve("exclude")),
                    "at most one sweep per JVM lifetime");
            scheduled.join(10_000);
            assertFalse(scheduled.isAlive(), "background sweep should finish promptly");
            assertFalse(Files.exists(stale), "stale dir must be swept in background");
        } finally {
            restoreProperty("java.io.tmpdir", previousTmp);
            restoreProperty(NativeCache.SWEEP_PROPERTY, previousSweep);
            NativeLoader.resetTempSweepForTests();
        }
    }

    private static void restoreProperty(String key, String previous) {
        if (previous == null) {
            System.clearProperty(key);
        } else {
            System.setProperty(key, previous);
        }
    }

    private static List<String> readLines(InputStream in) throws IOException {
        try (in; ByteArrayOutputStream bos = new ByteArrayOutputStream()) {
            in.transferTo(bos);
            return Arrays.stream(bos.toString(StandardCharsets.UTF_8).split("\\R"))
                    .map(String::trim)
                    .filter(l -> !l.isEmpty() && l.charAt(0) != '#')
                    .toList();
        }
    }

    private static String readText(InputStream in) throws IOException {
        try (in; ByteArrayOutputStream bos = new ByteArrayOutputStream()) {
            in.transferTo(bos);
            return bos.toString(StandardCharsets.UTF_8);
        }
    }

    private static String rootCauseMessage(Throwable t) {
        for (Throwable c = t; c != null; c = c.getCause()) {
            if (c.getMessage() != null) return c.getMessage();
        }
        return "";
    }
}
