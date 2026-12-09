package stirling.software.jpdfium.panama;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.function.LongSupplier;

import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.exception.JPDFiumException;

import static java.lang.foreign.ValueLayout.ADDRESS;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_LONG;

/**
 * FFM bindings for XMP metadata and /Info dictionary redaction (pugixml + qpdf).
 */
public final class XmpLib {

    static { NativeLoader.ensureLoaded(); }

    private XmpLib() {}

    /**
     * Legacy handle-only entry point retained for binary compatibility. It
     * cannot observe Java-side edits, so new callers should use the
     * PdfDocument overload below.
     */
    @Deprecated
    public static int redactPatterns(long doc, String[] patterns) {
        return redactPatterns(doc, patterns, null);
    }

    public static int redactPatterns(PdfDocument document, String[] patterns) {
        int redacted =
                redactPatterns(document.nativeHandle(), patterns, document::contentGeneration);
        if (redacted > 0) {
            // The native commit replaces the FPDF_DOCUMENT; invalidate the Java
            // cached raw handle before the next metadata/page operation.
            document.refreshRawHandle();
        }
        return redacted;
    }

    private static int redactPatterns(long doc, String[] patterns, LongSupplier generation) {
        if (patterns == null || patterns.length == 0) return 0;
        long expectedGeneration = generation == null ? -1 : generation.getAsLong();
        try (Arena a = Arena.ofConfined()) {
            MemorySegment ptrs = a.allocate(ADDRESS, patterns.length);
            for (int i = 0; i < patterns.length; i++) {
                if (patterns[i] == null || patterns[i].indexOf('\0') >= 0) {
                    throw new IllegalArgumentException(
                            "XMP patterns must be non-null and must not contain NUL");
                }
                ptrs.setAtIndex(ADDRESS, i, a.allocateFrom(patterns[i]));
            }
            MemorySegment countSeg = a.allocate(JAVA_INT);
            MemorySegment revisionSeg = a.allocate(JAVA_LONG);
            MemorySegment snapshotOut = a.allocate(ADDRESS);
            PdfiumRuntime.execute(() -> {
                JpdfiumLib.check(JpdfiumH.jpdfium_xmp_redact_snapshot(doc, snapshotOut, revisionSeg),
                        "xmpRedactSnapshot");
                return null;
            });
            MemorySegment snapshot = snapshotOut.get(ADDRESS, 0);
            if (snapshot.address() == 0) {
                throw new IllegalStateException("XMP snapshot path was not returned");
            }
            String snapshotPath = snapshot.reinterpret(4096).getString(0);
            long revision = revisionSeg.get(JAVA_LONG, 0);
            try {
                // qpdf/pugixml work does not touch PDFium. Run it after the
                // snapshot call has released the execution domain; the commit
                // below re-enters the domain only to publish the candidate.
                MemorySegment candidateOut = a.allocate(ADDRESS);
                JpdfiumLib.check(JpdfiumH.jpdfium_xmp_redact_file(
                                snapshot, ptrs, patterns.length, candidateOut, countSeg),
                        "xmpRedactFile");
                int fields = countSeg.get(JAVA_INT, 0);
                MemorySegment candidate = candidateOut.get(ADDRESS, 0);
                if (candidate.address() == 0) return fields;
                String candidatePath = candidate.reinterpret(4096).getString(0);
                boolean committed = false;
                try {
                    if (generation != null && generation.getAsLong() != expectedGeneration) {
                        throw new JPDFiumException(
                                "document changed during XMP redaction; candidate discarded");
                    }
                    PdfiumRuntime.execute(() -> {
                        JpdfiumLib.check(
                                JpdfiumH.jpdfium_xmp_redact_commit(doc, candidate, revision, countSeg),
                                "xmpRedactCommit");
                        return null;
                    });
                    committed = true;
                    return countSeg.get(JAVA_INT, 0);
                } finally {
                    JpdfiumH.jpdfium_free_string(candidate);
                    if (!committed) {
                        try {
                            Files.deleteIfExists(Path.of(candidatePath));
                        } catch (IOException | RuntimeException ignored) {
                            // Native commit also removes a rejected candidate.
                        }
                    }
                }
            } finally {
                JpdfiumH.jpdfium_free_string(snapshot);
                try {
                    Files.deleteIfExists(Path.of(snapshotPath));
                } catch (IOException | RuntimeException ignored) {
                    // Best-effort cleanup of the native snapshot.
                }
            }
        }
    }

    public static void metadataStrip(long doc, String[] keys) {
        if (keys == null || keys.length == 0) return;
        try (Arena a = Arena.ofConfined()) {
            MemorySegment ptrs = a.allocate(ADDRESS, keys.length);
            for (int i = 0; i < keys.length; i++) {
                ptrs.setAtIndex(ADDRESS, i, a.allocateFrom(keys[i]));
            }
            PdfiumRuntime.execute(() -> {
                JpdfiumLib.check(JpdfiumH.jpdfium_metadata_strip(doc, ptrs, keys.length), "metadataStrip");
            });
        }
    }

    public static void metadataStripAll(long doc) {
        PdfiumRuntime.execute(() -> {
            JpdfiumLib.check(JpdfiumH.jpdfium_metadata_strip_all(doc), "metadataStripAll");
        });
    }
}
