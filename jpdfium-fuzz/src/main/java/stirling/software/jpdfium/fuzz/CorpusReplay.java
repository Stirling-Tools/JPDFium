package stirling.software.jpdfium.fuzz;

import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Comparator;
import java.util.stream.Stream;

/** Replays a Jazzer corpus through the edit target and prints the active file. */
public final class CorpusReplay {

    private CorpusReplay() {}

    public static void main(String[] args) throws Exception {
        if (args.length != 1) {
            throw new IllegalArgumentException("usage: CorpusReplay <corpus-dir>");
        }
        try (Stream<Path> files = Files.list(Path.of(args[0]))) {
            for (Path file : files.sorted(Comparator.comparing(Path::toString)).toList()) {
                if (!Files.isRegularFile(file)) continue;
                System.out.println("RUN " + file.getFileName());
                System.out.flush();
                byte[] data = Files.readAllBytes(file);
                try {
                    PdfEditFuzzTarget.fuzzerTestOneInput(data);
                } catch (Throwable t) {
                    System.out.println("THROW " + t);
                }
            }
        }
    }
}
