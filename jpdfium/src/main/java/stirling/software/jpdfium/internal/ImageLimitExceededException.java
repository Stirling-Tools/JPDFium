package stirling.software.jpdfium.internal;

import java.io.Serial;

/**
 * Signals that an image exceeded a configured {@code jpdfium.image.*} limit.
 *
 * <p>Raised by codec implementations that check their format's header without
 * going through the ImageIO path; {@link ImageCodecs} converts it to the
 * {@code IOException} contract of the public decode methods.
 */
public final class ImageLimitExceededException extends IllegalArgumentException {

    @Serial
    private static final long serialVersionUID = 1L;

    public ImageLimitExceededException(String message) {
        super(message);
    }
}
