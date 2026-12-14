package stirling.software.jpdfium.doc;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.ByteArrayOutputStream;
import java.lang.ref.WeakReference;
import java.lang.module.Configuration;
import java.lang.module.ModuleFinder;
import java.net.URI;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.Set;

import org.apache.fontbox.ttf.CmapTable;
import org.apache.fontbox.ttf.OS2WindowsMetricsTable;
import org.apache.fontbox.ttf.TTFParser;
import org.apache.fontbox.ttf.TrueTypeFont;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;
import org.tukaani.xz.LZMA2Options;
import org.tukaani.xz.XZInputStream;
import org.tukaani.xz.XZOutputStream;

class BundledFontManifestTest {

    private static final String MANIFEST = "/fonts/manifest.tsv";
    private static final int XZ_DICT_LIMIT_KIB = 17 * 1024;

    @Test
    void malformedManifestFsTypeFallsBackToUnknown() {
        assertEquals(0, PdfFontEmbedder.parseManifestRow("A.ttf\tA\t0").fsType());
        assertEquals(-1, PdfFontEmbedder.parseManifestRow("B.ttf\tB\tnot-a-number").fsType());
        assertEquals(-1, PdfFontEmbedder.parseManifestRow("D.ttf\tD").fsType());
        assertEquals(8, PdfFontEmbedder.parseManifestRow("C.ttf\tC\t8").fsType());
    }

    @Test
    void manifestSkipsBlankCommentAndIncompleteLines() {
        assertNull(PdfFontEmbedder.parseManifestRow(""));
        assertNull(PdfFontEmbedder.parseManifestRow("# resource\tname\tfsType"));
        assertNull(PdfFontEmbedder.parseManifestRow("OnlyOneColumn.ttf"));
        assertNull(PdfFontEmbedder.parseManifestRow(" \tName\t0"));
        assertEquals(new PdfFontEmbedder.ManifestRow("A.ttf.xz", "Arimo-Bold", 0),
                PdfFontEmbedder.parseManifestRow(" A.ttf.xz \t Arimo-Bold \t 0 "));
    }

    @Test
    void everyManifestRowMatchesItsFontProgram() throws Exception {
        List<Row> rows = manifestRows();
        assertTrue(rows.size() >= 20, "expected the bundled fallback pack, found " + rows.size());
        for (Row row : rows) {
            byte[] data = decompress(row.resource());
            TrueTypeFont font = new TTFParser().parseEmbedded(new ByteArrayInputStream(data));
            String parsedName = font.getName();
            if (parsedName == null) {
                // Droid Sans Fallback Full carries no PostScript name, so the
                // manifest records its family name.
                parsedName = font.getNaming().getFontFamily();
            }
            assertNotNull(parsedName, row.resource());
            assertEquals(normalize(row.postScriptName()), normalize(parsedName), row.resource());
            OS2WindowsMetricsTable os2 = font.getOS2Windows();
            assertNotNull(os2, row.resource());
            assertEquals(row.fsType(), os2.getFsType(), row.resource());
            assertTrue(font.getTableMap().containsKey("glyf")
                            || font.getTableMap().containsKey("CFF "),
                    row.resource() + " must carry an outline table");
            CmapTable cmap = font.getCmap();
            assertNotNull(cmap, row.resource());
        }
    }

    @Test
    void everyBundledFontDecodesWithinTheDocumentedDictionaryLimit() throws Exception {
        // Droid Sans Fallback Full is compressed with an 8 MiB LZMA2 dictionary
        // and every other face with 1 MiB. PdfFontEmbedder caps the decoder at
        // 17 MiB, so decoding the whole pack under that bound pins the claim.
        for (Row row : manifestRows()) {
            try (InputStream raw = open(row.resource());
                    XZInputStream xz = new XZInputStream(raw, XZ_DICT_LIMIT_KIB)) {
                assertTrue(xz.read() >= 0, row.resource() + " is empty");
            }
        }
    }

    @Test
    void bundledFaceLoadsTheWayEmbeddingDoes() throws Exception {
        byte[] program = PdfFontEmbedder.bundledProgram("DroidSansFallbackFull.ttf.xz");
        assertEquals(decompress("DroidSansFallbackFull.ttf.xz").length, program.length);
        TrueTypeFont font = new TTFParser().parseEmbedded(new ByteArrayInputStream(program));
        assertNotNull(font.getCmap(), "Droid Sans Fallback Full must carry a cmap");
    }

    @Test
    void bundledResourcesResolveOnTheDefaultClassPath() throws Exception {
        try (InputStream in = PdfFontEmbedder.openBundledResource(MANIFEST)) {
            assertNotNull(in, "the manifest must resolve through the default class path");
            assertTrue(new String(in.readAllBytes(), StandardCharsets.UTF_8).contains(
                    "DroidSansFallbackFull.ttf.xz"));
        }
        try (InputStream in = PdfFontEmbedder.openBundledResource("/fonts/LiberationSans-Regular.ttf.xz")) {
            assertNotNull(in, "a face must resolve through the default class path");
            assertEquals(0xFD, in.read(), "the face must start with the XZ magic byte");
        }
    }

    @Test
    void lookupFallsBackToTheContextClassLoader(@TempDir Path temp) throws Exception {
        Path fonts = Files.createDirectories(temp.resolve("fonts"));
        Files.writeString(fonts.resolve("probe.tsv"), "probe");
        try (URLClassLoader loader = new URLClassLoader(
                new URL[] {temp.toUri().toURL()}, ClassLoader.getPlatformClassLoader())) {
            ClassLoader previous = Thread.currentThread().getContextClassLoader();
            Thread.currentThread().setContextClassLoader(loader);
            try (InputStream in = PdfFontEmbedder.openBundledResource("/fonts/probe.tsv")) {
                assertNotNull(in, "the context class loader must be searched");
                assertEquals("probe", new String(in.readAllBytes(), StandardCharsets.UTF_8));
            } finally {
                Thread.currentThread().setContextClassLoader(previous);
            }
        }
    }

    @Test
    void cachedFaceUsesTheLoaderThatIndexedIt(@TempDir Path tempDir) throws Exception {
        byte[] payload = "preferred-loader-font".getBytes(StandardCharsets.US_ASCII);
        ByteArrayOutputStream compressed = new ByteArrayOutputStream();
        try (XZOutputStream xz = new XZOutputStream(compressed, new LZMA2Options())) {
            xz.write(payload);
        }
        Path fonts = Files.createDirectories(tempDir.resolve("fonts"));
        Files.write(fonts.resolve("preferred.ttf.xz"), compressed.toByteArray());

        try (URLClassLoader loader = new URLClassLoader(
                new URL[] {tempDir.toUri().toURL()}, ClassLoader.getPlatformClassLoader())) {
            PdfFontEmbedder.Face face = new PdfFontEmbedder.Face(
                    null, "/fonts/preferred.ttf.xz", -1, 0, 0, true, 0,
                    new WeakReference<>(loader));
            ClassLoader previous = Thread.currentThread().getContextClassLoader();
            Thread.currentThread().setContextClassLoader(ClassLoader.getSystemClassLoader());
            try {
                assertArrayEquals(payload, PdfFontEmbedder.bundledProgram(face),
                        "a cached face must stay readable through the loader that supplied it");
            } finally {
                Thread.currentThread().setContextClassLoader(previous);
            }
        }
    }

    @Test
    void lookupResolvesTheFontsThroughAClassLoaderThatOwnsThem() throws Exception {
        URL manifest = ClassLoader.getSystemClassLoader().getResource(MANIFEST.substring(1));
        assertNotNull(manifest, "the font pack must be on the test runtime class path");
        String location = manifest.toExternalForm();
        String suffix = MANIFEST.substring(1);
        URL root = URI.create(location.substring(0, location.length() - suffix.length())).toURL();
        try (URLClassLoader loader = new URLClassLoader(
                new URL[] {root}, ClassLoader.getPlatformClassLoader())) {
            assertNotNull(loader.getResource(suffix), "the isolated loader must own the pack");
            ClassLoader previous = Thread.currentThread().getContextClassLoader();
            Thread.currentThread().setContextClassLoader(loader);
            try (InputStream in = PdfFontEmbedder.openBundledResource(MANIFEST)) {
                assertNotNull(in, "the helper must resolve through a loader that has the fonts");
            } finally {
                Thread.currentThread().setContextClassLoader(previous);
            }
        }
    }

    @Test
    void lookupResolvesTheFontsFromAModuleLayer() throws Exception {
        URL manifest = ClassLoader.getSystemClassLoader().getResource(MANIFEST.substring(1));
        assertNotNull(manifest);
        assumeTrue("jar".equals(manifest.getProtocol()), "the fonts module must be a jar");
        String packed = manifest.toExternalForm();
        Path jar = Path.of(URI.create(packed.substring(4, packed.indexOf("!/"))));
        Configuration configuration = ModuleLayer.boot().configuration().resolve(
                ModuleFinder.of(jar), ModuleFinder.of(), Set.of("stirling.software.jpdfium.fonts"));
        ModuleLayer layer = ModuleLayer.boot().defineModulesWithOneLoader(
                configuration, ClassLoader.getPlatformClassLoader());
        ClassLoader loader = layer.findLoader("stirling.software.jpdfium.fonts");
        assertNotNull(loader, "the fonts module must define a class loader");
        ClassLoader previous = Thread.currentThread().getContextClassLoader();
        Thread.currentThread().setContextClassLoader(loader);
        try (InputStream in = PdfFontEmbedder.openBundledResource(MANIFEST)) {
            assertNotNull(in, "the helper must resolve through a module path loader");
        } finally {
            Thread.currentThread().setContextClassLoader(previous);
        }
    }

    private static List<Row> manifestRows() throws IOException {
        List<Row> rows = new ArrayList<>();
        try (InputStream in = PdfFontEmbedder.openBundledResource(MANIFEST)) {
            assertNotNull(in, "fonts/manifest.tsv must be on the test class path");
            String text = new String(in.readAllBytes(), StandardCharsets.UTF_8);
            for (String line : text.lines().toList()) {
                if (line.isBlank() || (!line.isEmpty() && line.charAt(0) == '#')) continue;
                String[] columns = line.split("\t", 3);
                assertEquals(3, columns.length, line);
                rows.add(new Row(
                        columns[0].trim(),
                        columns[1].trim(),
                        Integer.parseInt(columns[2].trim())));
            }
        }
        return rows;
    }

    private static InputStream open(String resource) {
        InputStream in = PdfFontEmbedder.openBundledResource("/fonts/" + resource);
        assertNotNull(in, resource + " must be on the class path");
        return in;
    }

    private static byte[] decompress(String resource) throws IOException {
        try (InputStream raw = open(resource);
                XZInputStream xz = new XZInputStream(raw, XZ_DICT_LIMIT_KIB)) {
            return xz.readAllBytes();
        }
    }

    private static String normalize(String name) {
        return name.replaceAll("[^A-Za-z0-9]", "").toLowerCase(Locale.ROOT);
    }

    private record Row(String resource, String postScriptName, int fsType) {}
}
