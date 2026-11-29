package stirling.software.jpdfium;

import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Path;
import java.util.Objects;

/** Reads classpath fixtures and closes the stream. */
public final class TestResources {

    private TestResources() {}

    /**
     * Reads a resource relative to {@code anchor}.
     *
     * @param anchor class whose classloader resolves the resource
     * @param path absolute classpath resource path
     * @return the resource bytes
     * @throws IOException if reading fails
     */
    public static byte[] read(Class<?> anchor, String path) throws IOException {
        try (InputStream in = anchor.getResourceAsStream(path)) {
            if (in == null) {
                throw new IllegalArgumentException("missing test resource " + path);
            }
            return in.readAllBytes();
        }
    }

    /** File name of a path that must not be a filesystem root. */
    public static String fileName(Path path) {
        return Objects.requireNonNull(path.getFileName(), "path has no file name").toString();
    }
}
