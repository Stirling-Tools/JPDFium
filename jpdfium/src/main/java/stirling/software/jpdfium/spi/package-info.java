/**
 * Service provider interface for pluggable image codecs.
 *
 * <p>An {@link ImageCodec} registered through {@link ServiceLoader} becomes the
 * default encoder and decoder. The {@code jpdfium-vips} module provides a
 * libvips-backed implementation that adds HEIC, HEIF, AVIF, JXL, JPEG 2000,
 * and plugin-free WebP writes. Without one, JPDFium falls back to
 * {@code javax.imageio}.
 *
 * @see ImageCodec
 */
package stirling.software.jpdfium.spi;

import java.util.ServiceLoader;
