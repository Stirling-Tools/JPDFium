package stirling.software.jpdfium.model;

import java.awt.image.BufferedImage;
import java.awt.image.DataBufferByte;
import java.awt.image.DataBufferInt;
import java.awt.Graphics2D;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.VarHandle;
import java.nio.ByteOrder;

/**
 * Rendered RGBA pixel buffer.
 *
 * <p>{@code rgba} must contain at least {@code 4L * width * height} bytes in row-major
 * {@code R, G, B, A} order for image conversion methods.
 */
public record RenderResult(int width, int height, byte[] rgba) {

    /**
     * Reads four RGBA bytes as one big-endian int: {@code 0xRRGGBBAA}. A single
     * {@link Integer#rotateRight(int, int)} then yields {@code 0xAARRGGBB}.
     */
    private static final VarHandle INT_BE =
            MethodHandles.byteArrayViewVarHandle(int[].class, ByteOrder.BIG_ENDIAN);


    /**
     * Converts the RGBA bytes into a {@link BufferedImage} of type {@link BufferedImage#TYPE_INT_ARGB}.
     *
     * <p>Writes directly into the raster's backing {@link DataBufferInt} array, avoiding
     * intermediate array allocations and {@link BufferedImage#setRGB} overhead.
     */
    public BufferedImage toBufferedImage() {
        return toBufferedImage(true);
    }

    /**
     * Converts the RGBA bytes into a {@link BufferedImage} with optional alpha channel.
     *
     * @param hasAlpha true for {@link BufferedImage#TYPE_INT_ARGB}, false for {@link BufferedImage#TYPE_INT_RGB}
     */
    public BufferedImage toBufferedImage(boolean hasAlpha) {
        int len = requireRgbaPixels();
        int type = hasAlpha ? BufferedImage.TYPE_INT_ARGB : BufferedImage.TYPE_INT_RGB;
        BufferedImage img = new BufferedImage(width, height, type);
        int[] pixels = ((DataBufferInt) img.getRaster().getDataBuffer()).getData();
        if (hasAlpha) {
            for (int i = 0, offset = 0; i < len; i++, offset += 4) {
                // Big-endian RGBA bytes = 0xRRGGBBAA; rotate right by 8 -> 0xAARRGGBB.
                int px = (int) INT_BE.get(rgba, offset);
                pixels[i] = Integer.rotateRight(px, 8);
            }
        } else {
            for (int i = 0, offset = 0; i < len; i++, offset += 4) {
                // Drop alpha (low byte): 0xRRGGBBAA >>> 8 == 0x00RRGGBB.
                int px = (int) INT_BE.get(rgba, offset);
                pixels[i] = px >>> 8;
            }
        }
        return img;
    }

    /**
     * Converts the RGBA bytes into a {@link BufferedImage} with the specified {@link ColorType}.
     *
     * <p>Fast-paths {@link ColorType#GRAY} and {@link ColorType#BINARY} by directly writing
     * into the target raster byte buffers, avoiding intermediate RGB image allocations.
     *
     * @param colorType color type (RGB, ARGB, GRAY, BINARY)
     * @return BufferedImage
     */
    public BufferedImage toBufferedImage(ColorType colorType) {
        if (colorType == null || colorType == ColorType.RGB) {
            return toBufferedImage(false);
        }
        if (colorType == ColorType.ARGB) {
            return toBufferedImage(true);
        }
        if (colorType == ColorType.GRAY) {
            int total = requireRgbaPixels();
            BufferedImage grayImg = new BufferedImage(width, height, BufferedImage.TYPE_BYTE_GRAY);
            byte[] grayPixels = ((DataBufferByte) grayImg.getRaster().getDataBuffer()).getData();
            for (int i = 0, off = 0; i < total; i++, off += 4) {
                int px = (int) INT_BE.get(rgba, off);
                int r = px >>> 24;
                int g = (px >>> 16) & 0xFF;
                int b = (px >>> 8) & 0xFF;
                grayPixels[i] = (byte) ((r * 77 + g * 150 + b * 29) >> 8);
            }
            return grayImg;
        }
        if (colorType == ColorType.BINARY) {
            requireRgbaPixels();
            BufferedImage binImg = new BufferedImage(width, height, BufferedImage.TYPE_BYTE_BINARY);
            byte[] binData = ((DataBufferByte) binImg.getRaster().getDataBuffer()).getData();
            int lineBytes = (width + 7) / 8;
            for (int y = 0; y < height; y++) {
                int lineOff = y * lineBytes;
                int off = y * width * 4;
                for (int x = 0; x < width; x++, off += 4) {
                    int px = (int) INT_BE.get(rgba, off);
                    int r = px >>> 24;
                    int g = (px >>> 16) & 0xFF;
                    int b = (px >>> 8) & 0xFF;
                    int lum = (r * 77 + g * 150 + b * 29) >> 8;
                    if (lum > 128) {
                        binData[lineOff + (x >> 3)] |= (byte) (0x80 >> (x & 7));
                    }
                }
            }
            return binImg;
        }
        BufferedImage rgb = toBufferedImage(false);
        BufferedImage out = new BufferedImage(width, height, colorType.bufferedImageType());
        Graphics2D g = out.createGraphics();
        try {
            g.drawImage(rgb, 0, 0, null);
        } finally {
            g.dispose();
        }
        return out;
    }

    private int requireRgbaPixels() {
        if (width < 0 || height < 0) {
            throw new IllegalArgumentException("negative dimensions: " + width + "x" + height);
        }
        int pixels = Math.multiplyExact(width, height);
        long needed = (long) pixels * 4L;
        if (rgba.length < needed) {
            throw new ArrayIndexOutOfBoundsException(
                    "rgba length " + rgba.length + " < required " + needed);
        }
        return pixels;
    }

    /**
     * Converts to an 8-byte LE header + RGBA byte array for direct codec encoding.
     */
    public byte[] toFrame() {
        return toFrame(true);
    }

    /**
     * Converts to an 8-byte LE header + RGBA byte array, optionally flattening over white.
     */
    public byte[] toFrame(boolean hasAlpha) {
        return toFrame(hasAlpha, ColorType.RGB);
    }

    /**
     * Converts to an 8-byte LE header + RGBA byte array, applying optional alpha flattening
     * and grayscale/binary luminance mapping for maximum compression efficiency.
     */
    public byte[] toFrame(boolean hasAlpha, ColorType colorType) {
        byte[] frame = new byte[8 + rgba.length];
        frame[0] = (byte) (width & 0xFF);
        frame[1] = (byte) ((width >> 8) & 0xFF);
        frame[2] = (byte) ((width >> 16) & 0xFF);
        frame[3] = (byte) ((width >> 24) & 0xFF);
        frame[4] = (byte) (height & 0xFF);
        frame[5] = (byte) ((height >> 8) & 0xFF);
        frame[6] = (byte) ((height >> 16) & 0xFF);
        frame[7] = (byte) ((height >> 24) & 0xFF);
        boolean isGray = (colorType == ColorType.GRAY || colorType == ColorType.BINARY);
        int len = width * height;
        for (int i = 0; i < len; i++) {
            int srcOff = i * 4;
            int dstOff = 8 + srcOff;
            int r = rgba[srcOff] & 0xFF;
            int g = rgba[srcOff + 1] & 0xFF;
            int b = rgba[srcOff + 2] & 0xFF;
            int a = rgba[srcOff + 3] & 0xFF;

            if (!hasAlpha) {
                if (a == 0) {
                    r = 255;
                    g = 255;
                    b = 255;
                } else if (a != 255) {
                    r = (r * a + 255 * (255 - a)) / 255;
                    g = (g * a + 255 * (255 - a)) / 255;
                    b = (b * a + 255 * (255 - a)) / 255;
                }
                a = 255;
            }

            if (isGray) {
                int gray = (r * 77 + g * 150 + b * 29) >> 8;
                if (colorType == ColorType.BINARY) {
                    gray = gray > 128 ? 255 : 0;
                }
                r = gray;
                g = gray;
                b = gray;
            }

            frame[dstOff] = (byte) r;
            frame[dstOff + 1] = (byte) g;
            frame[dstOff + 2] = (byte) b;
            frame[dstOff + 3] = (byte) a;
        }
        return frame;
    }
}
