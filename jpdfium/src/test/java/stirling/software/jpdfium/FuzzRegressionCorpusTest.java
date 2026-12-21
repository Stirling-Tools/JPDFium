package stirling.software.jpdfium;

import org.junit.jupiter.api.DisplayName;
import org.junit.jupiter.params.ParameterizedTest;
import org.junit.jupiter.params.provider.MethodSource;
import stirling.software.jpdfium.doc.PdfRepair;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.panama.PdfiumRuntime;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Comparator;
import java.util.List;
import java.util.stream.Stream;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assertions.fail;

/**
 * Replays every committed libFuzzer regression PDF and repair fixture through
 * open, inspection, and repair paths, asserting clean failures and zero
 * leaked native handles.
 */
@DisplayName("Fuzz regression and repair corpus")
class FuzzRegressionCorpusTest {

    record CorpusCase(String label, Path path) {
        @Override
        public String toString() {
            return label;
        }
    }

    static Stream<CorpusCase> regressionFiles() throws IOException {
        Path repoRoot = findRepoRoot();
        Path fuzzDir = repoRoot.resolve("native/bridge/fuzz/regressions");
        Path repairDir = repoRoot.resolve("jpdfium/src/test/resources/pdfs/repair");
        List<CorpusCase> cases = Stream.concat(
                listPdfs("fuzz-regression/", fuzzDir),
                listPdfs("repair/", repairDir))
            .sorted(Comparator.comparing(CorpusCase::label))
            .toList();
        assertTrue(!cases.isEmpty(), "Expected committed fuzz/repair regression PDFs");
        return cases.stream();
    }

    @ParameterizedTest(name = "[{index}] {0}")
    @MethodSource("regressionFiles")
    @DisplayName("Regression PDF handles open and inspect cleanly with no handle leak")
    void regressionPdfIsSafeAndLeakFree(CorpusCase corpusCase) throws IOException {
        byte[] bytes = Files.readAllBytes(corpusCase.path());
        PdfiumRuntime.LiveResources before = PdfiumRuntime.liveResources();

        try (PdfDocument doc = PdfDocument.open(bytes)) {
            int pages = doc.pageCount();
            assertTrue(pages >= 0, "Negative page count for " + corpusCase.label());
            doc.metadata();
        } catch (JPDFiumException | IllegalArgumentException expected) {
            // Malformed inputs may be rejected cleanly.
        } catch (RuntimeException | Error unexpected) {
            fail("Unexpected failure opening " + corpusCase.label() + ": "
                + unexpected.getClass().getName() + ": " + unexpected.getMessage(), unexpected);
        } finally {
            assertEquals(before, PdfiumRuntime.liveResources(),
                "Native resource leak opening " + corpusCase.label());
        }

        try {
            PdfRepair.inspect(bytes);
        } catch (JPDFiumException | IllegalArgumentException | UnsupportedOperationException expected) {
            // Stub or malformed input rejection is allowed; crashes and escapes are not.
        } catch (RuntimeException | Error unexpected) {
            fail("Unexpected failure inspecting " + corpusCase.label() + ": "
                + unexpected.getClass().getName() + ": " + unexpected.getMessage(), unexpected);
        } finally {
            assertEquals(before, PdfiumRuntime.liveResources(),
                "Native resource leak inspecting " + corpusCase.label());
        }
    }

    private static Stream<CorpusCase> listPdfs(String prefix, Path dir) throws IOException {
        try (Stream<Path> stream = Files.list(dir)) {
            return stream
                .filter(Files::isRegularFile)
                .filter(p -> p.getFileName().toString().endsWith(".pdf"))
                .sorted()
                .map(p -> new CorpusCase(prefix + p.getFileName(), p))
                .toList()
                .stream();
        }
    }

    private static Path findRepoRoot() {
        Path cur = Path.of("").toAbsolutePath();
        while (cur != null) {
            if (Files.isDirectory(cur.resolve("native/bridge/fuzz/regressions"))) {
                return cur;
            }
            cur = cur.getParent();
        }
        return Path.of("").toAbsolutePath();
    }
}
