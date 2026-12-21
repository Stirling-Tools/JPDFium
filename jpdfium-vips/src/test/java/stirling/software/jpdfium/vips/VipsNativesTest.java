package stirling.software.jpdfium.vips;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;
import org.tukaani.xz.LZMA2Options;
import org.tukaani.xz.XZOutputStream;

class VipsNativesTest {

    @Test
    void matchesCoreVipsLibrariesAcrossPlatforms() {
        assertTrue(VipsNatives.isVipsLib("vips-42.dll"));
        assertTrue(VipsNatives.isVipsLib("VIPS-42.DLL"));
        assertTrue(VipsNatives.isVipsLib("vips.dll"));
        assertTrue(VipsNatives.isVipsLib("vips.42.dll"));
        assertTrue(VipsNatives.isVipsLib("libvips-42.dll"));
        assertTrue(VipsNatives.isVipsLib("libvips.so.42"));
        assertTrue(VipsNatives.isVipsLib("libvips.so"));
        assertTrue(VipsNatives.isVipsLib("libvips.42.dylib"));
        assertTrue(VipsNatives.isVipsLib("libvips.dylib"));
    }

    @Test
    void rejectsVipsPluginsAndWrappers() {
        assertFalse(VipsNatives.isVipsLib("vips-jxl.dll"));
        assertFalse(VipsNatives.isVipsLib("vips-heif.dll"));
        assertFalse(VipsNatives.isVipsLib("vips-cpp.dll"));
        assertFalse(VipsNatives.isVipsLib("libvips-cpp.so.42"));
        assertFalse(VipsNatives.isVipsLib("libvips-cpp.42.dylib"));
        assertFalse(VipsNatives.isVipsLib("glib-2.0-0.dll"));
        assertFalse(VipsNatives.isVipsLib("gobject-2.0-0.dll"));
        assertFalse(VipsNatives.isVipsLib("aom.dll"));
    }

    @Test
    void matchesGlibLibraries() {
        assertTrue(VipsNatives.isGlibLib("glib-2.0-0.dll"));
        assertTrue(VipsNatives.isGlibLib("libglib-2.0.so.0"));
        assertTrue(VipsNatives.isGlibLib("libglib-2.0.0.dylib"));
        assertFalse(VipsNatives.isGlibLib("gio-2.0-0.dll"));
        assertFalse(VipsNatives.isGlibLib("gmodule-2.0-0.dll"));
        assertFalse(VipsNatives.isGlibLib("vips-42.dll"));
    }

    @Test
    void matchesGobjectLibraries() {
        assertTrue(VipsNatives.isGobjectLib("gobject-2.0-0.dll"));
        assertTrue(VipsNatives.isGobjectLib("libgobject-2.0.so.0"));
        assertTrue(VipsNatives.isGobjectLib("libgobject-2.0.0.dylib"));
        assertFalse(VipsNatives.isGobjectLib("glib-2.0-0.dll"));
        assertFalse(VipsNatives.isGobjectLib("vips-42.dll"));
    }

    @Test
    void extractsSolidAlignedBundleByteForByte(@TempDir Path dir) throws IOException {
        byte[] a = "hello-vips-13".getBytes(StandardCharsets.UTF_8); // 13 bytes -> 3 bytes pad
        byte[] b = "0123456789abcdef".getBytes(StandardCharsets.UTF_8); // 16 bytes -> 0 bytes pad
        byte[] c = {1, 2, 3, 4, 5}; // 5 bytes -> 11 bytes pad
        ByteArrayOutputStream raw = new ByteArrayOutputStream();
        try (XZOutputStream xz = new XZOutputStream(raw, new LZMA2Options(1))) {
            xz.write(a);
            xz.write(new byte[3]);
            xz.write(b);
            xz.write(c);
            xz.write(new byte[11]);
        }
        List<String> sizes = List.of(
                "liba.dylib\t" + a.length,
                "libb.dylib\t" + b.length,
                "libc.dylib\t" + c.length);
        List<Path> out = VipsNatives.extractSolidBundleStream(
                sizes, new ByteArrayInputStream(raw.toByteArray()), dir);
        assertEquals(3, out.size());
        assertArrayEquals(a, Files.readAllBytes(dir.resolve("liba.dylib")));
        assertArrayEquals(b, Files.readAllBytes(dir.resolve("libb.dylib")));
        assertArrayEquals(c, Files.readAllBytes(dir.resolve("libc.dylib")));
    }

    @Test
    void rejectsUnsafeBundleEntryNames(@TempDir Path dir) throws IOException {
        Path sub = Files.createDirectory(dir.resolve("sub"));
        ByteArrayOutputStream raw = new ByteArrayOutputStream();
        try (XZOutputStream xz = new XZOutputStream(raw, new LZMA2Options(1))) {
            xz.write(new byte[] {1, 2, 3});
            xz.write(new byte[13]); // full 16-byte alignment padding
        }
        assertThrows(
                IOException.class,
                () -> VipsNatives.extractSolidBundleStream(
                        List.of("../evil.dll\t3"),
                        new ByteArrayInputStream(raw.toByteArray()),
                        sub));
        assertFalse(Files.exists(dir.resolve("evil.dll")));
        assertThrows(
                IOException.class,
                () -> VipsNatives.extractSolidBundleStream(
                        List.of("liba.dll\t-1"),
                        new ByteArrayInputStream(raw.toByteArray()),
                        sub));
        assertThrows(
                IOException.class,
                () -> VipsNatives.extractSolidBundleStream(
                        List.of("liba.dll\tnot-a-number"),
                        new ByteArrayInputStream(raw.toByteArray()),
                        sub));
        try (var s = Files.list(sub)) {
            assertEquals(0, s.count());
        }
    }

    @Test
    void cleansUpOutputsOnTruncatedPaddingAndTrailingData(@TempDir Path dir) throws IOException {
        ByteArrayOutputStream truncatedPad = new ByteArrayOutputStream();
        try (XZOutputStream xz = new XZOutputStream(truncatedPad, new LZMA2Options(1))) {
            xz.write(new byte[] {1, 2, 3});
            xz.write(new byte[5]); // needs 13 padding bytes
        }
        assertThrows(
                IOException.class,
                () -> VipsNatives.extractSolidBundleStream(
                        List.of("liba.so\t3"),
                        new ByteArrayInputStream(truncatedPad.toByteArray()),
                        dir));
        assertFalse(Files.exists(dir.resolve("liba.so")));

        ByteArrayOutputStream trailingAfterTwo = new ByteArrayOutputStream();
        try (XZOutputStream xz = new XZOutputStream(trailingAfterTwo, new LZMA2Options(1))) {
            xz.write("abcd".getBytes(StandardCharsets.UTF_8));
            xz.write(new byte[12]);
            xz.write(new byte[] {9}); // unexpected trailing byte
        }
        assertThrows(
                IOException.class,
                () -> VipsNatives.extractSolidBundleStream(
                        List.of("first.so\t4"),
                        new ByteArrayInputStream(trailingAfterTwo.toByteArray()),
                        dir));
        assertFalse(Files.exists(dir.resolve("first.so")));
    }

    @Test
    void rejectsTrailingDataAndCorruptBundleStream(@TempDir Path dir) throws IOException {
        ByteArrayOutputStream withExtra = new ByteArrayOutputStream();
        try (XZOutputStream xz = new XZOutputStream(withExtra, new LZMA2Options(1))) {
            xz.write("abcd".getBytes(StandardCharsets.UTF_8));
            xz.write(new byte[12]); // valid padding
            xz.write(new byte[] {99}); // unexpected trailing byte
        }
        assertThrows(
                IOException.class,
                () -> VipsNatives.extractSolidBundleStream(
                        List.of("liba.so\t4"),
                        new ByteArrayInputStream(withExtra.toByteArray()),
                        dir));
        assertFalse(Files.exists(dir.resolve("liba.so")));

        ByteArrayOutputStream valid = new ByteArrayOutputStream();
        try (XZOutputStream xz = new XZOutputStream(valid, new LZMA2Options(1))) {
            xz.write("0123456789abcdef".getBytes(StandardCharsets.UTF_8));
        }
        byte[] corrupted = valid.toByteArray();
        corrupted[corrupted.length - 1] ^= 0x01; // flip last footer byte
        assertThrows(
                IOException.class,
                () -> VipsNatives.extractSolidBundleStream(
                        List.of("liba.so\t16"), new ByteArrayInputStream(corrupted), dir));
        assertFalse(Files.exists(dir.resolve("liba.so")));
    }

    @Test
    void fallsBackToIndividualResourcesWithoutSolidBundle(@TempDir Path dir) throws IOException {
        Path resDir = Path.of("jpdfium-vips/build/resources/test/natives/vips-fallback-test");
        if (!Files.exists(resDir)) {
            resDir = Path.of("build/resources/test/natives/vips-fallback-test");
        }
        Files.createDirectories(resDir);
        Path resFile = resDir.resolve("libsolo.so");
        byte[] payload = "solo-vips-payload".getBytes(StandardCharsets.UTF_8);
        try {
            Files.write(resFile, payload);
            List<Path> out = VipsNatives.extractAll(
                    "/natives/vips-fallback-test/", List.of("libsolo.so"), dir);
            assertEquals(1, out.size());
            assertArrayEquals(payload, Files.readAllBytes(out.getFirst()));
        } finally {
            Files.deleteIfExists(resFile);
        }
    }
}
