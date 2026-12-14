package stirling.software.jpdfium.vips.fuzz;

import app.photofox.vipsffm.VipsError;
import stirling.software.jpdfium.vips.VipsAvailability;
import stirling.software.jpdfium.vips.VipsDecoder;
import stirling.software.jpdfium.vips.VipsFormat;
import stirling.software.jpdfium.vips.VipsImageConverter;
import stirling.software.jpdfium.vips.VipsUnavailableException;

import java.util.List;

/**
 * Jazzer target for the libvips decode, multi-frame, and thumbnail paths.
 *
 * <p>When libvips is unavailable the target is a no-op for local runs. CI sets
 * {@code JPDFIUM_REQUIRE_VIPS=true} so a missing or broken probe fails the run
 * instead of silently fuzzing nothing.
 */
public final class VipsFuzzTarget {

    private static final boolean AVAILABLE;

    static {
        Throwable failure = null;
        boolean available;
        try {
            available = VipsAvailability.isAvailable();
        } catch (RuntimeException | LinkageError probeError) {
            available = false;
            failure = probeError;
        }
        AVAILABLE = available;
        if (!available && Boolean.parseBoolean(System.getenv("JPDFIUM_REQUIRE_VIPS"))) {
            throw new IllegalStateException(
                    "libvips is required for this fuzz run but the availability probe failed",
                    failure);
        }
    }

    private VipsFuzzTarget() {}

    @SuppressWarnings("EnumOrdinal") // fuzz input selects a format by index on purpose
    public static void fuzzerTestOneInput(byte[] data) {
        if (!AVAILABLE || data.length < 8) {
            return;
        }

        try {
            VipsDecoder.decodeToRgba(data);
            List<byte[]> frames = VipsDecoder.decodeAllFrames(data);
            if (frames != null) {
                for (byte[] frame : frames) {
                    if (frame != null && frame.length == 0) {
                        throw new IllegalStateException("empty vips frame");
                    }
                }
            }
            VipsFormat format = VipsFormat.values()[Math.floorMod(data[0], VipsFormat.values().length)];
            int maxDim = 64 + Math.floorMod(data[1], 448);
            VipsImageConverter.thumbnailImage(data, maxDim, format, 80);
        } catch (VipsUnavailableException | VipsError | IllegalArgumentException expected) {
            // Malformed images, unsupported codecs, and missing optional
            // operations take this path.
        }
    }
}
