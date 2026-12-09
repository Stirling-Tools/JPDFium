package stirling.software.jpdfium.fuzz;

import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.PdfImageIO;
import stirling.software.jpdfium.PdfPage;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.model.ColorType;
import stirling.software.jpdfium.model.ImageFormat;

import java.awt.image.BufferedImage;
import java.io.IOException;

/**
 * Jazzer target for PDF rendering across colour types and output formats.
 *
 * <p>The input bytes choose the render parameters, so the fuzzer explores the
 * RGB, ARGB, grayscale, and binary paths without assuming every seed can render
 * every format.
 */
public final class PdfRenderFuzzTarget {

    private static final ImageFormat[] FORMATS = {
        ImageFormat.PNG, ImageFormat.JPEG, ImageFormat.BMP, ImageFormat.TIFF
    };
    private static final ColorType[] COLORS = ColorType.values();

    private PdfRenderFuzzTarget() {}

    public static void fuzzerTestOneInput(byte[] data) {
        FuzzResources.initializeBaseline();
        if (data.length < 8) {
            return;
        }

        try (PdfDocument document = PdfDocument.open(data)) {
            if (document.pageCount() <= 0) {
                return;
            }
            try (PdfPage page = document.page(0)) {
                // Trailing bytes pick the parameters; the leading %PDF header is constant.
                int n = data.length;
                ImageFormat format = FORMATS[Math.floorMod(data[n - 1], FORMATS.length)];
                ColorType color = COLORS[Math.floorMod(data[n - 2], COLORS.length)];
                int dpi = 18 + Math.floorMod(data[n - 3], 30);

                page.renderToBytes(dpi, format, 70, color);

                BufferedImage image = page.renderImage(dpi, color);
                if (image != null) {
                    if (image.getWidth() <= 512 && image.getHeight() <= 512) {
                        PdfImageIO.writeToBytes(image, format);
                    }
                    image.flush();
                }
            }
        } catch (JPDFiumException | IllegalArgumentException | IOException expected) {
            // Malformed input, invalid documents, and unsupported encoders
            // take this path.
        } finally {
            FuzzResources.assertNoLeak();
        }
    }
}
