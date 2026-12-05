package stirling.software.jpdfium.doc;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.io.ByteArrayInputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;

import org.apache.fontbox.ttf.CmapTable;
import org.apache.fontbox.ttf.OS2WindowsMetricsTable;
import org.apache.fontbox.ttf.TrueTypeFont;
import org.apache.fontbox.ttf.TTFParser;
import org.junit.jupiter.api.Test;
import org.tukaani.xz.XZInputStream;

class BundledFontManifestTest {

    @Test
    void malformedManifestFsTypeFallsBackToUnknown() {
        Map<String, PdfFontEmbedder.Face> index = PdfFontEmbedder.parseBundledManifest(
                "A.ttf\tA\t0\nB.ttf\tB\tnot-a-number\nC.ttf\tC\t8\n");
        assertEquals(0, index.get("a").fsType());
        assertEquals(-1, index.get("b").fsType());
        assertEquals(8, index.get("c").fsType());
    }

    @Test
    void everyManifestRowMatchesItsFontProgram() throws Exception {
        Path root = Path.of("src/main/resources/fonts");
        List<String> rows = Files.readAllLines(root.resolve("manifest.tsv"));
        Set<String> resources = new HashSet<>();
        int count = 0;
        for (String row : rows) {
            if (row.isBlank() || row.startsWith("#")) continue;
            String[] columns = row.split("\t", 3);
            assertEquals(3, columns.length, row);
            String resource = columns[0].trim();
            String postScriptName = columns[1].trim();
            int expectedFsType = Integer.parseInt(columns[2].trim());
            resources.add(resource);

            byte[] data;
            try (XZInputStream xz = new XZInputStream(
                    Files.newInputStream(root.resolve(resource)), 17 * 1024)) {
                data = xz.readAllBytes();
            }
            TrueTypeFont font = new TTFParser().parseEmbedded(new ByteArrayInputStream(data));
            assertNotNull(font.getName(), resource);
            assertEquals(postScriptName, font.getName(), resource);
            OS2WindowsMetricsTable os2 = font.getOS2Windows();
            assertNotNull(os2, resource);
            assertEquals(expectedFsType, os2.getFsType(), resource);
            assertTrue(font.getTableMap().containsKey("glyf")
                            || font.getTableMap().containsKey("CFF "),
                    resource + " must carry an outline table");
            CmapTable cmap = font.getCmap();
            assertNotNull(cmap, resource);
            count++;
        }
        assertTrue(count >= 20, "expected the bundled fallback pack, found " + count);

        try (var files = Files.list(root)) {
            for (Path file : files.toList()) {
                String name = Objects.requireNonNull(file.getFileName()).toString();
                if (name.endsWith(".xz")) {
                    assertTrue(resources.contains(name), name + " is not listed in manifest.tsv");
                }
            }
        }
    }

    @Test
    void everyBundledFontDecodesWithinTheDocumentedDictionaryLimit() throws Exception {
        // NOTICE.txt documents Noto Sans SC as a 16 MiB dictionary and the
        // other faces as 1 MiB. PdfFontEmbedder caps decoder memory at 17 MiB,
        // so decoding every resource under that same bound pins the claim: no
        // future re-compression may silently raise the pack's memory floor.
        Path root = Path.of("src/main/resources/fonts");
        try (var files = Files.list(root)) {
            List<Path> archives = files.toList().stream()
                    .filter(f -> f.getFileName().toString().endsWith(".xz"))
                    .sorted()
                    .toList();
            assertTrue(archives.size() >= 20, "expected the bundled fallback pack, found " + archives.size());
            for (Path archive : archives) {
                try (XZInputStream xz = new XZInputStream(
                        Files.newInputStream(archive), 17 * 1024)) {
                    assertTrue(xz.read() >= 0, archive + " is empty");
                }
            }
        }
    }
}
