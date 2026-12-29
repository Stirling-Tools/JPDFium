package stirling.software.jpdfium.internal;

import java.awt.Color;
import java.awt.Graphics2D;
import java.awt.image.BufferedImage;
import java.awt.image.DataBufferInt;
import java.awt.image.SinglePixelPackedSampleModel;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.FilterOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.Serial;
import java.io.OutputStream;
import java.nio.file.FileSystems;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Iterator;
import java.util.List;
import java.util.ServiceLoader;
import javax.imageio.IIOImage;
import javax.imageio.ImageIO;
import javax.imageio.ImageReader;
import javax.imageio.ImageTypeSpecifier;
import javax.imageio.ImageWriteParam;
import javax.imageio.ImageWriter;
import javax.imageio.stream.FileImageInputStream;
import javax.imageio.stream.ImageInputStream;
import javax.imageio.stream.ImageOutputStream;
import javax.imageio.stream.MemoryCacheImageInputStream;
import javax.imageio.stream.MemoryCacheImageOutputStream;
import java.lang.foreign.ValueLayout;
import java.nio.ByteOrder;
import stirling.software.jpdfium.model.ImageFormat;
import stirling.software.jpdfium.spi.ImageCodec;

/**
 * Image encode/decode facade. Prefers the registered {@link ImageCodec}
 * (libvips when {@code jpdfium-vips} is on the classpath) and falls back to
 * {@code javax.imageio} when no codec is present or a format is unsupported.
 *
 * <p>Frames use the bridge layout: 8-byte little-endian {@code [width][height]}
 * header followed by straight R,G,B,A pixels.
 */
public final class ImageCodecs {

    private static final class Holder {
        static final ImageCodec CODEC = load();
    }

    /** A configured image guard rejected the input; never fall back past it. */
    private static final class ImageLimitException extends IOException {
        @Serial
        private static final long serialVersionUID = 1L;

        ImageLimitException(String message) {
            super(message);
        }
    }

    private ImageCodecs() {}

    private static ImageCodec load() {
        try {
            for (ImageCodec codec : ServiceLoader.load(ImageCodec.class)) {
                return codec;
            }
        } catch (Throwable ignored) {
            // A missing or broken provider must never break image conversion.
        }
        return null;
    }

    /** The active codec, or {@code null} when only ImageIO is available. */
    public static ImageCodec codec() {
        return Holder.CODEC;
    }

    /** True when a non-ImageIO codec is registered. */
    public static boolean hasCodec() {
        return Holder.CODEC != null;
    }

    /** Decode every frame of an image file (multi-page TIFF/GIF support, codec, ImageIO fallback). */
    @SuppressWarnings("ReferenceEquality") // default filesystem is a singleton
    public static List<byte[]> decodeFrames(Path path) throws IOException {
        if (limitsActive() && path.getFileSystem() == FileSystems.getDefault()) {
            checkPathImageLimits(path);
        }
        ImageCodec codec = Holder.CODEC;
        if (codec != null) {
            try {
                List<byte[]> frames = codec.decodeFrames(path);
                if (frames != null && !frames.isEmpty()) {
                    return frames;
                }
            } catch (IOException | RuntimeException ignored) {
                // Unsupported by the codec: fall through to ImageIO.
            }
        }

        try (ImageInputStream iis = new FileImageInputStream(path.toFile())) {
            List<BufferedImage> images = readAllImages(iis);
            if (!images.isEmpty()) {
                List<byte[]> frames = new ArrayList<>(images.size());
                for (BufferedImage img : images) {
                    frames.add(frameFromImage(img));
                }
                return frames;
            }
        } catch (ImageLimitException limit) {
            throw limit;
        } catch (Exception ignored) {
            // fall through
        }

        BufferedImage image = readImage(new FileImageInputStream(path.toFile()));
        if (image == null) {
            throw new IOException("Unsupported or corrupt image: " + path);
        }
        List<byte[]> frames = new ArrayList<>(1);
        frames.add(frameFromImage(image));
        return frames;
    }

    /** Decode all frames from in-memory image bytes (supports multi-page TIFF/GIF). */
    public static List<byte[]> decodeFrames(byte[] data) throws IOException {
        if (data == null || data.length == 0) {
            throw new IllegalArgumentException("data must not be null or empty");
        }
        checkFirstImageDimensions(data);
        ImageCodec codec = Holder.CODEC;
        if (codec != null) {
            try {
                List<byte[]> frames = codec.decodeFrames(data);
                if (frames != null && !frames.isEmpty()) {
                    return frames;
                }
            } catch (IOException | RuntimeException ignored) {
                // fall through
            }
        }

        try (InputStream in = new ByteArrayInputStream(data)) {
            List<BufferedImage> images = readAllImages(in);
            if (!images.isEmpty()) {
                List<byte[]> frames = new ArrayList<>(images.size());
                for (BufferedImage img : images) {
                    frames.add(frameFromImage(img));
                }
                return frames;
            }
        } catch (ImageLimitException limit) {
            throw limit;
        } catch (Exception ignored) {
            // fall through
        }

        checkFirstImageDimensions(data);
        BufferedImage image = readImage(
                new MemoryCacheImageInputStream(new ByteArrayInputStream(data)));
        if (image == null) {
            throw new IOException("Unsupported or corrupt image data");
        }
        List<byte[]> frames = new ArrayList<>(1);
        frames.add(frameFromImage(image));
        return frames;
    }

    /** Decode all frames from an InputStream. */
    public static List<byte[]> decodeFrames(InputStream in) throws IOException {
        if (in == null) throw new IllegalArgumentException("in must not be null");
        return decodeFrames(in.readAllBytes());
    }

    /** Decode in-memory image bytes to a single frame (codec first, ImageIO fallback). */
    public static byte[] decodeFrame(byte[] data) throws IOException {
        ImageCodec codec = Holder.CODEC;
        if (codec != null) {
            try {
                return codec.decodeFrame(data);
            } catch (IOException | RuntimeException ignored) {
                // Unsupported by the codec: fall through to ImageIO.
            }
        }
        checkFirstImageDimensions(data);
        BufferedImage image = readImage(
                new MemoryCacheImageInputStream(new ByteArrayInputStream(data)));
        if (image == null) {
            throw new IOException("Unsupported or corrupt image data");
        }
        return frameFromImage(image);
    }

    /** Decode image bytes to a {@link BufferedImage} for the AWT-based API surface. */
    public static BufferedImage decodeImage(byte[] data) throws IOException {
        return imageFromFrame(decodeFrame(data));
    }

    private static BufferedImage readImage(ImageInputStream iis) throws IOException {
        try (ImageInputStream stream = iis) {
            Iterator<ImageReader> readers = ImageIO.getImageReaders(stream);
            if (!readers.hasNext()) {
                return null;
            }
            ImageReader reader = readers.next();
            try {
                reader.setInput(stream, true, true);
                return reader.read(0, reader.getDefaultReadParam());
            } catch (IndexOutOfBoundsException e) {
                throw new IOException("Corrupt or empty image sequence", e);
            } finally {
                reader.dispose();
            }
        }
    }

    /**
     * Checks the declared frame count and dimensions with a throwaway reader
     * before a codec or ImageIO allocates any decoded raster. The actual decode
     * still uses the codec or ImageIO.read so its multi-reader behavior is
     * preserved.
     */
    private static void checkFirstImageDimensions(byte[] data) throws IOException {
        if (!limitsActive()) {
            return;
        }
        try (ImageInputStream iis = new MemoryCacheImageInputStream(new ByteArrayInputStream(data))) {
            if (iis == null) {
                return;
            }
            Iterator<ImageReader> readers = ImageIO.getImageReaders(iis);
            if (!readers.hasNext()) {
                return;
            }
            ImageReader reader = readers.next();
            try {
                // getNumImages(true) requires seekable input; forward-only
                // mode would throw and silently skip the frame-count guard.
                reader.setInput(iis, false, true);
                checkImageDimensions(reader, 0);
                int count = MAX_FRAMES > 0 ? checkedFrameCount(reader) : 1;
                for (int i = 1; i < count; i++) {
                    checkImageDimensions(reader, i);
                }
            } finally {
                reader.dispose();
            }
        } catch (ImageLimitException limit) {
            throw limit;
        } catch (IOException | RuntimeException ignored) {
            // An unreadable header is left to the decoder, as before the guard.
        }
    }

    /** Returns the frame count, rejecting images over the configured limit. */
    private static int checkedFrameCount(ImageReader reader) throws IOException {
        int count = reader.getNumImages(true);
        if (MAX_FRAMES > 0 && count > MAX_FRAMES) {
            throw new ImageLimitException("Image frame count " + count
                    + " exceeds jpdfium.image.max_frames=" + MAX_FRAMES);
        }
        return count;
    }

    /**
     * Checks frame count and first-frame dimensions from a path before a codec
     * or fallback decode, so a file-backed decode cannot bypass the guards by
     * reading the whole file into memory first.
     */
    private static void checkPathImageLimits(Path path) throws IOException {
        try (ImageInputStream iis = new FileImageInputStream(path.toFile())) {
            if (iis == null) {
                return;
            }
            Iterator<ImageReader> readers = ImageIO.getImageReaders(iis);
            if (!readers.hasNext()) {
                return;
            }
            ImageReader reader = readers.next();
            try {
                reader.setInput(iis);
                checkImageDimensions(reader, 0);
                if (MAX_FRAMES > 0) {
                    checkedFrameCount(reader);
                }
            } finally {
                reader.dispose();
            }
        } catch (ImageLimitException limit) {
            throw limit;
        } catch (IOException | RuntimeException ignored) {
            // An unreadable header is left to the decoder, as before the guard.
        }
    }

    private static boolean limitsActive() {
        return MAX_FRAMES > 0 || MAX_IMAGE_DIMENSION > 0 || MAX_IMAGE_PIXELS > 0;
    }

    /** Reads all frames/images from an input stream using standard ImageIO readers. */
    public static List<BufferedImage> readAllImages(InputStream in) throws IOException {
        if (in == null) {
            throw new IOException("Cannot create ImageInputStream from input");
        }
        try (ImageInputStream iis = new MemoryCacheImageInputStream(in)) {
            return readAllImages(iis);
        }
    }

    private static List<BufferedImage> readAllImages(ImageInputStream iis) throws IOException {
        Iterator<ImageReader> readers = ImageIO.getImageReaders(iis);
        if (!readers.hasNext()) {
            throw new IOException("No ImageReader found for image input");
        }
        ImageReader reader = readers.next();
        try {
            reader.setInput(iis);
            int count = checkedFrameCount(reader);
            List<BufferedImage> images = new ArrayList<>(Math.max(1, count));
            for (int i = 0; i < count; i++) {
                checkImageDimensions(reader, i);
                images.add(reader.read(i));
            }
            return images;
        } finally {
            reader.dispose();
        }
    }

    /**
     * Rejects a reader frame whose declared dimensions exceed the configured
     * limits before ImageIO allocates the decoded raster.
     */
    private static void checkImageDimensions(ImageReader reader, int frame) throws IOException {
        int w;
        int h;
        try {
            w = reader.getWidth(frame);
            h = reader.getHeight(frame);
        } catch (IndexOutOfBoundsException e) {
            throw new IOException("Invalid image frame " + frame, e);
        }
        if (w <= 0 || h <= 0) {
            return;
        }
        if (MAX_IMAGE_DIMENSION > 0 && (w > MAX_IMAGE_DIMENSION || h > MAX_IMAGE_DIMENSION)) {
            throw new ImageLimitException("Image dimensions " + w + "x" + h
                    + " exceed jpdfium.image.max_dimension=" + MAX_IMAGE_DIMENSION);
        }
        if (MAX_IMAGE_PIXELS > 0 && (long) w * h > MAX_IMAGE_PIXELS) {
            throw new ImageLimitException("Image pixels " + ((long) w * h)
                    + " exceed jpdfium.image.max_pixels=" + MAX_IMAGE_PIXELS);
        }
    }

    /** Writes multiple images as a sequence of frames to a TIFF output stream. */
    public static void writeMultiPageTiff(List<BufferedImage> images, OutputStream output, float quality)
            throws IOException {
        if (images == null || images.isEmpty()) {
            throw new IllegalArgumentException("At least one image is required for multi-page TIFF");
        }
        ImageCodec codec = Holder.CODEC;
        if (codec != null && codec.canEncodeMultiPageTiff()) {
            TrackingOutputStream tracked = new TrackingOutputStream(output);
            try {
                codec.encodeMultiPageTiff(images, tracked, quality);
                return;
            } catch (RuntimeException e) {
                if (tracked.written) {
                    // The stream already saw bytes; retrying ImageIO on the
                    // same stream could append a second partial TIFF.
                    throw e;
                }
                // Codec declined or failed before touching the stream: fall
                // through to ImageIO.
            }
        }
        Iterator<ImageWriter> writers = ImageIO.getImageWritersByFormatName("tiff");
        if (!writers.hasNext()) {
            writers = ImageIO.getImageWritersByFormatName("TIFF");
        }
        if (!writers.hasNext()) {
            throw new IOException("No TIFF encoder available. Add com.stirling:jpdfium-vips or a TIFF ImageIO plugin.");
        }
        ImageWriter writer = writers.next();
        try (ImageOutputStream ios = new MemoryCacheImageOutputStream(output)) {
            writer.setOutput(ios);
            ImageWriteParam param = writer.getDefaultWriteParam();
            if (param.canWriteCompressed()) {
                param.setCompressionMode(ImageWriteParam.MODE_EXPLICIT);
                String[] types = param.getCompressionTypes();
                if (types != null && types.length > 0) {
                    String chosen = null;
                    for (String t : types) {
                        if ("Deflate".equalsIgnoreCase(t) || "ZLib".equalsIgnoreCase(t)) {
                            chosen = t;
                            break;
                        }
                    }
                    if (chosen == null) chosen = types[0];
                    param.setCompressionType(chosen);
                    if (param.canWriteProgressive()) {
                        param.setProgressiveMode(ImageWriteParam.MODE_DISABLED);
                    }
                }
                if (quality >= 0.0f && quality <= 1.0f) {
                    try {
                        param.setCompressionQuality(quality);
                    } catch (UnsupportedOperationException _) {
                        // writer has no explicit quality; keep the default
                    }
                }
            }
            writer.prepareWriteSequence(null);
            for (BufferedImage image : images) {
                writer.writeToSequence(new IIOImage(image, null, null), param);
            }
            writer.endWriteSequence();
        } finally {
            writer.dispose();
        }
    }

    /** True when {@code format} can be encoded by the codec or ImageIO. */
    public static boolean canEncode(ImageFormat format) {
        ImageCodec codec = Holder.CODEC;
        return (codec != null && codec.canEncode(format))
                || ImageIO.getImageWritersByFormatName(format.extension()).hasNext();
    }

    /** Direct rendered page view encoding (codec first, ImageIO fallback). */
    public static byte[] encodeView(RenderedPageView view, ImageFormat format, int quality) throws IOException {
        return encodeView(view, format, quality, Holder.CODEC);
    }

    static byte[] encodeView(RenderedPageView view, ImageFormat format, int quality, ImageCodec codec)
            throws IOException {
        if (codec != null && codec.canEncode(format)) {
            try {
                return codec.encodeView(view, format, quality);
            } catch (RuntimeException _) {
                byte[] normalized = tryEncodePaddedViewWithCodec(view, format, quality, codec);
                if (normalized != null) {
                    return normalized;
                }
            }
        }
        return encodeFallbackView(view, format, quality);
    }

    /** Direct rendered page view to file encoding (codec first, ImageIO fallback). */
    public static void encodeViewToFile(RenderedPageView view, Path output, ImageFormat format, int quality) throws IOException {
        encodeViewToFile(view, output, format, quality, Holder.CODEC);
    }

    static void encodeViewToFile(
            RenderedPageView view, Path output, ImageFormat format, int quality, ImageCodec codec)
            throws IOException {
        if (codec != null && codec.canEncode(format)) {
            try {
                codec.encodeViewToFile(view, output, format, quality);
                return;
            } catch (RuntimeException _) {
                byte[] normalized = tryEncodePaddedViewWithCodec(view, format, quality, codec);
                if (normalized != null) {
                    Files.write(output, normalized);
                    return;
                }
            }
        }
        Files.write(output, encodeFallbackView(view, format, quality));
    }

    private static byte[] tryEncodePaddedViewWithCodec(
            RenderedPageView view, ImageFormat format, int quality, ImageCodec codec)
            throws IOException {
        if (view.isTight()) {
            return null;
        }
        byte[] frame = normalizeViewToRgbaFrame(view);
        try {
            return codec.encodeFrame(frame, format, quality);
        } catch (IOException | RuntimeException _) {
            return null;
        }
    }

    private static void validateView(RenderedPageView view) {
        int width = view.width();
        int height = view.height();
        if (width <= 0 || height <= 0) {
            throw new IllegalArgumentException(
                    "Invalid frame dimensions or payload length: " + width + "x" + height);
        }
        validateImageLimits(width, height);
        int stride = view.stride();
        int bands = view.bands();
        long rowBytes = (long) width * bands;
        long capacity = view.pixels().byteSize();
        if (stride <= 0 || rowBytes <= 0 || rowBytes > Integer.MAX_VALUE || stride < rowBytes
                || (long) (height - 1) * stride + rowBytes > capacity) {
            throw new IllegalArgumentException("Invalid view stride " + stride);
        }
        if (bands < 3) {
            throw new IllegalArgumentException("Unsupported view bands " + bands);
        }
    }

    private static byte[] normalizeViewToRgbaFrame(RenderedPageView view) {
        validateView(view);
        int width = view.width();
        int height = view.height();
        if (8L + (long) width * height * 4L > Integer.MAX_VALUE) {
            throw new IllegalArgumentException("Image too large: " + width + "x" + height);
        }
        byte[] frame = new byte[8 + width * height * 4];
        writeLeInt32(frame, 0, width);
        writeLeInt32(frame, 4, height);
        int stride = view.stride();
        int bands = view.bands();
        PixelFormat pixelFormat = view.format();
        boolean bgr = pixelFormat == PixelFormat.BGRA || pixelFormat == PixelFormat.BGRA_PREMUL;
        var pixels = view.pixels();
        for (int y = 0; y < height; y++) {
            long row = (long) y * stride;
            int outRow = 8 + y * width * 4;
            for (int x = 0; x < width; x++) {
                long off = row + (long) x * bands;
                int c0 = pixels.get(ValueLayout.JAVA_BYTE, off) & 0xFF;
                int c1 = pixels.get(ValueLayout.JAVA_BYTE, off + 1) & 0xFF;
                int c2 = pixels.get(ValueLayout.JAVA_BYTE, off + 2) & 0xFF;
                int a = bands >= 4 ? pixels.get(ValueLayout.JAVA_BYTE, off + 3) & 0xFF : 0xFF;
                int out = outRow + x * 4;
                frame[out] = (byte) (bgr ? c2 : c0);
                frame[out + 1] = (byte) c1;
                frame[out + 2] = (byte) (bgr ? c0 : c2);
                frame[out + 3] = (byte) a;
            }
        }
        return frame;
    }

    private static byte[] encodeFallbackView(RenderedPageView view, ImageFormat format, int quality) throws IOException {
        validateView(view);
        int width = view.width();
        int height = view.height();
        int stride = view.stride();
        int bands = view.bands();
        boolean hasAlpha = format.supportsTransparency();
        BufferedImage img = new BufferedImage(
                width, height, hasAlpha ? BufferedImage.TYPE_INT_ARGB : BufferedImage.TYPE_INT_RGB);
        int[] dst = ((DataBufferInt) img.getRaster().getDataBuffer()).getData();
        PixelFormat pixelFormat = view.format();
        boolean bgr = pixelFormat == PixelFormat.BGRA || pixelFormat == PixelFormat.BGRA_PREMUL;
        var pixels = view.pixels();
        if (bands == 4) {
            var pixelLayout = ValueLayout.JAVA_INT_UNALIGNED
                    .withOrder(ByteOrder.LITTLE_ENDIAN);
            for (int y = 0; y < height; y++) {
                long row = (long) y * stride;
                int out = y * width;
                for (int x = 0; x < width; x++) {
                    int value = pixels.get(pixelLayout, row + (long) x * 4);
                    int argb;
                    if (bgr) {
                        argb = value;
                    } else {
                        argb = (value & 0xFF000000)
                                | ((value & 0xFF) << 16)
                                | (value & 0xFF00)
                                | ((value >>> 16) & 0xFF);
                    }
                    dst[out + x] = hasAlpha ? argb : flattenForOpaque(argb);
                }
            }
        } else {
            for (int y = 0; y < height; y++) {
                long row = (long) y * stride;
                int out = y * width;
                for (int x = 0; x < width; x++) {
                    long off = row + (long) x * bands;
                    int c0 = pixels.get(ValueLayout.JAVA_BYTE, off) & 0xFF;
                    int c1 = pixels.get(ValueLayout.JAVA_BYTE, off + 1) & 0xFF;
                    int c2 = pixels.get(ValueLayout.JAVA_BYTE, off + 2) & 0xFF;
                    int a = bands >= 4
                            ? pixels.get(ValueLayout.JAVA_BYTE, off + 3) & 0xFF
                            : 255;
                    int r = bgr ? c2 : c0;
                    int b = bgr ? c0 : c2;
                    int argb = (a << 24) | (r << 16) | (c1 << 8) | b;
                    dst[out + x] = hasAlpha ? argb : flattenForOpaque(argb);
                }
            }
        }
        return imageIoEncode(img, format, quality);
    }

    private static int flattenForOpaque(int argb) {
        int a = (argb >>> 24) & 0xFF;
        int r = (argb >> 16) & 0xFF;
        int g = (argb >> 8) & 0xFF;
        int b = argb & 0xFF;
        if (a == 0) {
            r = 255;
            g = 255;
            b = 255;
        } else if (a != 255) {
            r = (r * a + 255 * (255 - a)) / 255;
            g = (g * a + 255 * (255 - a)) / 255;
            b = (b * a + 255 * (255 - a)) / 255;
        }
        return 0xFF000000 | (r << 16) | (g << 8) | b;
    }

    /** Direct RGBA frame encoding (codec first, ImageIO fallback). */
    public static byte[] encodeFrame(byte[] frame, ImageFormat format, int quality) throws IOException {
        ImageCodec codec = Holder.CODEC;
        if (codec != null && codec.canEncode(format)) {
            try {
                return codec.encodeFrame(frame, format, quality);
            } catch (RuntimeException _) {
                // fall through to the ImageIO fallback
            }
        }
        boolean needAlpha = format.supportsTransparency();
        return encode(imageFromFrame(frame, needAlpha), format, quality);
    }

    /** Encode an image (codec first, ImageIO fallback). */
    public static byte[] encode(BufferedImage image, ImageFormat format, int quality)
            throws IOException {
        ImageCodec codec = Holder.CODEC;
        if (codec != null && codec.canEncode(format)) {
            try {
                return codec.encodeFrame(frameFromImage(image), format, quality);
            } catch (RuntimeException _) {
                // fall through to the ImageIO fallback
            }
        }
        return imageIoEncode(image, format, quality);
    }

    /** Straight ImageIO encoding path, used as the fallback. */
    private static byte[] imageIoEncode(BufferedImage image, ImageFormat format, int quality)
            throws IOException {
        BufferedImage source = image;
        long estimate = (long) source.getWidth() * source.getHeight();
        int initial = (int) Math.min(16L * 1024 * 1024, Math.max(4096L, estimate));
        ByteArrayOutputStream baos = new ByteArrayOutputStream(initial);

        if (format == ImageFormat.JPEG || format == ImageFormat.WEBP) {
            // JPEG/WEBP don't support alpha channels; composite over white if needed
            if (source.getColorModel().hasAlpha()) {
                source = flattenAlpha(source);
            }
            Iterator<ImageWriter> writers =
                    ImageIO.getImageWritersByFormatName(format.extension());
            if (writers.hasNext()) {
                ImageWriter writer = writers.next();
                try {
                    ImageWriteParam param = writer.getDefaultWriteParam();
                    param.setCompressionMode(ImageWriteParam.MODE_EXPLICIT);
                    param.setCompressionQuality(Math.clamp(quality / 100.0f, 0f, 1f));
                    try (ImageOutputStream ios = new MemoryCacheImageOutputStream(baos)) {
                        writer.setOutput(ios);
                        writer.write(null, new IIOImage(source, null, null), param);
                    }
                } finally {
                    writer.dispose();
                }
                return baos.toByteArray();
            }
        }

        Iterator<ImageWriter> writers = ImageIO.getImageWriters(
                ImageTypeSpecifier.createFromRenderedImage(source), format.extension());
        if (!writers.hasNext()) {
            throw new IOException("No ImageIO writer found for format: " + format.extension()
                    + (format == ImageFormat.WEBP
                            ? ". WebP writing requires a WebP ImageIO plugin with write support"
                            : ""));
        }
        ImageWriter writer = writers.next();
        try (ImageOutputStream ios = new MemoryCacheImageOutputStream(baos)) {
            writer.setOutput(ios);
            writer.write(null, new IIOImage(source, null, null), writer.getDefaultWriteParam());
        } finally {
            writer.dispose();
        }
        return baos.toByteArray();
    }

    /** Convert a {@link BufferedImage} to a bridge RGBA frame (header + pixels). */
    public static byte[] frameFromImage(BufferedImage img) {
        int w = img.getWidth();
        int h = img.getHeight();
        if (w <= 0 || h <= 0 || 8L + (long) w * h * 4L > Integer.MAX_VALUE) {
            throw new IllegalArgumentException("Image too large: " + w + "x" + h);
        }
        validateImageLimits(w, h);
        byte[] rgba = new byte[8 + w * h * 4];
        writeLeInt32(rgba, 0, w);
        writeLeInt32(rgba, 4, h);

        if ((img.getType() == BufferedImage.TYPE_INT_ARGB || img.getType() == BufferedImage.TYPE_INT_RGB)
                && img.getRaster().getSampleModel() instanceof SinglePixelPackedSampleModel sppsm
                && sppsm.getScanlineStride() == w
                && img.getRaster().getDataBuffer() instanceof DataBufferInt dbi
                && dbi.getOffset() == 0
                && img.getRaster().getMinX() == 0
                && img.getRaster().getMinY() == 0
                && dbi.getData().length >= w * h) {
            int[] pixels = dbi.getData();
            boolean hasAlpha = (img.getType() == BufferedImage.TYPE_INT_ARGB);
            int totalPixels = w * h;
            for (int i = 0; i < totalPixels; i++) {
                int p = pixels[i];
                int off = 8 + i * 4;
                rgba[off] = (byte) ((p >> 16) & 0xFF);
                rgba[off + 1] = (byte) ((p >> 8) & 0xFF);
                rgba[off + 2] = (byte) (p & 0xFF);
                rgba[off + 3] = hasAlpha ? (byte) ((p >> 24) & 0xFF) : (byte) 0xFF;
            }
            return rgba;
        }

        int[] rowPixels = new int[w];
        for (int y = 0; y < h; y++) {
            img.getRGB(0, y, w, 1, rowPixels, 0, w);
            int rowOffset = 8 + y * w * 4;
            for (int x = 0; x < w; x++) {
                int p = rowPixels[x];
                int off = rowOffset + x * 4;
                rgba[off] = (byte) ((p >> 16) & 0xFF);
                rgba[off + 1] = (byte) ((p >> 8) & 0xFF);
                rgba[off + 2] = (byte) (p & 0xFF);
                rgba[off + 3] = (byte) ((p >> 24) & 0xFF);
            }
        }
        return rgba;
    }

    /** Image guards, unlimited by default; restart the JVM to change them. */
    public static final long MAX_IMAGE_PIXELS = validatedLong("jpdfium.image.max_pixels", 0L);
    public static final int MAX_IMAGE_DIMENSION = validatedInt("jpdfium.image.max_dimension", 0);
    /** Maximum number of ImageIO frames; 0 means unlimited. */
    public static final int MAX_FRAMES = validatedInt("jpdfium.image.max_frames", 0);

    private static long validatedLong(String key, long def) {
        long v = Long.getLong(key, def);
        if (v < 0) throw new IllegalStateException("invalid " + key + "=" + v + " (use 0 for unlimited)");
        return v;
    }

    private static int validatedInt(String key, int def) {
        int v = Integer.getInteger(key, def);
        if (v < 0) throw new IllegalStateException("invalid " + key + "=" + v + " (use 0 for unlimited)");
        return v;
    }

    /** Convert a bridge RGBA frame to a {@link BufferedImage} (TYPE_INT_ARGB). */
    public static BufferedImage imageFromFrame(byte[] frame) {
        return imageFromFrame(frame, true);
    }

    private static void validateImageLimits(int w, int h) {
        if (MAX_IMAGE_DIMENSION > 0 && (w > MAX_IMAGE_DIMENSION || h > MAX_IMAGE_DIMENSION)) {
            throw new IllegalArgumentException(
                    "Invalid frame dimensions or payload length: " + w + "x" + h
                            + " exceeds jpdfium.image.max_dimension=" + MAX_IMAGE_DIMENSION);
        }
        if (MAX_IMAGE_PIXELS > 0 && (long) w * h > MAX_IMAGE_PIXELS) {
            throw new IllegalArgumentException(
                    "Invalid frame dimensions or payload length: " + w + "x" + h
                            + " exceeds jpdfium.image.max_pixels=" + MAX_IMAGE_PIXELS);
        }
    }

    /** Convert a bridge RGBA frame to a {@link BufferedImage} with explicit alpha retention. */
    public static BufferedImage imageFromFrame(byte[] frame, boolean hasAlpha) {
        if (frame == null || frame.length < 8) {
            throw new IllegalArgumentException("Frame must contain an 8-byte header");
        }
        int w = readLeInt32(frame, 0);
        int h = readLeInt32(frame, 4);
        if (w <= 0 || h <= 0 || (long) w * h * 4L > frame.length - 8L) {
            throw new IllegalArgumentException("Invalid frame dimensions or payload length: " + w + "x" + h);
        }
        validateImageLimits(w, h);
        int imageType = hasAlpha ? BufferedImage.TYPE_INT_ARGB : BufferedImage.TYPE_INT_RGB;
        BufferedImage image = new BufferedImage(w, h, imageType);
        int[] pixels = ((DataBufferInt) image.getRaster().getDataBuffer()).getData();
        int total = w * h;
        if (hasAlpha) {
            for (int i = 0; i < total; i++) {
                int off = 8 + i * 4;
                int r = frame[off] & 0xFF;
                int g = frame[off + 1] & 0xFF;
                int b = frame[off + 2] & 0xFF;
                int a = frame[off + 3] & 0xFF;
                pixels[i] = (a << 24) | (r << 16) | (g << 8) | b;
            }
        } else {
            for (int i = 0; i < total; i++) {
                int off = 8 + i * 4;
                int r = frame[off] & 0xFF;
                int g = frame[off + 1] & 0xFF;
                int b = frame[off + 2] & 0xFF;
                int a = frame[off + 3] & 0xFF;
                if (a == 0) {
                    r = 255;
                    g = 255;
                    b = 255;
                } else if (a != 255) {
                    r = (r * a + 255 * (255 - a)) / 255;
                    g = (g * a + 255 * (255 - a)) / 255;
                    b = (b * a + 255 * (255 - a)) / 255;
                }
                pixels[i] = 0xFF000000 | (r << 16) | (g << 8) | b;
            }
        }
        return image;
    }

    /** Composite a translucent image over white (JPEG/WEBP have no alpha). */
    private static BufferedImage flattenAlpha(BufferedImage src) {
        BufferedImage out = new BufferedImage(
                src.getWidth(), src.getHeight(), BufferedImage.TYPE_INT_RGB);
        Graphics2D g = out.createGraphics();
        try {
            g.setColor(Color.WHITE);
            g.fillRect(0, 0, out.getWidth(), out.getHeight());
            g.drawImage(src, 0, 0, null);
        } finally {
            g.dispose();
        }
        return out;
    }

    private static void writeLeInt32(byte[] buf, int off, int value) {
        buf[off] = (byte) (value & 0xFF);
        buf[off + 1] = (byte) ((value >> 8) & 0xFF);
        buf[off + 2] = (byte) ((value >> 16) & 0xFF);
        buf[off + 3] = (byte) ((value >> 24) & 0xFF);
    }

    private static int readLeInt32(byte[] buf, int off) {
        return (buf[off] & 0xFF) | ((buf[off + 1] & 0xFF) << 8)
                | ((buf[off + 2] & 0xFF) << 16) | ((buf[off + 3] & 0xFF) << 24);
    }

    private static final class TrackingOutputStream extends FilterOutputStream {
        private boolean written;

        TrackingOutputStream(OutputStream out) {
            super(out);
        }

        @Override
        public void write(int b) throws IOException {
            written = true;
            super.write(b);
        }

        @Override
        public void write(byte[] b, int off, int len) throws IOException {
            written = true;
            // FilterOutputStream.write(byte[], int, int) writes one byte at a
            // time; preserve the caller's bulk write on the underlying stream.
            out.write(b, off, len);
        }
    }
}
