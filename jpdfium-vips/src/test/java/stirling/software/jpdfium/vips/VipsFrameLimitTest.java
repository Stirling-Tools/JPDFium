package stirling.software.jpdfium.vips;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertTrue;
import static org.junit.jupiter.api.Assumptions.assumeTrue;

import java.nio.file.Path;
import java.util.List;

import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

class VipsFrameLimitTest {

    @Test
    void enforcesMaxFramesOnSingleFrameCodecDecode(@TempDir Path tempDir) throws Exception {
        assumeTrue(VipsAvailability.isAvailable(), "libvips unavailable");
        SubprocessTestSupport.Result result =
                SubprocessTestSupport.run(
                        tempDir,
                        VipsFrameLimitProbe.class.getName(),
                        List.of("-Djpdfium.image.max_frames=1"),
                        List.of());
        assertEquals(0, result.exitCode(), result.diagnostics());
        assertTrue(result.stdout().contains("ok"), result.diagnostics());
    }
}
