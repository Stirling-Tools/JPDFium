package stirling.software.jpdfium.doc;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.nio.charset.StandardCharsets;

import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.panama.JpdfiumH;
import stirling.software.jpdfium.panama.JpdfiumLib;
import stirling.software.jpdfium.panama.NativeRuntime;
import stirling.software.jpdfium.panama.PageImportBindings;
import stirling.software.jpdfium.panama.PdfiumRuntime;

import static java.lang.foreign.ValueLayout.ADDRESS;
import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import static java.lang.foreign.ValueLayout.JAVA_LONG;

/**
 * Import pages between PDF documents and create N-up layouts.
 *
 * <p>All methods operate on raw FPDF_DOCUMENT segments obtained via
 * {@code JpdfiumLib.docRawHandle()}.
 *
 * <pre>{@code
 * try (var src = PdfDocument.open(Path.of("source.pdf"));
 *      var dest = PdfDocument.open(Path.of("dest.pdf"))) {
 *     MemorySegment rawSrc = JpdfiumLib.docRawHandle(src.nativeHandle());
 *     MemorySegment rawDest = JpdfiumLib.docRawHandle(dest.nativeHandle());
 *     PdfPageImporter.importPages(rawDest, rawSrc, "1-3", 0);
 * }
 * }</pre>
 */
public final class PdfPageImporter {

    private PdfPageImporter() {}

    /**
     * Import pages from source into destination document.
     *
     * @param destinationDocSegment raw FPDF_DOCUMENT of the destination
     * @param sourceDocSegment      raw FPDF_DOCUMENT of the source
     * @param pageRange             page range string (e.g. "1,3,5-7"), or null for all pages
     * @param insertAt              0-based index position in dest to insert before
     * @return true if import succeeded
     */
    public static boolean importPages(MemorySegment destinationDocSegment, MemorySegment sourceDocSegment,
                                       String pageRange, int insertAt) {
        if (PageImportBindings.FPDF_ImportPages == null) return true;
        if (pageRange == null) {
            return PdfiumRuntime.execute(() -> {
                try {
                    int success = (int) PageImportBindings.FPDF_ImportPages.invokeExact(
                            destinationDocSegment, sourceDocSegment, MemorySegment.NULL, insertAt);
                    return success != 0;
                } catch (Throwable t) {
                    NativeRuntime.rethrowFatal(t);
                    throw new JPDFiumException(t);
                }
            });
        }
        byte[] bytes = pageRange.getBytes(StandardCharsets.US_ASCII);
        return PdfiumRuntime.execute(() -> {
            try (Arena arena = Arena.ofConfined()) {
                MemorySegment rangeStringSegment = arena.allocate(bytes.length + 1L);
                rangeStringSegment.copyFrom(MemorySegment.ofArray(bytes));
                rangeStringSegment.set(JAVA_BYTE, bytes.length, (byte) 0);
                int success = (int) PageImportBindings.FPDF_ImportPages.invokeExact(
                        destinationDocSegment, sourceDocSegment, rangeStringSegment, insertAt);
                return success != 0;
            } catch (Throwable t) {
                NativeRuntime.rethrowFatal(t);
                throw new JPDFiumException(t);
            }
        });
    }

    /**
     * Import specific pages by their 0-based indices.
     *
     * @param destinationDocSegment raw FPDF_DOCUMENT destination
     * @param sourceDocSegment      raw FPDF_DOCUMENT source
     * @param pageIndices           0-based page indices to import
     * @param insertAt              0-based position in dest to insert before
     * @return true if import succeeded
     */
    public static boolean importPagesByIndex(MemorySegment destinationDocSegment, MemorySegment sourceDocSegment,
                                              int[] pageIndices, int insertAt) {
        return PageImportBindings.FPDF_ImportPagesByIndex == null
                || PdfiumRuntime.execute(() -> {
            try (Arena arena = Arena.ofConfined()) {
                MemorySegment indicesSegment = arena.allocate(
                        ValueLayout.JAVA_INT, pageIndices.length);
                for (int i = 0; i < pageIndices.length; i++) {
                    indicesSegment.setAtIndex(ValueLayout.JAVA_INT, i, pageIndices[i]);
                }
                int success = (int) PageImportBindings.FPDF_ImportPagesByIndex.invokeExact(
                        destinationDocSegment, sourceDocSegment, indicesSegment, (long) pageIndices.length, insertAt);
                return success != 0;
            } catch (Throwable t) {
                NativeRuntime.rethrowFatal(t);
                throw new JPDFiumException("FPDF_ImportPagesByIndex failed", t);
            }
        });
    }

    /**
     * Copy viewer preferences from source to destination.
     *
     * @param destinationDocSegment raw FPDF_DOCUMENT destination
     * @param sourceDocSegment      raw FPDF_DOCUMENT source
     * @return true if copy succeeded
     */
    public static boolean copyViewerPreferences(MemorySegment destinationDocSegment, MemorySegment sourceDocSegment) {
        return PdfiumRuntime.execute(() -> {
            try {
                int success = (int) PageImportBindings.FPDF_CopyViewerPreferences.invokeExact(
                        destinationDocSegment, sourceDocSegment);
                return success != 0;
            } catch (Throwable t) {
                NativeRuntime.rethrowFatal(t);
                throw new JPDFiumException("FPDF_CopyViewerPreferences failed", t);
            }
        });
    }

    /**
     * Create an N-up layout from the source document.
     *
     * <p>Tiles multiple source pages onto each output page using
     * {@code FPDF_ImportNPagesToOne} and returns the result as PDF bytes.
     *
     * @param sourceDocSegment raw FPDF_DOCUMENT of the source (from {@code JpdfiumLib.docRawHandle})
     * @param outputWidth      output page width in PDF points
     * @param outputHeight     output page height in PDF points
     * @param cols             number of source-page columns per output page
     * @param rows             number of source-page rows per output page
     * @return PDF bytes of the N-up document
     * @throws stirling.software.jpdfium.exception.JPDFiumException if the
     *     serialized result is too large for a {@code byte[]}; use
     *     {@link NUpLayout#saveTo(java.io.OutputStream)} for larger outputs
     */
    public static byte[] importNPagesToOne(MemorySegment sourceDocSegment,
                                            float outputWidth, float outputHeight,
                                            int cols, int rows) {
        return PdfiumRuntime.execute(() -> {
            try (Arena arena = Arena.ofConfined()) {
                MemorySegment pointerSegment = arena.allocate(ADDRESS);
                MemorySegment lengthSegment = arena.allocate(JAVA_LONG);
                int returnCode = JpdfiumH.jpdfium_import_n_pages_to_one(
                        sourceDocSegment, outputWidth, outputHeight, cols, rows, pointerSegment, lengthSegment);
                JpdfiumLib.check(returnCode, "importNPagesToOne");
                MemorySegment nativePtr = pointerSegment.get(ADDRESS, 0);
                try {
                    return nativePtr.reinterpret(lengthSegment.get(JAVA_LONG, 0)).toArray(JAVA_BYTE);
                } finally {
                    JpdfiumH.jpdfium_free_buffer(nativePtr);
                }
            }
        });
    }

}
