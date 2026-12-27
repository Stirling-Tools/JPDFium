package stirling.software.jpdfium.vips;

import java.awt.image.BufferedImage;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import javax.imageio.IIOImage;
import javax.imageio.ImageIO;
import javax.imageio.ImageWriter;
import javax.imageio.stream.ImageOutputStream;
import stirling.software.jpdfium.PdfImageIO;

public final class VipsFrameLimitProbe {

    private VipsFrameLimitProbe() {}

    public static void main(String[] args) throws Exception {
        byte[] tiff = multiPageTiff(2);
        expectFrameLimit("VipsDecoder.decodeToRgba", () -> VipsDecoder.decodeToRgba(tiff));
        expectFrameLimit("PdfImageIO.read", () -> PdfImageIO.read(tiff));
        System.out.println("ok");
    }

    private static void expectFrameLimit(String label, Action action) throws Exception {
        try {
            action.run();
            throw new AssertionError(label + " accepted a two-frame TIFF");
        } catch (IOException | RuntimeException limit) {
            if (!String.valueOf(limit.getMessage()).contains("max_frames")) {
                throw limit;
            }
        }
    }

    @FunctionalInterface
    private interface Action {
        void run() throws Exception;
    }

    private static byte[] multiPageTiff(int frameCount) throws IOException {
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        ImageWriter writer = ImageIO.getImageWritersByFormatName("tiff").next();
        try (ImageOutputStream output = ImageIO.createImageOutputStream(bytes)) {
            writer.setOutput(output);
            writer.prepareWriteSequence(null);
            for (int i = 0; i < frameCount; i++) {
                BufferedImage image = new BufferedImage(2, 2, BufferedImage.TYPE_INT_RGB);
                writer.writeToSequence(new IIOImage(image, null, null), null);
                image.flush();
            }
            writer.endWriteSequence();
        } finally {
            writer.dispose();
        }
        return bytes.toByteArray();
    }
}
