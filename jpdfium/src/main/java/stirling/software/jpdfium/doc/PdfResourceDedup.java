package stirling.software.jpdfium.doc;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HexFormat;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.panama.ImageObjBindings;
import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.panama.PageEditBindings;

/**
 * Detect and report duplicate embedded resources (images) across pages.
 *
 * <p>Walks all pages, fingerprints image objects by their dimensions, raw stream
 * length, and raw image stream bytes (SHA-256), and groups duplicates.
 *
 * <pre>{@code
 * try (PdfDocument doc = PdfDocument.open(Path.of("large.pdf"))) {
 *     var report = PdfResourceDedup.analyze(doc);
 *     System.out.printf("Found %d duplicate groups (%d total duplicates)%n",
 *         report.groups().size(), report.totalDuplicates());
 * }
 * }</pre>
 */
public final class PdfResourceDedup {

    private PdfResourceDedup() {}

    private static final int FPDF_PAGEOBJ_IMAGE = 3;
    private static final long MAX_HASH_STREAM_BYTES = 32L * 1024 * 1024;
    private static final HexFormat HEX = HexFormat.of();

    /** An image resource identified by page and object index. */
    public record ImageRef(int pageIndex, int objectIndex, int widthPx, int heightPx) {}

    /** A group of duplicate image resources. */
    public record DuplicateGroup(String fingerprint, List<ImageRef> images) {
        public int count() {
            return images.size();
        }
    }

    /** Analysis result. */
    public record DedupReport(
            List<DuplicateGroup> groups,
            int totalImages,
            int uniqueImages,
            int totalDuplicates) {
        public String summary() {
            var sb = new StringBuilder();
            sb.append(
                    String.format(
                            "Resource Dedup Report: %d total images, %d unique, %d duplicates%n",
                            totalImages, uniqueImages, totalDuplicates));
            for (DuplicateGroup g : groups) {
                sb.append(
                        String.format(
                                "  Group [%s...]: %d duplicates%n",
                                g.fingerprint().substring(0, Math.min(12, g.fingerprint().length())),
                                g.count()));
                for (ImageRef ref : g.images()) {
                    sb.append(
                            String.format(
                                    "    page=%d, obj=%d, %dx%d px%n",
                                    ref.pageIndex(),
                                    ref.objectIndex(),
                                    ref.widthPx(),
                                    ref.heightPx()));
                }
            }
            return sb.toString();
        }
    }

    /**
     * Analyze the document for duplicate image resources.
     *
     * @param doc open PDF document
     * @return dedup report with duplicate groups
     */
    public static DedupReport analyze(PdfDocument doc) {
        Map<String, List<ImageRef>> fingerprints = new LinkedHashMap<>();
        int totalImages = 0;
        MessageDigest md = sha256();
        byte[] header = new byte[16];

        for (int p = 0; p < doc.pageCount(); p++) {
            try (PdfPage page = doc.page(p);
                    Arena arena = Arena.ofConfined()) {
                MemorySegment rawPage = page.rawHandleForRead();

                int objCount;
                try {
                    objCount = (int) PageEditBindings.FPDFPage_CountObjects.invokeExact(rawPage);
                } catch (Throwable t) {
                    NativeRuntime.rethrowFatal(t);
                    continue;
                }

                MemorySegment wBuf = arena.allocate(ValueLayout.JAVA_INT);
                MemorySegment hBuf = arena.allocate(ValueLayout.JAVA_INT);

                for (int i = 0; i < objCount; i++) {
                    MemorySegment obj;
                    try {
                        obj =
                                (MemorySegment)
                                        PageEditBindings.FPDFPage_GetObject.invokeExact(rawPage, i);
                    } catch (Throwable t) {
                        NativeRuntime.rethrowFatal(t);
                        continue;
                    }

                    int type;
                    try {
                        type = (int) PageEditBindings.FPDFPageObj_GetType.invokeExact(obj);
                    } catch (Throwable t) {
                        NativeRuntime.rethrowFatal(t);
                        continue;
                    }

                    if (type != FPDF_PAGEOBJ_IMAGE) {
                        continue;
                    }
                    totalImages++;

                    int w = 0;
                    int h = 0;
                    boolean hasSize = false;
                    try {
                        int ok =
                                (int)
                                        ImageObjBindings.FPDFImageObj_GetImagePixelSize.invokeExact(
                                                obj, wBuf, hBuf);
                        if (ok != 0) {
                            w = wBuf.get(ValueLayout.JAVA_INT, 0);
                            h = hBuf.get(ValueLayout.JAVA_INT, 0);
                            hasSize = true;
                        }
                    } catch (Throwable t) {
                        NativeRuntime.rethrowFatal(t);
                    }

                    String fp =
                            hasSize
                                    ? fingerprint(obj, w, h, p, i, md, header)
                                    : "unhashed-" + p + "-" + i;
                    ImageRef ref = new ImageRef(p, i, w, h);
                    fingerprints.computeIfAbsent(fp, k -> new ArrayList<>()).add(ref);
                }
            }
        }

        // Build duplicate groups (only groups with 2+ images)
        List<DuplicateGroup> groups = new ArrayList<>();
        int duplicateCount = 0;
        for (var entry : fingerprints.entrySet()) {
            if (entry.getValue().size() > 1) {
                groups.add(
                        new DuplicateGroup(
                                entry.getKey(), Collections.unmodifiableList(entry.getValue())));
                duplicateCount += entry.getValue().size();
            }
        }

        return new DedupReport(
                Collections.unmodifiableList(groups),
                totalImages,
                fingerprints.size(),
                duplicateCount);
    }

    /**
     * Fingerprint an image object by dimensions, raw length, and raw encoded stream bytes.
     * Unreadable or oversized streams receive a unique key so they are never falsely merged.
     */
    private static String fingerprint(
            MemorySegment imgObj,
            int width,
            int height,
            int pageIndex,
            int objIndex,
            MessageDigest md,
            byte[] header) {
        long rawLen = ImageObjBindings.imageDataRawLength(imgObj);
        if (rawLen <= 0 || rawLen > MAX_HASH_STREAM_BYTES) {
            return "unhashed-" + pageIndex + "-" + objIndex;
        }
        try (Arena rawArena = Arena.ofConfined()) {
            MemorySegment rawBuf = rawArena.allocate(rawLen);
            long copied =
                    (long)
                            ImageObjBindings.FPDFImageObj_GetImageDataRaw.invokeExact(
                                    imgObj, rawBuf, rawLen);
            if (copied != rawLen) {
                return "unhashed-" + pageIndex + "-" + objIndex;
            }
            putInt(header, 0, width);
            putInt(header, 4, height);
            putLong(header, 8, rawLen);
            md.reset();
            md.update(header);
            md.update(rawBuf.asByteBuffer());
            return HEX.formatHex(md.digest());
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return "unhashed-" + pageIndex + "-" + objIndex;
        }
    }

    private static MessageDigest sha256() {
        try {
            return MessageDigest.getInstance("SHA-256");
        } catch (NoSuchAlgorithmException e) {
            throw new IllegalStateException("SHA-256 unavailable", e);
        }
    }

    private static void putInt(byte[] dst, int offset, int v) {
        dst[offset] = (byte) (v >>> 24);
        dst[offset + 1] = (byte) (v >>> 16);
        dst[offset + 2] = (byte) (v >>> 8);
        dst[offset + 3] = (byte) v;
    }

    private static void putLong(byte[] dst, int offset, long v) {
        dst[offset] = (byte) (v >>> 56);
        dst[offset + 1] = (byte) (v >>> 48);
        dst[offset + 2] = (byte) (v >>> 40);
        dst[offset + 3] = (byte) (v >>> 32);
        dst[offset + 4] = (byte) (v >>> 24);
        dst[offset + 5] = (byte) (v >>> 16);
        dst[offset + 6] = (byte) (v >>> 8);
        dst[offset + 7] = (byte) v;
    }
}
