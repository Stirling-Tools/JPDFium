package stirling.software.jpdfium.vips;

import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.Objects;
import java.util.concurrent.TimeUnit;

final class SubprocessTestSupport {

    record Result(int exitCode, List<String> stdout, String diagnostics) {}

    private SubprocessTestSupport() {}

    static Result run(Path tempDir, String mainClass, List<String> jvmArgs, List<String> args)
            throws Exception {
        String classpath = System.getProperty("jpdfium.test.runtimeClasspath");
        assertNotNull(classpath, "test runtime classpath system property must be configured");

        Path stdout = tempDir.resolve(mainClass + ".stdout");
        Path stderr = tempDir.resolve(mainClass + ".stderr");
        Path java = Path.of(System.getProperty("java.home"), "bin", "java");
        List<String> command = new ArrayList<>();
        command.add(java.toString());
        command.addAll(jvmArgs);
        command.add("-cp");
        command.add(classpath);
        command.add(mainClass);
        command.addAll(args);
        Process process = new ProcessBuilder(command)
                .redirectOutput(stdout.toFile())
                .redirectError(stderr.toFile())
                .start();

        Result result = null;
        Throwable failure = null;
        boolean succeeded = false;
        boolean terminated = false;
        try {
            boolean exited = process.waitFor(30, TimeUnit.SECONDS);
            String diagnostics = diagnostics(stdout, stderr);
            assertTrue(exited, "probe JVM did not exit: " + diagnostics);
            int exitCode = process.exitValue();
            List<String> lines = Files.readAllLines(stdout, StandardCharsets.UTF_8);
            result = new Result(exitCode, lines, diagnostics);
            succeeded = true;
        } catch (IOException | InterruptedException | RuntimeException | Error e) {
            failure = e;
        } finally {
            if (!succeeded && process.isAlive()) {
                process.destroyForcibly();
            }
            try {
                terminated = process.waitFor(5, TimeUnit.SECONDS);
            } catch (InterruptedException cleanupInterrupted) {
                Thread.currentThread().interrupt();
                if (failure == null) {
                    failure = cleanupInterrupted;
                } else {
                    failure.addSuppressed(cleanupInterrupted);
                }
            }
        }
        if (!terminated) {
            AssertionError error = new AssertionError("probe JVM did not terminate");
            if (failure != null) {
                error.addSuppressed(failure);
            }
            throw error;
        }
        if (failure instanceof IOException io) throw io;
        if (failure instanceof InterruptedException interrupted) throw interrupted;
        if (failure instanceof RuntimeException runtime) throw runtime;
        if (failure instanceof Error error) throw error;
        return Objects.requireNonNull(result, "probe JVM produced no result");
    }

    private static String diagnostics(Path stdout, Path stderr) {
        return "stdout:\n" + read(stdout) + "\nstderr:\n" + read(stderr);
    }

    private static String read(Path path) {
        try {
            return Files.readString(path, StandardCharsets.UTF_8);
        } catch (IOException e) {
            return "<unreadable: " + e + ">";
        }
    }
}
