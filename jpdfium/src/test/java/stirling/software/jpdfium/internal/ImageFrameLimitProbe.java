package stirling.software.jpdfium.internal;

import java.awt.image.BufferedImage;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;
import javax.imageio.IIOImage;
import javax.imageio.ImageIO;
import javax.imageio.ImageWriter;
import javax.imageio.stream.ImageOutputStream;

/** Standalone probe used by {@link ImageFrameLimitTest}. */
public final class ImageFrameLimitProbe {

    private ImageFrameLimitProbe() {}

    public static void main(String[] args) throws Exception {
        String mode = args.length > 0 ? args[0] : "";
        boolean expectRejection = mode.startsWith("two");
        byte[] image = gif(expectRejection ? 2 : 1);
        try {
            List<byte[]> frames = mode.endsWith("-path") ? decodePath(image) : ImageCodecs.decodeFrames(image);
            if (expectRejection) {
                throw new AssertionError("two-frame GIF was accepted");
            }
            if (frames.size() != 1) {
                throw new AssertionError("expected one frame, got " + frames.size());
            }
        } catch (IOException limit) {
            if (!expectRejection || !String.valueOf(limit.getMessage()).contains("max_frames")) {
                throw limit;
            }
        }
        System.out.println("ok");
    }

    private static List<byte[]> decodePath(byte[] image) throws IOException {
        Path file = Files.createTempFile("frame-limit", ".gif");
        try {
            Files.write(file, image);
            return ImageCodecs.decodeFrames(file);
        } finally {
            Files.deleteIfExists(file);
        }
    }

    private static byte[] gif(int frameCount) throws IOException {
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        ImageWriter writer = ImageIO.getImageWritersByFormatName("gif").next();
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
