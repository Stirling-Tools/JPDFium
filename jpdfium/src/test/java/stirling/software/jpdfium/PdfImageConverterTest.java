package stirling.software.jpdfium;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.awt.image.BufferedImage;
import java.io.IOException;
import java.io.UncheckedIOException;
import java.util.List;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.parallel.Isolated;
import stirling.software.jpdfium.model.ImageFormat;
import stirling.software.jpdfium.model.ImageToPdfOptions;
import stirling.software.jpdfium.panama.PdfiumRuntime;

@Isolated
class PdfImageConverterTest {

    @Test
    void imageToBytesEncodesStandardPng() throws Exception {
        BufferedImage img = new BufferedImage(10, 10, BufferedImage.TYPE_INT_ARGB);
        byte[] bytes = PdfImageConverter.imageToBytes(img, ImageFormat.PNG, 85);
        assertNotNull(bytes);
        assertTrue(bytes.length > 8);
        assertEquals((byte) 0x89, bytes[0]);
    }

    @Test
    void clampDpiRaisesZeroCeilingToOne() {
        // With a tiny max_dimension the computed ceiling is 0; the clamp
        // must fall back to 1 DPI instead of throwing on inverted bounds.
        assertEquals(1, PdfImageConverter.clampDpi(72, 0));
        assertEquals(1, PdfImageConverter.clampDpi(72, -5));
        assertEquals(72, PdfImageConverter.clampDpi(72, 300));
        assertEquals(150, PdfImageConverter.clampDpi(300, 150));
    }

    @Test
    void imageToBytesThrowsWhenNoWriterExists() {
        BufferedImage img = new BufferedImage(10, 10, BufferedImage.TYPE_INT_ARGB);
        assertThrows(IOException.class, () ->
                PdfImageConverter.imageToBytes(img, ImageFormat.WEBP, 85));
    }

    @Test
    void failedSecondFrameEmbeddingReleasesDocumentHandle() {
        byte[] validFrame = new byte[8 + 4];
        validFrame[0] = 1; // width = 1
        validFrame[4] = 1; // height = 1
        ImageToPdfOptions options = ImageToPdfOptions.builder().build();

        // Warm the native runtime before taking the resource baseline.
        try (PdfDocument warmup =
                PdfImageConverter.embedRgbaImages(List.of(validFrame), options)) {
            assertNotNull(warmup);
        }
        PdfiumRuntime.LiveResources baseline = PdfiumRuntime.liveResources();

        byte[] invalidFrame = new byte[8]; // zero dimensions are rejected before embedding
        UncheckedIOException thrown = assertThrows(UncheckedIOException.class,
                () -> PdfImageConverter.embedRgbaImages(
                        List.of(validFrame, invalidFrame), options));

        assertNotNull(thrown.getCause());
        assertEquals(baseline, PdfiumRuntime.liveResources(),
                "failed embedding must close the partially created document");
    }
}
