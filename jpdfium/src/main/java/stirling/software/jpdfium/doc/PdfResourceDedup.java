package stirling.software.jpdfium.doc;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.nio.charset.StandardCharsets;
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
import stirling.software.jpdfium.panama.FfmHelper;
import stirling.software.jpdfium.panama.ImageObjBindings;
import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.panama.PageEditBindings;

/**
 * Detect and report duplicate embedded resources (images) across pages.
 *
 * <p>Walks all pages, fingerprints image objects by their dimensions, metadata (bits per pixel
 * and colour space), transparency, filters, raw image stream bytes, and decoded bitmap pixels
 * (SHA-256), and groups duplicates. Hashing the decoded bitmap keeps images with identical
 * encoded streams but different {@code /Decode} arrays, colour spaces, or masks from being
 * falsely grouped.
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
    private static final long MAX_BITMAP_BYTES = MAX_HASH_STREAM_BYTES;
    private static final int META_BITS_PER_PIXEL_OFFSET = 16;
    private static final int META_COLOR_SPACE_OFFSET = 20;
    private static final int MAX_FILTER_COUNT = 64;
    private static final int FPDF_BITMAP_GRAY = 1;
    private static final int FPDF_BITMAP_BGR = 2;
    private static final int FPDF_BITMAP_BGRX = 3;
    private static final int FPDF_BITMAP_BGRA = 4;
    private static final int HEADER_BYTES = 64;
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
        byte[] header = new byte[HEADER_BYTES];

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
                MemorySegment metaBuf = arena.allocate(ImageObjBindings.IMAGE_METADATA_LAYOUT);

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
                                    ? fingerprint(
                                            obj, rawPage, metaBuf, w, h, p, i, md, header)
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
     * Fingerprint an image object by dimensions, metadata, transparency, filters, raw encoded
     * stream bytes, and decoded bitmap pixels. Unreadable or oversized data receive a unique key
     * so they are never falsely merged.
     */
    private static String fingerprint(
            MemorySegment imgObj,
            MemorySegment rawPage,
            MemorySegment metaBuf,
            int width,
            int height,
            int pageIndex,
            int objIndex,
            MessageDigest md,
            byte[] header) {
        String unhashed = "unhashed-" + pageIndex + "-" + objIndex;
        long rawLen = ImageObjBindings.imageDataRawLength(imgObj);
        if (rawLen <= 0 || rawLen > MAX_HASH_STREAM_BYTES) {
            return unhashed;
        }
        // Bound the bitmap path before native allocation: GetBitmap is at most 4 bytes/pixel.
        if (width <= 0 || height <= 0 || (long) width * height > MAX_BITMAP_BYTES / 4) {
            return unhashed;
        }
        try (Arena arena = Arena.ofConfined()) {
            int transparency = transparencyFlag(imgObj);
            if (transparency != 0) {
                // FPDFImageObj_GetBitmap ignores /SMask and alpha masks, so masked
                // images cannot be deduplicated safely without hashing the mask.
                return unhashed;
            }
            int filterCount = imageFilterCount(imgObj);
            if (filterCount < 0) {
                return unhashed;
            }
            String[] filters = readFilters(imgObj, filterCount, arena);
            if (filters == null) {
                return unhashed;
            }
            boolean hasJpx = false;
            boolean hasDct = false;
            for (String filter : filters) {
                if ("JPXDecode".equals(filter)) {
                    hasJpx = true;
                } else if ("DCTDecode".equals(filter) || "DCT".equals(filter)) {
                    hasDct = true;
                }
            }

            // Read raw bytes and validate JPX/DCT codestream dimensions BEFORE
            // calling FPDFImageObj_GetImageMetadata (which invokes
            // StartLoadDIBBase and decodes the image in PDFium).
            MemorySegment rawBuf = arena.allocate(rawLen);
            long copied = ImageObjBindings.imageDataRaw(imgObj, rawBuf, rawLen);
            if (copied != rawLen) {
                return unhashed;
            }
            if (hasJpx && jpxExceedsBitmapBudget(rawBuf, rawLen, MAX_BITMAP_BYTES / 4)) {
                return unhashed;
            }
            if (hasDct && dctExceedsBitmapBudget(rawBuf, rawLen, MAX_BITMAP_BYTES / 4)) {
                return unhashed;
            }

            int metaOk =
                    (int)
                            ImageObjBindings.FPDFImageObj_GetImageMetadata.invokeExact(
                                    imgObj, rawPage, metaBuf);
            int bitsPerPixel = -1;
            int colorSpace = -1;
            if (metaOk != 0) {
                bitsPerPixel = metaBuf.get(ValueLayout.JAVA_INT, META_BITS_PER_PIXEL_OFFSET);
                colorSpace = metaBuf.get(ValueLayout.JAVA_INT, META_COLOR_SPACE_OFFSET);
            }

            putInt(header, 0, width);
            putInt(header, 4, height);
            putInt(header, 8, metaOk != 0 ? 1 : 0);
            putInt(header, 12, bitsPerPixel);
            putInt(header, 16, colorSpace);
            putInt(header, 20, transparency);
            putInt(header, 24, filterCount);
            putInt(header, 28, 0);
            putLong(header, 32, rawLen);
            md.reset();
            md.update(header, 0, 40);
            for (String filter : filters) {
                byte[] bytes = filter.getBytes(StandardCharsets.UTF_8);
                updateInt(md, header, bytes.length);
                md.update(bytes);
            }
            md.update(rawBuf.asByteBuffer());

            if (!hashBitmap(imgObj, md, header)) {
                return unhashed;
            }
            return HEX.formatHex(md.digest());
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return unhashed;
        }
    }

    private static int imageFilterCount(MemorySegment imgObj) {
        if (ImageObjBindings.FPDFImageObj_GetImageFilterCount == null) {
            return -1;
        }
        try {
            int count =
                    (int) ImageObjBindings.FPDFImageObj_GetImageFilterCount.invokeExact(imgObj);
            return count >= 0 && count <= MAX_FILTER_COUNT ? count : -1;
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return -1;
        }
    }

    private static String[] readFilters(MemorySegment imgObj, int filterCount, Arena arena) {
        if (filterCount <= 0) {
            return new String[0];
        }
        if (ImageObjBindings.FPDFImageObj_GetImageFilter == null) {
            return null;
        }
        String[] filters = new String[filterCount];
        for (int i = 0; i < filterCount; i++) {
            try {
                long needed = ImageObjBindings.imageFilter(imgObj, i, MemorySegment.NULL, 0L);
                if (needed <= 0 || needed > 1024) {
                    return null;
                }
                MemorySegment buf = arena.allocate(needed);
                long written = ImageObjBindings.imageFilter(imgObj, i, buf, needed);
                if (written <= 0 || written > needed) {
                    return null;
                }
                filters[i] = FfmHelper.fromByteString(buf, written);
            } catch (Throwable t) {
                NativeRuntime.rethrowFatal(t);
                return null;
            }
        }
        return filters;
    }

    /**
     * Returns true when a JPXDecode stream's codestream dimensions cannot be
     * verified within {@code maxPixels}, or when the reference grid exceeds it.
     */
    static boolean jpxExceedsBitmapBudget(MemorySegment rawBuf, long rawLen, long maxPixels) {
        long csStart = 0;
        long csEnd = rawLen;
        if (rawLen >= 12 && u32be(rawBuf, 0) == 12L && u32be(rawBuf, 4) == 0x6A502020L) {
            // JP2 container: locate the single top-level jp2c codestream box.
            long pos = 0;
            boolean found = false;
            for (int box = 0; box < 128 && pos < rawLen; box++) {
                if (rawLen - pos < 8) {
                    return true;
                }
                long boxLen = u32be(rawBuf, pos);
                long boxType = u32be(rawBuf, pos + 4);
                long headerLen = 8;
                if (boxLen == 1) {
                    if (rawLen - pos < 16) {
                        return true;
                    }
                    boxLen = u64be(rawBuf, pos + 8);
                    headerLen = 16;
                } else if (boxLen == 0) {
                    boxLen = rawLen - pos;
                }
                if (boxLen < headerLen || boxLen > rawLen - pos) {
                    return true;
                }
                if (boxType == 0x6A703263L) {
                    if (found) {
                        // Multiple codestreams: cannot bound decoded image safely.
                        return true;
                    }
                    found = true;
                    csStart = pos + headerLen;
                    csEnd = pos + boxLen;
                }
                pos += boxLen;
            }
            if (pos < rawLen || !found) {
                // Reject unvisited boxes past the 128-box limit as well as missing jp2c.
                return true;
            }
        }
        // Raw J2K codestream must start with SOC (0xFF4F) followed by SIZ (0xFF51).
        long csLen = csEnd - csStart;
        if (csLen < 47) {
            return true;
        }
        if (u16be(rawBuf, csStart) != 0xFF4F || u16be(rawBuf, csStart + 2) != 0xFF51) {
            return true;
        }
        int lsiz = u16be(rawBuf, csStart + 4);
        if (lsiz < 41 || lsiz > csLen - 4) {
            return true;
        }
        long xsiz = u32be(rawBuf, csStart + 8);
        long ysiz = u32be(rawBuf, csStart + 12);
        long xosiz = u32be(rawBuf, csStart + 16);
        long yosiz = u32be(rawBuf, csStart + 20);
        int csiz = u16be(rawBuf, csStart + 40);
        if (csiz <= 0 || csiz > 16 || lsiz != 38 + 3 * csiz || xsiz <= xosiz || ysiz <= yosiz) {
            return true;
        }
        long refW = xsiz - xosiz;
        long refH = ysiz - yosiz;
        if (refW > maxPixels || refH > maxPixels || refW > maxPixels / refH) {
            return true;
        }
        long totalCompBytes = 0;
        for (int c = 0; c < csiz; c++) {
            long off = csStart + 42 + 3L * c;
            int ssiz = rawBuf.get(ValueLayout.JAVA_BYTE, off) & 0xFF;
            int precision = (ssiz & 0x7F) + 1;
            int bytesPerSample = (precision + 7) / 8;
            int xrsiz = rawBuf.get(ValueLayout.JAVA_BYTE, off + 1) & 0xFF;
            int yrsiz = rawBuf.get(ValueLayout.JAVA_BYTE, off + 2) & 0xFF;
            if (xrsiz == 0 || yrsiz == 0) {
                return true;
            }
            long cw = (refW + xrsiz - 1) / xrsiz;
            long ch = (refH + yrsiz - 1) / yrsiz;
            if (cw > MAX_BITMAP_BYTES / bytesPerSample
                    || ch > MAX_BITMAP_BYTES / (cw * bytesPerSample)) {
                return true;
            }
            long cBytes = cw * ch * bytesPerSample;
            if (cBytes > MAX_BITMAP_BYTES - totalCompBytes) {
                return true;
            }
            totalCompBytes += cBytes;
        }
        return false;
    }

    /**
     * Returns true when a DCTDecode (JPEG) stream's SOF dimensions exceed
     * {@code maxPixels} or cannot be determined safely before PDFium decodes it.
     */
    static boolean dctExceedsBitmapBudget(MemorySegment rawBuf, long rawLen, long maxPixels) {
        if (rawLen < 4 || u16be(rawBuf, 0) != 0xFFD8) {
            return true;
        }
        long pos = 2;
        for (int markers = 0; markers < 256 && pos < rawLen; markers++) {
            if ((rawBuf.get(ValueLayout.JAVA_BYTE, pos) & 0xFF) != 0xFF) {
                return true;
            }
            while (pos < rawLen && (rawBuf.get(ValueLayout.JAVA_BYTE, pos) & 0xFF) == 0xFF) {
                pos++;
            }
            if (pos >= rawLen) {
                return true;
            }
            int marker = rawBuf.get(ValueLayout.JAVA_BYTE, pos++) & 0xFF;
            if (marker == 0xD9 || marker == 0xDA) {
                return true; // EOI or SOS before SOF
            }
            if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
                continue; // standalone markers
            }
            if (rawLen - pos < 2) {
                return true;
            }
            int segLen = u16be(rawBuf, pos);
            if (segLen < 2 || segLen > rawLen - pos) {
                return true;
            }
            boolean isSof = (marker >= 0xC0 && marker <= 0xC3)
                    || (marker >= 0xC5 && marker <= 0xC7)
                    || (marker >= 0xC9 && marker <= 0xCB)
                    || (marker >= 0xCD && marker <= 0xCF);
            if (isSof) {
                if (segLen < 7) {
                    return true;
                }
                long h = u16be(rawBuf, pos + 3);
                long w = u16be(rawBuf, pos + 5);
                return w <= 0 || h <= 0 || w > maxPixels / h;
            }
            pos += segLen;
        }
        return true;
    }

    private static int u16be(MemorySegment seg, long off) {
        return ((seg.get(ValueLayout.JAVA_BYTE, off) & 0xFF) << 8)
                | (seg.get(ValueLayout.JAVA_BYTE, off + 1) & 0xFF);
    }

    private static long u32be(MemorySegment seg, long off) {
        return ((long) (seg.get(ValueLayout.JAVA_BYTE, off) & 0xFF) << 24)
                | ((long) (seg.get(ValueLayout.JAVA_BYTE, off + 1) & 0xFF) << 16)
                | ((long) (seg.get(ValueLayout.JAVA_BYTE, off + 2) & 0xFF) << 8)
                | (seg.get(ValueLayout.JAVA_BYTE, off + 3) & 0xFFL);
    }

    private static long u64be(MemorySegment seg, long off) {
        long hi = u32be(seg, off);
        long lo = u32be(seg, off + 4);
        if (hi < 0 || (hi & 0x8000_0000L) != 0) {
            return Long.MAX_VALUE;
        }
        return (hi << 32) | lo;
    }

    private static int transparencyFlag(MemorySegment imgObj) {
        if (ImageObjBindings.FPDFImageObj_HasTransparency == null) {
            return -1;
        }
        try {
            return (int) ImageObjBindings.FPDFImageObj_HasTransparency.invokeExact(imgObj) != 0
                    ? 1
                    : 0;
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return -1;
        }
    }

    private static boolean hashBitmap(MemorySegment imgObj, MessageDigest md, byte[] header) {
        MemorySegment bitmap = MemorySegment.NULL;
        try {
            bitmap = (MemorySegment) ImageObjBindings.FPDFImageObj_GetBitmap.invokeExact(imgObj);
            if (bitmap.equals(MemorySegment.NULL)) {
                return false;
            }
            int width = (int) PageEditBindings.FPDFBitmap_GetWidth.invokeExact(bitmap);
            int height = (int) PageEditBindings.FPDFBitmap_GetHeight.invokeExact(bitmap);
            int stride = (int) PageEditBindings.FPDFBitmap_GetStride.invokeExact(bitmap);
            int format = (int) PageEditBindings.FPDFBitmap_GetFormat.invokeExact(bitmap);
            int bytesPerPixel = bitmapBytesPerPixel(format);
            MemorySegment buffer =
                    (MemorySegment) PageEditBindings.FPDFBitmap_GetBuffer.invokeExact(bitmap);
            if (width <= 0
                    || height <= 0
                    || bytesPerPixel == 0
                    || stride <= 0
                    || (long) stride < (long) width * bytesPerPixel
                    || buffer.equals(MemorySegment.NULL)) {
                return false;
            }
            long bitmapBytes = (long) stride * height;
            if (bitmapBytes <= 0 || bitmapBytes > MAX_BITMAP_BYTES) {
                return false;
            }
            putInt(header, 0, width);
            putInt(header, 4, height);
            putInt(header, 8, stride);
            putInt(header, 12, format);
            md.update(header, 0, 16);
            md.update(buffer.reinterpret(bitmapBytes).asByteBuffer());
            return true;
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return false;
        } finally {
            if (!bitmap.equals(MemorySegment.NULL)) {
                try {
                    PageEditBindings.FPDFBitmap_Destroy.invokeExact(bitmap);
                } catch (Throwable t) {
                    NativeRuntime.rethrowFatal(t);
                }
            }
        }
    }

    private static int bitmapBytesPerPixel(int format) {
        return switch (format) {
            case FPDF_BITMAP_GRAY -> 1;
            case FPDF_BITMAP_BGR -> 3;
            case FPDF_BITMAP_BGRX, FPDF_BITMAP_BGRA -> 4;
            default -> 0;
        };
    }

    private static void updateInt(MessageDigest md, byte[] scratch, int value) {
        putInt(scratch, 0, value);
        md.update(scratch, 0, 4);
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
