package stirling.software.jpdfium.fuzz;

import stirling.software.jpdfium.PdfImageIO;

import java.awt.image.BufferedImage;
import java.io.IOException;

/**
 * Jazzer target for the ImageIO-backed image decode and PNG encode path.
 *
 * <p>The decode path checks declared dimensions against
 * {@code jpdfium.image.max_pixels} before allocating the raster; the target
 * caps the decoded image again so a codec that lies about its dimensions
 * cannot turn the fuzz run into an out-of-memory test.
 */
public final class ImageFuzzTarget {

    private ImageFuzzTarget() {}

    public static void fuzzerTestOneInput(byte[] data) {
        if (data.length < 4) {
            return;
        }

        try {
            BufferedImage image = PdfImageIO.read(data);
            if (image == null) {
                return;
            }
            if (image.getWidth() > 512 || image.getHeight() > 512) {
                image.flush();
                return;
            }
            PdfImageIO.writeToBytes(image, "PNG");
            image.flush();
        } catch (IOException | IllegalArgumentException expected) {
            // Malformed image data and unsupported formats take this path.
        }
    }
}
