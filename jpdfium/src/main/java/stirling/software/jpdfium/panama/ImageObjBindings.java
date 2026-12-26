package stirling.software.jpdfium.panama;

import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.MemoryLayout;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.StructLayout;
import java.lang.invoke.MethodHandle;

import static java.lang.foreign.ValueLayout.ADDRESS;
import static java.lang.foreign.ValueLayout.JAVA_FLOAT;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_LONG;

/**
 * FFM bindings for PDFium image object inspection ({@code fpdf_edit.h}).
 */
public final class ImageObjBindings {

    private ImageObjBindings() {}

    private static MethodHandle downcall(String name, FunctionDescriptor desc) {
        return Symbols.downcall(name, desc);
    }

    private static MethodHandle downcallCritical(String name, FunctionDescriptor desc) {
        return Symbols.downcallCritical(name, desc);
    }

    /**
     * Layout of FPDF_IMAGEOBJ_METADATA struct:
     * { unsigned int width, height, bits_per_pixel; int colorspace; int marked_content_id; }
     * Note: float horizontal_dpi, vertical_dpi also present in newer versions.
     * Total size is padded to 32 bytes to be safe.
     */
    public static final StructLayout IMAGE_METADATA_LAYOUT = MemoryLayout.structLayout(
            JAVA_INT.withName("width"),
            JAVA_INT.withName("height"),
            JAVA_FLOAT.withName("horizontal_dpi"),
            JAVA_FLOAT.withName("vertical_dpi"),
            JAVA_INT.withName("bits_per_pixel"),
            JAVA_INT.withName("colorspace"),
            JAVA_INT.withName("marked_content_id"),
            JAVA_INT  // padding
    );

    /** Get the bitmap of an image object (original). */
    public static final MethodHandle FPDFImageObj_GetBitmap = downcall("FPDFImageObj_GetBitmap",
            FunctionDescriptor.of(ADDRESS, ADDRESS));

    /** Get rendered bitmap (with transforms applied). Needs doc + page + image_object. */
    public static final MethodHandle FPDFImageObj_GetRenderedBitmap = downcall("FPDFImageObj_GetRenderedBitmap",
            FunctionDescriptor.of(ADDRESS, ADDRESS, ADDRESS, ADDRESS));

    /** Get raw (encoded) image data size. */
    public static final MethodHandle FPDFImageObj_GetImageDataRaw = downcall("FPDFImageObj_GetImageDataRaw",
            FunctionDescriptor.of(JAVA_LONG, ADDRESS, ADDRESS, JAVA_LONG));

    /** Get decoded image data size. */
    public static final MethodHandle FPDFImageObj_GetImageDataDecoded = downcall("FPDFImageObj_GetImageDataDecoded",
            FunctionDescriptor.of(JAVA_LONG, ADDRESS, ADDRESS, JAVA_LONG));

    private static final MethodHandle FPDFImageObj_GetImageDataRawNative = downcallOptional(
            "FPDFImageObj_GetImageDataRaw",
            FunctionDescriptor.of(NativeLayouts.C_ULONG, ADDRESS, ADDRESS, NativeLayouts.C_ULONG));

    private static final MethodHandle FPDFImageObj_GetImageDataDecodedNative = downcallOptional(
            "FPDFImageObj_GetImageDataDecoded",
            FunctionDescriptor.of(NativeLayouts.C_ULONG, ADDRESS, ADDRESS, NativeLayouts.C_ULONG));

    private static final MethodHandle FPDFImageObj_GetImageFilterNative = downcallOptional(
            "FPDFImageObj_GetImageFilter",
            FunctionDescriptor.of(NativeLayouts.C_ULONG, ADDRESS, JAVA_INT, ADDRESS, NativeLayouts.C_ULONG));

    /** Raw (encoded) data length using the native {@code unsigned long} width. */
    public static long imageDataRawLength(MemorySegment image) {
        return querySize(FPDFImageObj_GetImageDataRawNative, image);
    }

    /** Copies raw (encoded) image bytes using the native {@code unsigned long} width. */
    public static long imageDataRaw(MemorySegment image, MemorySegment buffer, long buflen) {
        if (FPDFImageObj_GetImageDataRawNative == null
                || image == null
                || image.equals(MemorySegment.NULL)
                || buflen < 0) {
            return -1;
        }
        try {
            if (NativeLayouts.C_ULONG_IS_64_BIT) {
                return (long) FPDFImageObj_GetImageDataRawNative.invokeExact(image, buffer, buflen);
            }
            if (buflen > 0xFFFF_FFFFL) return -1;
            return Integer.toUnsignedLong(
                    (int) FPDFImageObj_GetImageDataRawNative.invokeExact(image, buffer, (int) buflen));
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return -1;
        }
    }

    /** Queries or copies a filter name using the native {@code unsigned long} width. */
    public static long imageFilter(
            MemorySegment image, int index, MemorySegment buffer, long buflen) {
        if (FPDFImageObj_GetImageFilterNative == null
                || image == null
                || image.equals(MemorySegment.NULL)
                || buflen < 0) {
            return -1;
        }
        try {
            if (NativeLayouts.C_ULONG_IS_64_BIT) {
                return (long) FPDFImageObj_GetImageFilterNative.invokeExact(
                        image, index, buffer, buflen);
            }
            if (buflen > 0xFFFF_FFFFL) return -1;
            return Integer.toUnsignedLong(
                    (int) FPDFImageObj_GetImageFilterNative.invokeExact(
                            image, index, buffer, (int) buflen));
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return -1;
        }
    }

    /** Decoded data length using the native {@code unsigned long} width. */
    public static long imageDataDecodedLength(MemorySegment image) {
        return querySize(FPDFImageObj_GetImageDataDecodedNative, image);
    }

    private static long querySize(MethodHandle handle, MemorySegment image) {
        if (handle == null || image == null || image.equals(MemorySegment.NULL)) return -1;
        try {
            return NativeLayouts.C_ULONG_IS_64_BIT
                    ? (long) handle.invokeExact(image, MemorySegment.NULL, 0L)
                    : Integer.toUnsignedLong(
                            (int) handle.invokeExact(image, MemorySegment.NULL, 0));
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return -1;
        }
    }

    private static MethodHandle downcallOptional(String name, FunctionDescriptor desc) {
        return Symbols.downcallOptional(name, desc);
    }

    /** Get image pixel dimensions. */
    public static final MethodHandle FPDFImageObj_GetImagePixelSize = downcall("FPDFImageObj_GetImagePixelSize",
            FunctionDescriptor.of(JAVA_INT, ADDRESS, ADDRESS, ADDRESS));

    /** Get image metadata (fills FPDF_IMAGEOBJ_METADATA struct). */
    public static final MethodHandle FPDFImageObj_GetImageMetadata = downcall("FPDFImageObj_GetImageMetadata",
            FunctionDescriptor.of(JAVA_INT, ADDRESS, ADDRESS, ADDRESS));

    /** Get the number of filters (compression) on an image. */
    public static final MethodHandle FPDFImageObj_GetImageFilterCount = downcallCritical("FPDFImageObj_GetImageFilterCount",
            FunctionDescriptor.of(JAVA_INT, ADDRESS));

    /** Get a filter name by index. Returns chars written. */
    public static final MethodHandle FPDFImageObj_GetImageFilter = downcall("FPDFImageObj_GetImageFilter",
            FunctionDescriptor.of(JAVA_LONG, ADDRESS, JAVA_INT, ADDRESS, JAVA_LONG));

    /** Whether the image carries transparency (SMask/alpha). */
    public static final MethodHandle FPDFImageObj_HasTransparency =
            Symbols.downcallOptional("FPDFImageObj_HasTransparency",
                    FunctionDescriptor.of(JAVA_INT, ADDRESS));
}
