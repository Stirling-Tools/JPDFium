package stirling.software.jpdfium.internal;

import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import stirling.software.jpdfium.model.ImageFormat;

/** Standalone probe used by {@link ImageViewLimitTest}. */
public final class ImageViewLimitProbe {

    private ImageViewLimitProbe() {}

    public static void main(String[] args) throws Exception {
        String mode = args.length > 0 ? args[0] : "";
        boolean expectRejection = !"ok".equals(mode);
        int width = expectRejection ? 3 : 2;
        int height = 2;
        byte[] pixels = new byte[width * height * 4];
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment seg = arena.allocateFrom(ValueLayout.JAVA_BYTE, pixels);
            try (RenderedPageView view =
                    new RenderedPageView(
                            width, height, width * 4, 4, PixelFormat.RGBA_STRAIGHT, seg, () -> {})) {
                ImageCodecs.encodeView(view, ImageFormat.PNG, 90, null);
                if (expectRejection) {
                    throw new AssertionError("oversized view was accepted for " + mode);
                }
            }
        } catch (IllegalArgumentException limit) {
            if (!expectRejection || !String.valueOf(limit.getMessage()).contains(mode)) {
                throw limit;
            }
        }
        System.out.println("ok");
    }
}
