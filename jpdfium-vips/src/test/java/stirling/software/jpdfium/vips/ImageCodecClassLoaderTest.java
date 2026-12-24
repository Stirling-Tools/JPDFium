package stirling.software.jpdfium.vips;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.nio.file.Path;
import java.util.List;

import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

class ImageCodecClassLoaderTest {

    @Test
    void discoversCodecWhenContextClassLoaderCannotSeeTheApplication(@TempDir Path tempDir)
            throws Exception {
        SubprocessTestSupport.Result result =
                SubprocessTestSupport.run(
                        tempDir, CodecDiscoveryProbe.class.getName(), List.of(), List.of());
        assertEquals(0, result.exitCode(), result.diagnostics());
        assertTrue(result.stdout().contains("codec=libvips"), result.diagnostics());
    }
}
