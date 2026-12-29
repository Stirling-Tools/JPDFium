package stirling.software.jpdfium;

import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;
import org.junit.jupiter.api.Timeout;
import org.junit.jupiter.api.condition.EnabledOnOs;
import org.junit.jupiter.api.condition.OS;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.model.SaveOptions;
import stirling.software.jpdfium.panama.BridgeAlloc;
import stirling.software.jpdfium.panama.JpdfiumLib;
import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.panama.OutputTransaction;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Stream;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.nio.channels.WritableByteChannel;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;
import java.nio.file.attribute.BasicFileAttributes;
import java.nio.file.attribute.PosixFilePermissions;
import java.util.Set;
import java.util.stream.Collectors;
import java.util.concurrent.Callable;
import java.util.concurrent.CyclicBarrier;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.fail;
import static org.junit.jupiter.api.Assumptions.abort;
import static org.junit.jupiter.api.Assertions.assertNotEquals;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

/**
 * Transactional file saves and bounded-memory channel spooling.
 */
class SaveTransportTest {

    private static byte[] pdfBytes() throws IOException {
        return TestResources.read(SaveTransportTest.class, "/pdfs/general/minimal.pdf");
    }

    @Test
    void saveToPathRoundTrips() throws Exception {
        Path dest = Files.createTempFile("jpdfium-save-", ".pdf");
        Files.deleteIfExists(dest);
        try {
            try (PdfDocument doc = PdfDocument.open(pdfBytes())) {
                doc.saveTo(dest);
            }
            assertTrue(Files.size(dest) > 0, "staged save must publish a non-empty file");
            try (PdfDocument reopened = PdfDocument.open(dest)) {
                assertEquals(3, reopened.pageCount());
            }
        } finally {
            Files.deleteIfExists(dest);
        }
    }

    @Test
    void failedSaveLeavesDestinationUntouched() throws Exception {
        Path dest = Files.createTempFile("jpdfium-save-keep-", ".pdf");
        byte[] sentinel = "%PDF-1.4 sentinel\n".getBytes(StandardCharsets.US_ASCII);
        Files.write(dest, sentinel);
        try {
            try (PdfDocument doc = PdfDocument.open(pdfBytes())) {
                assertThrows(JPDFiumException.class,
                        () -> doc.saveTo(dest, SaveOptions.maxOutputBytes(10)));
            }
            assertArrayEquals(sentinel, Files.readAllBytes(dest),
                    "failed save must leave destination bytes unchanged");
        } finally {
            Files.deleteIfExists(dest);
        }
    }

    @Test
    void saveToChannelMatchesSaveBytes() throws Exception {
        byte[] expected;
        try (PdfDocument doc = PdfDocument.open(pdfBytes())) {
            expected = doc.saveBytes();
        }
        ByteArrayOutputStream baos = new ByteArrayOutputStream();
        try (PdfDocument doc = PdfDocument.open(pdfBytes())) {
            doc.saveTo(baos);
        }
        byte[] viaChannel = baos.toByteArray();
        assertTrue(viaChannel.length > 0);
        // Byte-identical: both paths serialize the same untouched document, so
        // equal length alone would let a corrupt payload of the same size pass.
        // PDFium regenerates the trailer /ID on every save; mask the pair,
        // spacing-agnostic. Everything else must be byte-identical.
        assertEquals(maskDocumentId(expected), maskDocumentId(viaChannel),
                "channel spool must carry the same bytes as saveBytes for minimal.pdf");
    }

    @Test
    void saveToTempFileIsOwnedByCaller() throws Exception {
        Path tmp;
        try (PdfDocument doc = PdfDocument.open(pdfBytes())) {
            tmp = doc.saveToTempFile();
        }
        try {
            assertTrue(Files.size(tmp) > 0);
            try (PdfDocument reopened = PdfDocument.open(tmp)) {
                assertEquals(3, reopened.pageCount());
            }
        } finally {
            Files.deleteIfExists(tmp);
        }
    }

    @Test
    @Timeout(60)
    void throwingChannelStillCleansTemp() throws Exception {
        // The SAVE_OUTPUT accounting below cannot observe the temp file: the
        // channel path never allocates that tag, so it passes even with the
        // cleanup deleted. Compare the temp directory instead.
        Path tmpdir = Path.of(System.getProperty("java.io.tmpdir"));
        Set<String> before = stagingNames(tmpdir);
        long liveBefore = BridgeAlloc.liveBytes(BridgeAlloc.Tag.SAVE_OUTPUT);
        WritableByteChannel failing = new WritableByteChannel() {  // NOPMD - failing test channel is in-memory
            private boolean open = true;

            @Override
            public int write(ByteBuffer src) throws IOException {
                throw new IOException("boom");
            }

            @Override
            public boolean isOpen() {
                return open;
            }

            @Override
            public void close() {
                open = false;
            }
        };
        try (PdfDocument doc = PdfDocument.open(pdfBytes())) {
            assertThrows(IOException.class, () -> doc.saveTo(failing));
        }
        assertEquals(liveBefore, BridgeAlloc.liveBytes(BridgeAlloc.Tag.SAVE_OUTPUT),
                "channel spool must not leak SAVE_OUTPUT accounting");
        Set<String> leaked = stagingNames(tmpdir);
        leaked.removeAll(before);
        assertTrue(leaked.isEmpty(), "failed channel save left staging files: " + leaked);
    }

    private static Set<String> stagingNames(Path tmpdir) throws IOException {
        try (var paths = Files.list(tmpdir)) {
            return paths.map(p -> p.getFileName().toString())
                    .filter(n -> n.startsWith("jpdfium-save-") && n.endsWith(".pdf"))
                    .collect(Collectors.toSet());
        }
    }

    private static String posixMode(Path p) throws IOException {
        return PosixFilePermissions.toString(Files.getPosixFilePermissions(p));
    }

    @Test
    @EnabledOnOs({OS.LINUX, OS.MAC})
    void newDestinationGetsTheSameModeAsADirectWrite() throws Exception {
        Path dir = Files.createTempDirectory("pub-perm");
        try {
            // Reference: what a plain Files.write produces with this umask.
            Path reference = dir.resolve("reference.bin");
            Files.write(reference, new byte[]{1, 2, 3});

            Path dest = dir.resolve("published.pdf");
            try (OutputTransaction tx = OutputTransaction.begin(dest)) {
                Files.write(tx.staging(), new byte[]{1, 2, 3, 4});
                tx.publish(null);
            }
            assertEquals(posixMode(reference), posixMode(dest),
                    "a new destination must get the same mode a direct write would produce");
        } finally {
            try (var entries = Files.newDirectoryStream(dir)) {
                for (Path p : entries) Files.deleteIfExists(p);
            }
            Files.deleteIfExists(dir);
        }
    }

    @Test
    @EnabledOnOs({OS.LINUX, OS.MAC})
    void existingDestinationKeepsItsMode() throws Exception {
        Path dir = Files.createTempDirectory("pub-perm2");
        try {
            Path dest = dir.resolve("existing.pdf");
            Files.createFile(dest);
            Files.setPosixFilePermissions(dest,
                    PosixFilePermissions.fromString("rw-rw-rw-"));
            assertEquals("rw-rw-rw-", posixMode(dest));

            try (OutputTransaction tx = OutputTransaction.begin(dest)) {
                Files.write(tx.staging(), new byte[]{9, 9, 9});
                tx.publish(null);
            }
            assertEquals("rw-rw-rw-", posixMode(dest),
                    "replacing a file must not silently change its permissions");
        } finally {
            try (var entries = Files.newDirectoryStream(dir)) {
                for (Path p : entries) Files.deleteIfExists(p);
            }
            Files.deleteIfExists(dir);
        }
    }

    @Test
    @EnabledOnOs({OS.LINUX, OS.MAC})
    void symlinkedDestinationIsFollowedNotReplaced() throws Exception {
        Path dir = Files.createTempDirectory("pub-perm3");
        Path real = dir.resolve("real.pdf");
        Path link = dir.resolve("link.pdf");
        try {
            Files.write(real, new byte[]{7, 7});
            try {
                Files.createSymbolicLink(link, real);
            } catch (UnsupportedOperationException | IOException e) {
                abort("no symlink support on this host: " + e);
            }
            try (OutputTransaction tx = OutputTransaction.begin(link)) {
                Files.write(tx.staging(), new byte[]{8, 8, 8, 8});
                tx.publish(null);
            }
            assertTrue(Files.isSymbolicLink(link), "the link must survive publication");
            assertEquals(4, Files.size(real), "the symlink target must receive the output");
        } finally {
            if (Files.isSymbolicLink(link)) Files.delete(link);
            try (var entries = Files.newDirectoryStream(dir)) {
                for (Path p : entries) Files.deleteIfExists(p);
            }
            Files.deleteIfExists(dir);
        }
    }

    @Test
    void saveOptionsValidation() {
        assertThrows(IllegalArgumentException.class, () -> SaveOptions.builder().maxOutputBytes(-1));
        assertEquals(0, SaveOptions.fast().maxOutputBytes());
        assertTrue(SaveOptions.validated().verifyReopen());
        assertEquals(1234, SaveOptions.maxOutputBytes(1234).maxOutputBytes());
    }

    /**
     * Concurrent saves to one destination must not share a staging file, and a
     * save must never leave staging debris next to the destination.
     *
     * <p>The workers rendezvous on a barrier first: without it the saves can
     * serialise and the shared-staging bug would go unexercised.
     */
    @Test
    void concurrentSavesShareNoStagingFile(@TempDir Path dir) throws Exception {
        Path dest = dir.resolve("out.pdf");
        int threads = 8;
        CyclicBarrier startLine = new CyclicBarrier(threads);
        AtomicInteger inFlight = new AtomicInteger();
        AtomicInteger peakInFlight = new AtomicInteger();
        ExecutorService pool = Executors.newFixedThreadPool(threads);
        try {
            List<Callable<Void>> jobs = new ArrayList<>();
            for (int i = 0; i < 2 * threads; i++) {
                jobs.add(() -> {
                    startLine.await();
                    int now = inFlight.incrementAndGet();
                    peakInFlight.accumulateAndGet(now, Math::max);
                    try {
                        try (PdfDocument d = PdfDocument.open(pdfBytes())) {
                            d.saveTo(dest);
                        }
                    } finally {
                        inFlight.decrementAndGet();
                    }
                    return null;
                });
            }
            for (Future<Void> f : pool.invokeAll(jobs)) {
                f.get();
            }
        } finally {
            pool.shutdownNow();
        }
        assertTrue(peakInFlight.get() >= 2,
                "saves must genuinely overlap for this test to mean anything");
        // A shared staging file would publish another save's fragment.
        try (PdfDocument d = PdfDocument.open(dest)) {
            assertTrue(d.pageCount() > 0, "published file must be a complete PDF");
        }
        try (var files = Files.list(dir)) {
            List<String> strays =
                    files.map(p -> p.getFileName().toString()).filter(n -> n.contains("jpdfium-save")).toList();
            assertTrue(strays.isEmpty(), "staging leftovers: " + strays);
        }
    }

    @Test
    void stagingIsCreatedBesideTheResolvedTarget() throws Exception {
        Path linkDir = Files.createTempDirectory("stage-link");
        Path realDir = Files.createTempDirectory("stage-real");
        Path link = linkDir.resolve("alias.pdf");
        Path real = realDir.resolve("target.pdf");
        try {
            try {
                Files.createSymbolicLink(link, real);
            } catch (UnsupportedOperationException | IOException e) {
                abort("no symlink support on this host: " + e);
                return;
            }
            Path realDirResolved = realDir.toRealPath();
            try (OutputTransaction tx = OutputTransaction.begin(link)) {
                assertEquals(realDirResolved, tx.staging().getParent().toRealPath(),
                        "staging must be created in the resolved target's directory");
                assertEquals(realDirResolved, tx.destination().getParent().toRealPath(),
                        "the transaction must target the resolved path, not the link");
                Files.write(tx.staging(), new byte[]{1, 2, 3});
                tx.publish(null);
            }
            assertEquals(3, Files.size(real), "the resolved target must receive the output");
            assertTrue(Files.isSymbolicLink(link), "the link must survive publication");
            try (Stream<Path> stray = Files.list(realDir)) {
                assertEquals(0,
                        stray.filter(p -> p.getFileName().toString().contains("jpdfium-save")).count(),
                        "successful publish must leave no staging file");
            }
        } finally {
            try (var entries = Files.newDirectoryStream(linkDir)) {
                for (Path p : entries) Files.deleteIfExists(p);
            }
            try (var entries = Files.newDirectoryStream(realDir)) {
                for (Path p : entries) Files.deleteIfExists(p);
            }
            Files.deleteIfExists(linkDir);
            Files.deleteIfExists(realDir);
        }
    }

    private static final Pattern DOCUMENT_ID =
            Pattern.compile("/ID\\s*\\[\\s*<[0-9A-Fa-f]{32}>\\s*<[0-9A-Fa-f]{32}>\\s*\\]");

    private static String maskDocumentId(byte[] pdf) {
        String text = new String(pdf, StandardCharsets.ISO_8859_1);
        Matcher m = DOCUMENT_ID.matcher(text);
        if (m.find()) {
            return m.replaceAll("/ID[<id><id>]");
        }
        // Stub-bridge saves preserve input bytes and may carry no /ID at
        // all; a present but malformed /ID is a broken trailer, not a mask.
        assertFalse(text.contains("/ID"), "malformed trailer /ID");
        return text;
    }

    @Test
    @Timeout(30)
    @EnabledOnOs({OS.LINUX, OS.MAC})
    void directStagingFailureRollsBackNativeFileAndFifoDoesNotBlock(@TempDir Path dir)
            throws Exception {
        assumeTrue(NativeRuntime.isFull(), "native rollback requires real PDFium bridge");
        Path staging = Files.createTempFile(dir, "jpdfium-save-", ".pdf");
        Files.setPosixFilePermissions(staging, PosixFilePermissions.fromString("rw-------"));
        Path ordinary = Files.createFile(dir.resolve("ordinary-empty.pdf"));
        Files.setPosixFilePermissions(ordinary, PosixFilePermissions.fromString("rw-------"));
        try (PdfDocument doc = PdfDocument.open(pdfBytes())) {
            // Invoke docSaveNative directly on the empty 0600 staging file with a small
            // budget so PDFium writes initial bytes and then fails, proving native
            // ftruncate rolls the exact inode back to 0 bytes.
            JPDFiumException ex = assertThrows(JPDFiumException.class,
                    () -> JpdfiumLib.docSaveNative(
                            doc.nativeHandle(), staging.toAbsolutePath().toString(), 64));
            assertEquals(JpdfiumLib.ERR_TOO_LARGE, ex.nativeCode());
            assertEquals(0L, Files.size(staging),
                    "failed direct save into empty 0600 staging file must truncate it back to 0");

            // Public publication: an ordinary empty 0600 file must succeed
            // cleanly through the transaction's staging file.
            doc.save(ordinary);
            assertTrue(Files.size(ordinary) > 0L);

            // Exact-path native save on an ordinary filename must reject the
            // private-staging fast path and fall back to sibling staging.
            Path nativeOrdinary = Files.createFile(dir.resolve("ordinary-native-empty.pdf"));
            Files.setPosixFilePermissions(nativeOrdinary, PosixFilePermissions.fromString("rw-------"));
            Object beforeKey =
                    Files.readAttributes(nativeOrdinary, BasicFileAttributes.class).fileKey();
            assertNotNull(beforeKey, "POSIX fileKey must be available");
            JpdfiumLib.docSaveNative(
                    doc.nativeHandle(), nativeOrdinary.toAbsolutePath().toString(), 0);
            Object afterKey =
                    Files.readAttributes(nativeOrdinary, BasicFileAttributes.class).fileKey();
            assertNotEquals(beforeKey, afterKey,
                    "native save must replace ordinary filenames via sibling staging rather than"
                            + " writing in place");
            assertTrue(Files.isRegularFile(nativeOrdinary) && Files.size(nativeOrdinary) > 0L,
                    "native save must route ordinary filenames through sibling staging");

            // Readerless FIFO named with staging prefix must not block open() in
            // docSaveNative; the native save rejects it and replaces it atomically.
            Path fifo = dir.resolve("jpdfium-save-fifo.pdf");
            Process mkfifo = new ProcessBuilder("mkfifo", "-m", "0600", fifo.toString())
                    .redirectErrorStream(true)
                    .start();
            int mkfifoExit = mkfifo.waitFor();
            String mkfifoOutput =
                    new String(mkfifo.getInputStream().readAllBytes(), StandardCharsets.UTF_8);
            assertEquals(0, mkfifoExit, "mkfifo failed: " + mkfifoOutput);
            assertTrue(Files.exists(fifo), "mkfifo must create the FIFO");
            assertFalse(Files.isRegularFile(fifo), "mkfifo must create a FIFO, not a regular file");

            Path fifoInput = dir.resolve("fifo-input.pdf");
            Files.write(fifoInput, pdfBytes());
            Path childLog = dir.resolve("fifo-child.log");
            List<String> command = new ArrayList<>();
            command.add(Path.of(System.getProperty("java.home"), "bin", "java").toString());
            command.add("--enable-native-access=ALL-UNNAMED");
            for (String name : System.getProperties().stringPropertyNames()) {
                if (name.startsWith("jpdfium.")) {
                    command.add("-D" + name + "=" + System.getProperty(name));
                }
            }
            String libraryPath = System.getProperty("java.library.path");
            if (libraryPath != null && !libraryPath.isEmpty()) {
                command.add("-Djava.library.path=" + libraryPath);
            }
            command.add("-cp");
            command.add(System.getProperty("java.class.path"));
            command.add(FifoSaveChild.class.getName());
            command.add(fifoInput.toAbsolutePath().toString());
            command.add(fifo.toAbsolutePath().toString());
            Process child = new ProcessBuilder(command)
                    .redirectErrorStream(true)
                    .redirectOutput(childLog.toFile())
                    .start();
            boolean finished = child.waitFor(15, TimeUnit.SECONDS);
            if (!finished) {
                child.destroyForcibly();
                child.waitFor(5, TimeUnit.SECONDS);
                fail("docSaveNative blocked on readerless FIFO beyond 15s: "
                        + Files.readString(childLog, StandardCharsets.UTF_8));
            }
            assertEquals(0, child.exitValue(),
                    "FIFO native save child failed: "
                            + Files.readString(childLog, StandardCharsets.UTF_8));
            assertTrue(Files.isRegularFile(fifo) && Files.size(fifo) > 0L,
                    "native save must reject FIFO via O_NONBLOCK and replace it atomically");
        }
    }

    @SuppressWarnings("PMD.PublicMemberInNonPublicType") // Child JVM entry point requires public main.
    public static final class FifoSaveChild {
        private FifoSaveChild() {}

        public static void main(String[] args) throws Exception {
            try (PdfDocument doc = PdfDocument.open(Path.of(args[0]))) {
                JpdfiumLib.docSaveNative(doc.nativeHandle(), args[1], 0);
            }
        }
    }
}
