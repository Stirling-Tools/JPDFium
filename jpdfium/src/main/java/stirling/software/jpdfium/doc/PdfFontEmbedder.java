package stirling.software.jpdfium.doc;

import java.lang.ref.WeakReference;
import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.FileVisitResult;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.SimpleFileVisitor;
import java.nio.file.StandardCopyOption;
import java.nio.file.attribute.BasicFileAttributes;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Arrays;
import java.util.Comparator;
import java.util.HashMap;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Stream;

import org.tukaani.xz.XZInputStream;

import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.panama.QpdfLib;

/**
 * Embed font programs into a PDF in one qpdf rewrite.
 *
 * {@link #embed} takes programs keyed by exact {@code /BaseFont} (subset prefix included)
 * and embeds each into every matching font, replacing a program already there. TrueType,
 * OpenType, bare CFF and Type 1 (PFB or PFA) programs are accepted; a collection is narrowed to
 * the face named by the key, else its first face.
 *
 * {@code embedMissing} finds the non-embedded fonts in use, looks each up by PostScript or
 * full name in the bundled fallback set and then the given font directories (the system ones
 * when none are given, indexed once per list), falls back to a metric-compatible substitute for
 * the standard 14 and their Microsoft equivalents, and never picks a font whose {@code fsType}
 * forbids embedding. Its result lists the fonts embedded, those still missing, and one
 * {@link FontStatus} per requested name with the selected source and {@code fsType}.
 *
 * CID fonts and legacy non-ASCII font names without {@code /ToUnicode} are reported instead
 * of substituted because their original code-to-glyph mapping cannot be preserved. A styled
 * request without a matching style stays unresolved instead of using the regular face.
 *
 * A font without a descriptor or {@code /Widths} gains them from the program, and the
 * subtype follows the program's outlines with the code-to-glyph mapping pinned by an explicit
 * encoding and {@code /ToUnicode}; existing widths are kept, so text never moves. A simple
 * non-symbolic font backed by a TrueType or OpenType program that permits subsetting is
 * embedded as a subset of the glyphs its codes can reach; Type 1 and bare CFF programs are
 * embedded whole. Signed
 * documents are refused because the rewrite invalidates their signatures, and a CIDFont keeps
 * its CID-to-glyph mapping, so its program must use the original glyph order.
 */
public final class PdfFontEmbedder {

    static final Pattern PATTERN = Pattern.compile(".*\\.(ttf|otf|ttc|otc|pfb|pfa|t1)");
    private static final Pattern REGEX = Pattern.compile("^/");

    /** Fast equivalent of {@link #PATTERN} for an already lower-cased file name. */
    static boolean hasFontExtension(String name) {
        int dot = name.lastIndexOf('.');
        if (dot < 0) return false;
        for (int i = 0; i < dot; i++) {
            char c = name.charAt(i);
            if (c == '\n' || c == '\r' || c == '\u0085' || c == '\u2028' || c == '\u2029') {
                return false;
            }
        }
        int length = name.length() - dot - 1;
        return switch (length) {
            case 2 -> name.regionMatches(dot + 1, "t1", 0, 2);
            case 3 -> name.regionMatches(dot + 1, "ttf", 0, 3)
                    || name.regionMatches(dot + 1, "otf", 0, 3)
                    || name.regionMatches(dot + 1, "ttc", 0, 3)
                    || name.regionMatches(dot + 1, "otc", 0, 3)
                    || name.regionMatches(dot + 1, "pfb", 0, 3)
                    || name.regionMatches(dot + 1, "pfa", 0, 3);
            default -> false;
        };
    }

    /**
     * The rewritten document, the fonts embedded into it, and the fonts in use that are still
     * not embedded, as {@link PdfFontAuditor} reports them on the output.
     */
    public record Result(
            byte[] pdf, List<String> embedded, List<String> unresolved, List<FontStatus> statuses) {
        public Result(byte[] pdf, List<String> embedded, List<String> unresolved) {
            this(pdf, embedded, unresolved, List.of());
        }
    }

    /** Diagnostic result for one requested font name. */
    public record FontStatus(
            String baseName, String source, int fsType, boolean resolved, String reason) {}

    /** Outcome of the file-backed embedding pass. */
    public record FileResult(List<String> embedded, List<String> unresolved) {}

    record Face(
            Path path,
            String resource,
            int offset,
            long size,
            long mtime,
            boolean embeddable,
            int fsType,
            WeakReference<ClassLoader> resourceLoader) {
        Face(Path path, int offset, long size, long mtime) {
            this(path, null, offset, size, mtime, true, -1, null);
        }

        Face(
                Path path,
                String resource,
                int offset,
                long size,
                boolean embeddable,
                int fsType) {
            this(path, resource, offset, size, 0, embeddable, fsType, null);
        }

        Face(
                Path path,
                String resource,
                int offset,
                long size,
                long mtime,
                boolean embeddable,
                int fsType) {
            this(path, resource, offset, size, mtime, embeddable, fsType, null);
        }
    }

    private static final int TTCF = 0x74746366;
    private static final Pattern TYPE1_NAME = Pattern.compile("/FontName\\s*/(\\S+)");
    // Suffixes a metric-compatible face covers; Narrow, Black, Light or Neue change the metrics.
    private static final Map<String, String> STYLES = Map.ofEntries(
            Map.entry("", ""), Map.entry("italic", "italic"),
            Map.entry("bold", "bold"), Map.entry("bolditalic", "bolditalic"),
            Map.entry("semibold", "bold"), Map.entry("semibolditalic", "bolditalic"),
            Map.entry("demibold", "bold"), Map.entry("demibolditalic", "bolditalic"),
            Map.entry("demi", "bold"), Map.entry("demiitalic", "bolditalic"),
            Map.entry("medium", "bold"), Map.entry("mediumitalic", "bolditalic"),
            // URW short forms, e.g. NimbusRomNo9L-ReguItal and NimbusSanL-MediItal.
            Map.entry("regu", ""), Map.entry("ital", "italic"), Map.entry("reguital", "italic"),
            Map.entry("medi", "bold"), Map.entry("mediital", "bolditalic"),
            Map.entry("boldital", "bolditalic"));
    private static final List<List<String>> METRIC_COMPATIBLE = List.of(
            List.of("liberationsans", "helvetica", "arial", "nimbussans", "nimbussanl", "arimo", "freesans"),
            List.of("liberationserif", "times", "timesnewroman", "nimbusroman", "nimbusromno9l", "tinos",
                    "freeserif"),
            List.of("liberationmono", "courier", "couriernew", "nimbusmono", "nimbusmonl", "cousine", "freemono"),
            List.of("symbol", "standardsymbols", "standardsymbolsps", "standardsyml"),
            List.of("zapfdingbats", "zapfdingbatsitc", "dingbats", "d050000l"),
            List.of("carlito", "calibri"),
            List.of("caladea", "cambria"),
            List.of("dejavusans", "verdana", "tahoma", "centurygothic"),
            List.of("dejavuserif", "bookantiqua", "liberationserif"),
            List.of("liberationsans", "myriadpro", "franklingothic", "optima"),
            List.of("liberationserif", "minionpro"),
            List.of("droidsansfallbackfull", "notosanssc", "simsun", "stsong", "stsongtiscblack", "pmingliu",
                    "msungstdlightacro", "simsunextb", "songti"),
            List.of("droidsansfallbackfull", "notosanssc", "xiaobiaosong"),
            List.of("droidsansfallbackfull", "notosanssc", "ºúìå", "ëîìå", "âëîgb2312", "âëî"),
            List.of("droidsansfallbackfull", "notosanssc", "arialunicode", "arialunicodems"),
            List.of("notosansarabic", "traditionalarabic"),
            List.of("liberationsans", "swiss742"),
            List.of("droidsansfallbackfull", "notosanssc", "gonotocurrent"));
    private static final String FONT_MANIFEST = "/fonts/manifest.tsv";
    private static final String FONT_RESOURCE_ROOT = "/fonts/";
    private static volatile Map<String, Face> BUNDLED_FACES;
    // Loader the cached pack came from; once collected the pack is looked up again.
    private static volatile WeakReference<ClassLoader> BUNDLED_LOADER;
    private static final Map<String, Face> NO_BUNDLED_FACES = Map.of();
    private static final List<Path> SYSTEM_FONT_DIRS = Stream.of(
                    "/usr/share/fonts", "/usr/local/share/fonts", "/Library/Fonts",
                    "/System/Library/Fonts", System.getProperty("user.home") + "/Library/Fonts",
                    System.getProperty("user.home") + "/.fonts",
                    System.getProperty("user.home") + "/.local/share/fonts",
                    System.getenv("WINDIR") == null ? null : System.getenv("WINDIR") + "\\Fonts",
                    System.getenv("LOCALAPPDATA") == null ? null
                            : System.getenv("LOCALAPPDATA") + "\\Microsoft\\Windows\\Fonts")
            .filter(Objects::nonNull).map(Path::of).toList();
    private static final int MAX_INDEXES = 16;
    /** An index together with the bundled face set it was built from. */
    private record CachedIndex(Map<String, Face> bundled, Map<String, Face> faces) {}

    private static final Map<List<Path>, CachedIndex> INDEXES =
            Collections.synchronizedMap(
                    new LinkedHashMap<>(MAX_INDEXES, 0.75f, true) {
                        @Override
                        protected boolean removeEldestEntry(
                                Map.Entry<List<Path>, CachedIndex> eldest) {
                            return size() > MAX_INDEXES;
                        }
                    });
    private static final int MAX_PROGRAMS = 32;
    private static final long MAX_PROGRAM_BYTES = 64L * 1024 * 1024;
    private static long programBytes;
    /** Extracted face data, reused across documents instead of re-reading a TTC per call. */
    private static final Map<Face, byte[]> PROGRAMS = new LinkedHashMap<>(MAX_PROGRAMS, 0.75f, true);

    private PdfFontEmbedder() {}

    /** True when this native build can embed font programs. */
    public static boolean isAvailable() {
        return QpdfLib.isFontReplacementSupported();
    }

    /**
     * Embed font programs keyed by exact {@code /BaseFont}.
     *
     * @throws JPDFiumException when no font matches, a program is unusable, or the document
     *                          is signed or password protected
     */
    public static byte[] embed(byte[] pdf, Map<String, byte[]> fonts) {
        if (pdf == null || pdf.length == 0) throw new IllegalArgumentException("pdf must not be empty");
        if (fonts == null || fonts.isEmpty()) return pdf;
        Map<String, byte[]> normalized = new LinkedHashMap<>();
        Map<String, byte[]> originals = new HashMap<>();
        for (var entry : fonts.entrySet()) {
            String rawName = entry.getKey();
            String name = rawName == null ? "" : REGEX.matcher(rawName.trim()).replaceFirst("");
            byte[] data = entry.getValue();
            if (rawName == null || name.isBlank() || rawName.indexOf('\0') >= 0 || data == null || data.length == 0) {
                throw new IllegalArgumentException("font name and data must not be empty");
            }
            byte[] previous = originals.putIfAbsent(name, data);
            if (previous != null) {
                if (!Arrays.equals(previous, data)) {
                    throw new IllegalArgumentException("conflicting font data for /BaseFont " + name);
                }
                continue;
            }
            normalized.put(name, singleFace(data, name));
        }
        byte[] out = QpdfLib.embedFonts(pdf, normalized, false);
        if (out == null) throw new JPDFiumException("no font matching /BaseFont " + normalized.keySet());
        return out;
    }

    /** File-backed variant of {@link #embed(byte[], Map)}. */
    public static byte[] embed(Path input, Map<String, byte[]> fonts) throws IOException {
        return embed(Files.readAllBytes(input), fonts);
    }

    /** Alias of {@link #embed(byte[], Map)}. */
    public static byte[] replace(byte[] pdf, Map<String, byte[]> fonts) {
        return embed(pdf, fonts);
    }

    /** Alias of {@link #embed(Path, Map)}. */
    public static byte[] replace(Path input, Map<String, byte[]> fonts) throws IOException {
        return embed(input, fonts);
    }

    /**
     * Embed every non-embedded font in use from {@code fontDirs}, searched recursively and
     * indexed once per distinct list; the system font directories when none are given.
     */
    public static Result embedMissing(byte[] pdf, Path... fontDirs) throws IOException {
        List<PdfFontAuditor.FontResource> resources = PdfFontAuditor.unembeddedResources(pdf);
        if (resources.isEmpty()) {
            return new Result(pdf, List.of(), List.of(), List.of());
        }
        Set<String> names = new LinkedHashSet<>();
        Map<String, Boolean> substitutable = new HashMap<>();
        for (PdfFontAuditor.FontResource resource : resources) {
            names.add(resource.baseName());
            substitutable.merge(resource.baseName(), safeToSubstitute(resource), Boolean::logicalAnd);
        }
        List<String> missing = List.copyOf(names);
        if (missing.isEmpty()) {
            return new Result(pdf, List.of(), List.of(), List.of());
        }
        boolean anySubstitutable = false;
        for (String name : missing) {
            if (substitutable.getOrDefault(name, true)) {
                anySubstitutable = true;
                break;
            }
        }
        if (!anySubstitutable) {
            List<FontStatus> statuses = new ArrayList<>(missing.size());
            for (String name : missing) {
                statuses.add(new FontStatus(name, "", -1, false,
                        "CID encoding cannot be rewritten safely"));
            }
            return new Result(pdf, List.of(), missing, statuses);
        }
        Map<String, Face> index = indexFor(fontDirs);
        Map<String, byte[]> found = new LinkedHashMap<>();
        Map<Face, byte[]> programs = new HashMap<>();
        List<FontStatus> statuses = new ArrayList<>(missing.size());
        for (String name : missing) {
            if (!substitutable.getOrDefault(name, true)) {
                statuses.add(new FontStatus(name, "", -1, false,
                        "CID encoding cannot be rewritten safely"));
                continue;
            }
            Face face = resolve(index, name);
            if (face == null) {
                Face restricted = restricted(index, name);
                statuses.add(restricted == null
                        ? new FontStatus(name, "", -1, false, "no matching font")
                        : new FontStatus(name, source(restricted), restricted.fsType(), false,
                                "embedding restricted by fsType " + restricted.fsType()));
                continue;
            }
            byte[] data = programs.get(face);
            if (data == null) data = program(face);
            programs.put(face, data);
            found.put(name, data);
            statuses.add(new FontStatus(name, source(face), face.fsType(), true, "embedded"));
        }
        byte[] out = found.isEmpty() ? null : QpdfLib.embedFonts(pdf, found, true);
        if (out == null) {
            List<FontStatus> unchanged = new ArrayList<>(statuses.size());
            for (FontStatus status : statuses) {
                unchanged.add(status.resolved()
                        ? new FontStatus(status.baseName(), status.source(), status.fsType(), false,
                                "native embedder left the font unchanged")
                        : status);
            }
            return new Result(pdf, List.of(), missing, unchanged);
        }
        List<String> unresolved = PdfFontAuditor.unembeddedNames(out);
        List<FontStatus> finalStatuses = new ArrayList<>(statuses.size());
        for (FontStatus status : statuses) {
            finalStatuses.add(status.resolved() && unresolved.contains(status.baseName())
                    ? new FontStatus(status.baseName(), status.source(), status.fsType(), false,
                            "native embedder left the font unchanged")
                    : status);
        }
        return new Result(out, missing.stream().filter(n -> !unresolved.contains(n)).toList(),
                unresolved, finalStatuses);
    }

    /**
     * A CID font's codes are tied to its original glyph order, so only Identity CID fonts with
     * a ToUnicode CMap are candidates; the native embedder remaps them or leaves them unresolved.
     */
    static boolean safeToSubstitute(PdfFontAuditor.FontResource resource) {
        if (!resource.cidKnown()) {
            // The page-audit fallback cannot tell CID from simple fonts.
            return false;
        }
        if (!resource.hasToUnicode() && !isAscii(resource.baseName())) {
            // Legacy CJK producers put GBK/Shift-JIS bytes in /BaseFont and rely on the
            // original font's glyph order. A substitute would change both text extraction
            // and the drawn glyphs because there is no /ToUnicode to preserve.
            return false;
        }
        if (!resource.cid()) return true;
        // Identity CID fonts can be remapped through their ToUnicode CMap when every
        // drawn CID resolves; predefined CMaps and stream maps cannot.
        boolean identityEncoding = "Identity-H".equals(resource.encoding())
                || "Identity-V".equals(resource.encoding());
        boolean identityMap = resource.cidToGidMap().isEmpty()
                || "Identity".equals(resource.cidToGidMap());
        return identityEncoding && identityMap && resource.hasToUnicode();
    }

    private static boolean isAscii(String value) {
        for (int i = 0; i < value.length(); i++) {
            if (value.charAt(i) > 0x7F) return false;
        }
        return true;
    }

    /**
     * Resolve one font name against the bundled fallback set and the system font directories,
     * or the given directories, without rewriting a document.
     */
    public static FontStatus diagnose(String baseName, Path... fontDirs) {
        Map<String, Face> index = indexFor(fontDirs);
        Face face = resolve(index, baseName);
        if (face != null) {
            return new FontStatus(baseName, source(face), face.fsType(), true, "available");
        }
        Face restricted = restricted(index, baseName);
        return restricted == null
                ? new FontStatus(baseName, "", -1, false, "no matching font")
                : new FontStatus(baseName, source(restricted), restricted.fsType(), false,
                        "embedding restricted by fsType " + restricted.fsType());
    }

    @SuppressWarnings("ReferenceEquality") // bundled pack identity is the cache key
    private static Map<String, Face> indexFor(Path... fontDirs) {
        // Empty selects the default index so bundled faces win over system fonts.
        List<Path> dirs = fontDirs.length == 0 ? List.of() : List.of(fontDirs);
        // Rebuild when the bundled pack appears later, e.g. from another thread's loader.
        Map<String, Face> bundled = bundledFaces();
        CachedIndex cached = INDEXES.get(dirs);
        if (cached != null && cached.bundled() == bundled) return cached.faces();
        Map<String, Face> faces = index(dirs, bundled);
        INDEXES.put(dirs, new CachedIndex(bundled, faces));
        return faces;
    }

    private static String source(Face face) {
        return face.resource() != null ? face.resource() : face.path().toString();
    }

    /** File-backed variant that lets native qpdf read the input and write the output. */
    public static FileResult embedMissingTo(Path input, Path output, Path... fontDirs)
            throws IOException {
        List<PdfFontAuditor.FontResource> resources = resources(input);
        Map<String, Boolean> substitutable = new HashMap<>();
        for (PdfFontAuditor.FontResource resource : resources) {
            substitutable.merge(resource.baseName(), safeToSubstitute(resource), Boolean::logicalAnd);
        }
        List<String> allMissing = resources.stream()
                .map(PdfFontAuditor.FontResource::baseName)
                .distinct()
                .toList();
        List<String> missing = allMissing.stream()
                .filter(name -> substitutable.getOrDefault(name, true))
                .toList();
        if (missing.isEmpty()) {
            if (!input.equals(output)) {
                Files.copy(input, output, StandardCopyOption.REPLACE_EXISTING);
            }
            return new FileResult(List.of(), allMissing);
        }
        Map<String, byte[]> found = programsFor(missing, fontDirs);
        if (found.isEmpty() || !QpdfLib.embedFontsToFile(input, output, found, true)) {
            Files.copy(input, output, StandardCopyOption.REPLACE_EXISTING);
            return new FileResult(List.of(), allMissing);
        }
        List<String> unresolved = nonEmbedded(output);
        return new FileResult(
                allMissing.stream().filter(n -> !unresolved.contains(n)).toList(), unresolved);
    }

    private static Map<String, byte[]> programsFor(List<String> missing, Path... fontDirs)
            throws IOException {
        Map<String, Face> index = indexFor(fontDirs);
        Map<String, byte[]> found = new LinkedHashMap<>();
        Map<Face, byte[]> programs = new HashMap<>();
        for (String name : missing) {
            Face face = resolve(index, name);
            if (face == null) continue;
            byte[] data = programs.get(face);
            if (data == null) data = program(face);
            programs.put(face, data);
            found.put(name, data);
        }
        return found;
    }

    private static List<String> nonEmbedded(Path pdf) {
        return resources(pdf).stream()
                .map(PdfFontAuditor.FontResource::baseName)
                .distinct()
                .toList();
    }

    private static List<PdfFontAuditor.FontResource> resources(Path pdf) {
        try (PdfDocument doc = PdfDocument.open(pdf)) {
            if (PdfFontAuditor.inventoryAvailable()) {
                List<PdfFontAuditor.FontResource> all = PdfFontAuditor.inventory(doc);
                if (!all.isEmpty()) {
                    List<PdfFontAuditor.FontResource> resources = new ArrayList<>();
                    for (PdfFontAuditor.FontResource resource : all) {
                        if (!resource.baseName().isEmpty() && !resource.embedded()
                                && !"Type3".equals(resource.subtype())) {
                            resources.add(resource);
                        }
                    }
                    return resources;
                }
            }
            return PdfFontAuditor.audit(doc).nonEmbeddedFonts().stream()
                    .map(font -> new PdfFontAuditor.FontResource(
                            font.baseName(), "", "", false, false, false, false, false, "", Set.of(), ""))
                    .toList();
        }
    }

    /** File-backed variant of {@link #embedMissing(byte[], Path...)}. */
    public static Result embedMissing(Path input, Path... fontDirs) throws IOException {
        return embedMissing(Files.readAllBytes(input), fontDirs);
    }

    private static Face preferEmbeddable(Face existing, Face replacement) {
        if (!existing.embeddable() && replacement.embeddable()) return replacement;
        if (existing.embeddable() && !replacement.embeddable()) return existing;
        // A real installed face beats a bundled alias with the same name.
        if (existing.resource() != null && replacement.resource() == null) return replacement;
        return existing;
    }

    static String key(String name) {
        return normalizedName(name, true);
    }

    /** Name without dropping Regular/Roman/Book/Normal suffixes. */
    static String exactKey(String name) {
        return normalizedName(name, false);
    }

    private static String normalizedName(String name, boolean trimSuffixes) {
        int start = 0;
        if (name.length() > 7 && name.charAt(6) == '+') {
            boolean subset = true;
            for (int i = 0; i < 6; i++) {
                if (name.charAt(i) < 'A' || name.charAt(i) > 'Z') {
                    subset = false;
                    break;
                }
            }
            if (subset) start = 7;
        }
        int end = name.length();
        if (trimSuffixes) {
            boolean trimmed = true;
            while (trimmed) {
                trimmed = false;
                for (String suffix : new String[] {"Regular", "Roman", "Book", "Normal"}) {
                    int separator = end - suffix.length() - 1;
                    if (separator >= start
                            && (name.charAt(separator) == '-' || name.charAt(separator) == ',')
                            && name.regionMatches(separator + 1, suffix, 0, suffix.length())) {
                        end = separator;
                        trimmed = true;
                        break;
                    }
                }
            }
        }
        StringBuilder normalized = new StringBuilder(end - start);
        for (int i = start; i < end; ) {
            char c = name.charAt(i);
            if (c == 'P' && i + 1 < end && name.charAt(i + 1) == 'S'
                    && (i + 2 == end || name.charAt(i + 2) == '-'
                            || (i + 4 == end && name.startsWith("MT", i + 2)))) {
                i += 2;
                continue;
            }
            if (c == 'M' && i + 2 == end && name.charAt(i + 1) == 'T') break;
            if (c == 'T' && i + 1 < end && name.charAt(i + 1) == 'M' && !alnumAfter(name, i + 2, end)) {
                i += 2;
                continue;
            }
            int codePoint = name.codePointAt(i);
            if (Character.isLetterOrDigit(codePoint)) normalized.appendCodePoint(codePoint);
            i += Character.charCount(codePoint);
        }
        String key = normalized.toString().toLowerCase(Locale.ROOT);
        return key.contains("oblique") ? key.replace("oblique", "italic") : key;
    }

    private static boolean alnumAfter(String name, int from, int end) {
        for (int i = from; i < end; i++) {
            if (Character.isLetterOrDigit(name.charAt(i))) return true;
        }
        return false;
    }

    private static Face resolve(Map<String, Face> index, String name) {
        return lookup(index, name, true);
    }

    private static Face restricted(Map<String, Face> index, String name) {
        Face face = lookup(index, name, false);
        return face != null && !face.embeddable() ? face : null;
    }

    private static Face lookup(Map<String, Face> index, String name, boolean embeddableOnly) {
        String exact = exactKey(name);
        if (!exact.isEmpty()) {
            Face face = index.get(exact);
            if (face != null && (!embeddableOnly || face.embeddable())) return face;
        }
        String key = key(name);
        if (key.isEmpty()) return null;
        Face face = index.get(key);
        if (face != null && (!embeddableOnly || face.embeddable())) return face;
        for (List<String> group : bestGroups(key)) {
            String family = matchingFamily(key, group);
            String style = STYLES.get(key.substring(family.length()));
            if (style == null) continue;
            for (String member : group) {
                Face candidate = index.get(member + style);
                if (candidate != null && (!embeddableOnly || candidate.embeddable())) {
                    return candidate;
                }
            }
        }
        return null;
    }

    /** All groups whose family prefix has the longest match for {@code key}. */
    private static List<List<String>> bestGroups(String key) {
        int bestLength = -1;
        List<List<String>> best = new ArrayList<>();
        for (List<String> group : METRIC_COMPATIBLE) {
            String family = matchingFamily(key, group);
            if (family == null) continue;
            if (family.length() > bestLength) {
                bestLength = family.length();
                best.clear();
            }
            if (family.length() == bestLength) best.add(group);
        }
        return best;
    }

    private static String matchingFamily(String key, List<String> group) {
        String best = null;
        for (String member : group) {
            if (key.startsWith(member) && (best == null || member.length() > best.length())) {
                best = member;
            }
        }
        return best;
    }

    private record FontFile(Path path, long size, long mtime, Object fileKey) {}

    private static Map<String, Face> index(List<Path> dirs, Map<String, Face> bundled) {
        boolean bundledFirst = dirs.isEmpty();
        Map<String, Face> index = new HashMap<>();
        if (bundledFirst) index.putAll(bundled);
        for (Path dir : bundledFirst ? SYSTEM_FONT_DIRS : dirs) {
            if (!Files.isDirectory(dir)) continue;
            List<FontFile> files = new ArrayList<>();
            try {
                Files.walkFileTree(
                        dir,
                        new SimpleFileVisitor<>() {
                            @Override
                            public FileVisitResult visitFile(
                                    Path file, BasicFileAttributes attrs) {
                                String name = Objects.requireNonNull(
                                                file.getFileName(), "font file has no name")
                                        .toString()
                                        .toLowerCase(Locale.ROOT);
                                if (!hasFontExtension(name)) return FileVisitResult.CONTINUE;
                                boolean regular = attrs.isRegularFile();
                                if (!regular
                                        && !(attrs.isSymbolicLink()
                                                && Files.isRegularFile(file))) {
                                    return FileVisitResult.CONTINUE;
                                }
                                try {
                                    BasicFileAttributes target = regular
                                            ? attrs
                                            : Files.readAttributes(
                                                    file, BasicFileAttributes.class);
                                    long size = target.size();
                                    if (size <= 0) return FileVisitResult.CONTINUE;
                                    files.add(new FontFile(
                                            file,
                                            size,
                                            target.lastModifiedTime().toMillis(),
                                            target.fileKey()));
                                } catch (IOException ignored) {
                                    // unreadable link or metadata skipped
                                }
                                return FileVisitResult.CONTINUE;
                            }

                            @Override
                            public FileVisitResult visitFileFailed(Path file, IOException exc) {
                                return FileVisitResult.CONTINUE;
                            }
                        });
            } catch (IOException | RuntimeException ignored) {
                // unreadable dirs skipped; bundled faces still indexed
            }
            files.sort(Comparator.comparing(FontFile::path));
            for (FontFile file : files) {
                indexFile(file.path(), file.size(), file.mtime(), file.fileKey(), index);
            }
        }
        if (!bundledFirst) bundled.forEach(index::putIfAbsent);
        return index;
    }

    /** One {@code manifest.tsv} row; {@code fsType} is -1 when the column is absent or malformed. */
    record ManifestRow(String resource, String postScriptName, int fsType) {}

    /** Parses a manifest line, or returns null for a blank, comment or incomplete line. */
    static ManifestRow parseManifestRow(String line) {
        if (line.isBlank() || (!line.isEmpty() && line.charAt(0) == '#')) return null;
        String[] columns = line.split("\t", 3);
        if (columns.length < 2) return null;
        String resource = columns[0].trim();
        String postScriptName = columns[1].trim();
        if (resource.isEmpty() || postScriptName.isEmpty()) return null;
        int fsType = -1;
        if (columns.length > 2) {
            try {
                fsType = Integer.parseInt(columns[2].trim());
            } catch (NumberFormatException malformed) {
                // Unknown durability is safer than failing the pack.
            }
        }
        return new ManifestRow(resource, postScriptName, fsType);
    }

    /**
     * Open a bundled font resource from either the class path or the module path.
     *
     * <p>{@code Class.getResourceAsStream} searches only the caller's own module, so the
     * manifest and faces in the separate {@code jpdfium-fonts} artifact stay invisible when
     * the core runs as a named module. Try the context loader, this class's loader, and the
     * system loader instead; on the module path the application loader sees the resources of
     * the automatic {@code jpdfium-fonts} module.
     */
    static InputStream openBundledResource(String name) {
        OpenedResource opened = findBundledResource(name, null);
        return opened == null ? null : opened.stream();
    }

    static InputStream openBundledResource(String name, ClassLoader preferred) {
        OpenedResource opened = findBundledResource(name, preferred);
        return opened == null ? null : opened.stream();
    }

    private record OpenedResource(InputStream stream, ClassLoader loader) {}

    private static List<ClassLoader> bundledLoaders(ClassLoader preferred) {
        Set<ClassLoader> loaders = new LinkedHashSet<>();
        if (preferred != null) loaders.add(preferred);
        loaders.addAll(Arrays.asList(
                Thread.currentThread().getContextClassLoader(),
                PdfFontEmbedder.class.getClassLoader(),
                ClassLoader.getSystemClassLoader()));
        return loaders.stream().filter(l -> l != null).toList();
    }

    private static OpenedResource findBundledResource(String name, ClassLoader preferred) {
        String path = !name.isEmpty() && name.charAt(0) == '/' ? name.substring(1) : name;
        for (ClassLoader loader : bundledLoaders(preferred)) {
            InputStream stream = loader.getResourceAsStream(path);
            if (stream != null) return new OpenedResource(stream, loader);
        }
        return null;
    }

    private static Map<String, Face> bundledFaces() {
        Map<String, Face> cached = BUNDLED_FACES;
        if (cached != null && bundledLoaderAlive()) return cached;
        synchronized (PdfFontEmbedder.class) {
            if (BUNDLED_FACES != null && bundledLoaderAlive()) return BUNDLED_FACES;
            Map<String, Face> index = new HashMap<>();
            List<String> exactNames = new ArrayList<>();
            List<Face> faces = new ArrayList<>();
            OpenedResource manifest = findBundledResource(FONT_MANIFEST, null);
            if (manifest == null) return NO_BUNDLED_FACES;
            try (InputStream manifestStream = manifest.stream();
                    BufferedReader reader = new BufferedReader(
                            new InputStreamReader(manifestStream, StandardCharsets.UTF_8))) {
                    String line;
                    while ((line = reader.readLine()) != null) {
                        ManifestRow row = parseManifestRow(line);
                        if (row == null) continue;
                        Face face = new Face(null, FONT_RESOURCE_ROOT + row.resource(), -1, 0, 0,
                                true, row.fsType(), new WeakReference<>(manifest.loader()));
                        exactNames.add(row.postScriptName());
                        faces.add(face);
                        index.putIfAbsent(key(row.postScriptName()), face);
                        index.putIfAbsent(exactKey(row.postScriptName()), face);
                    }
            } catch (IOException ignored) {
                // Do not cache a failed read; a later call can retry.
                return NO_BUNDLED_FACES;
            }
            // Aliases are second-class: every bundled face claims its own name
            // before any face can claim a metric-compatible alias.
            for (int i = 0; i < exactNames.size(); i++) {
                String faceKey = key(exactNames.get(i));
                Face face = faces.get(i);
                for (List<String> group : bestGroups(faceKey)) {
                    String family = matchingFamily(faceKey, group);
                    String style = STYLES.get(faceKey.substring(family.length()));
                    if (style == null) continue;
                    for (String member : group) index.putIfAbsent(member + style, face);
                }
            }
            BUNDLED_LOADER = new WeakReference<>(manifest.loader());
            BUNDLED_FACES = Map.copyOf(index);
            return BUNDLED_FACES;
        }
    }

    private static boolean bundledLoaderAlive() {
        WeakReference<ClassLoader> loader = BUNDLED_LOADER;
        return loader != null && loader.get() != null;
    }

    private static void indexFile(
            Path path, long size, long mtime, Object fileKey, Map<String, Face> index) {
        try (FileChannel channel = FileChannel.open(path)) {
            long channelSize = channel.size();
            BasicFileAttributes current = Files.readAttributes(path, BasicFileAttributes.class);
            if (channelSize <= 0
                    || channelSize != size
                    || current.size() != channelSize
                    || current.lastModifiedTime().toMillis() != mtime
                    || !Objects.equals(fileKey, current.fileKey())) {
                return;
            }
            ByteBuffer b = channel.map(FileChannel.MapMode.READ_ONLY, 0, channelSize);
            if (b.getShort(0) == (short) 0x8001 || b.get(0) == '%') {
                byte[] head = new byte[Math.min(b.capacity(), 8192)];
                b.get(0, head);
                Matcher m = TYPE1_NAME.matcher(new String(head, StandardCharsets.ISO_8859_1));
                if (m.find()) index.putIfAbsent(key(m.group(1)), new Face(path, -1, size, mtime));
                return;
            }
            boolean collection = b.getInt(0) == TTCF;
            for (int f = 0, n = collection ? b.getInt(8) : 1; f < n; f++) {
                int offset = collection ? b.getInt(12 + 4 * f) : 0;
                int fsType = fsType(b, offset);
                // Restricted-license embedding and bitmap-only embedding are both unusable
                // for a program substitution that must keep outlines, but the face stays in
                // the index so diagnose() can say why it was rejected.
                boolean embeddable = (fsType & 0xF) != 2 && (fsType & 0x0200) == 0;
                for (String name : names(b, offset)) {
                    Face candidate = new Face(
                            path,
                            null,
                            collection ? offset : -1,
                            size,
                            mtime,
                            embeddable,
                            fsType);
                    index.merge(key(name), candidate, PdfFontEmbedder::preferEmbeddable);
                    index.merge(exactKey(name), candidate, PdfFontEmbedder::preferEmbeddable);
                }
            }
        } catch (IOException | RuntimeException ignored) {
            // merge failures skip this candidate; the rest of the index stands
        }
    }

    private static int fsType(ByteBuffer b, int face) {
        for (int i = 0, n = b.getShort(face + 4) & 0xFFFF; i < n; i++) {
            int record = face + 12 + 16 * i;
            if (b.getInt(record) == 0x4F532F32) {
                return b.getShort(b.getInt(record + 8) + 8) & 0xFFFF;
            }
        }
        return 0;
    }

    /**
     * Upper half of x-MacRoman, the encoding of platform 1 TrueType name records. Decoding it
     * here keeps the JDK's MacRoman charset out of native images that do not enable
     * {@code -H:+AddAllCharsets}.
     */
    private static final String MAC_ROMAN_HIGH =
            "\u00C4\u00C5\u00C7\u00C9\u00D1\u00D6\u00DC\u00E1\u00E0\u00E2\u00E4\u00E3\u00E5\u00E7\u00E9\u00E8"
                    + "\u00EA\u00EB\u00ED\u00EC\u00EE\u00EF\u00F1\u00F3\u00F2\u00F4\u00F6\u00F5\u00FA\u00F9\u00FB\u00FC"
                    + "\u2020\u00B0\u00A2\u00A3\u00A7\u2022\u00B6\u00DF\u00AE\u00A9\u2122\u00B4\u00A8\u2260\u00C6\u00D8"
                    + "\u221E\u00B1\u2264\u2265\u00A5\u00B5\u2202\u2211\u220F\u03C0\u222B\u00AA\u00BA\u03A9\u00E6\u00F8"
                    + "\u00BF\u00A1\u00AC\u221A\u0192\u2248\u2206\u00AB\u00BB\u2026\u00A0\u00C0\u00C3\u00D5\u0152\u0153"
                    + "\u2013\u2014\u201C\u201D\u2018\u2019\u00F7\u25CA\u00FF\u0178\u2044\u20AC\u2039\u203A\uFB01\uFB02"
                    + "\u2021\u00B7\u201A\u201E\u2030\u00C2\u00CA\u00C1\u00CB\u00C8\u00CD\u00CE\u00CF\u00CC\u00D3\u00D4"
                    + "\uF8FF\u00D2\u00DA\u00DB\u00D9\u0131\u02C6\u02DC\u00AF\u02D8\u02D9\u02DA\u00B8\u02DD\u02DB\u02C7";

    static String decodeMacRoman(byte[] raw) {
        char[] out = new char[raw.length];
        for (int i = 0; i < raw.length; i++) {
            int b = raw[i] & 0xFF;
            out[i] = b < 0x80 ? (char) b : MAC_ROMAN_HIGH.charAt(b - 0x80);
        }
        return new String(out);
    }

    private static List<String> names(ByteBuffer b, int face) {
        List<String> names = new ArrayList<>();
        for (int i = 0, n = b.getShort(face + 4) & 0xFFFF; i < n; i++) {
            int record = face + 12 + 16 * i;
            if (b.getInt(record) != 0x6E616D65) continue;
            int table = b.getInt(record + 8);
            int strings = table + (b.getShort(table + 4) & 0xFFFF);
            for (int j = 0, count = b.getShort(table + 2) & 0xFFFF; j < count; j++) {
                int q = table + 6 + 12 * j;
                int platform = b.getShort(q) & 0xFFFF;
                int id = b.getShort(q + 6);
                int language = b.getShort(q + 4) & 0xFFFF;
                boolean english = platform == 3 ? language == 0x409 : platform == 1 && language == 0;
                if (id != 6 && !(id == 4 && english)) continue;
                byte[] raw = new byte[b.getShort(q + 8) & 0xFFFF];
                b.get(strings + (b.getShort(q + 10) & 0xFFFF), raw);
                names.add(
                        platform == 1
                                ? decodeMacRoman(raw)
                                : new String(raw, StandardCharsets.UTF_16BE));
            }
        }
        return names;
    }

    /** XZ decoder cap in KiB: solid fonts.pack.xz uses a 16 MiB dictionary. */
    private static final int XZ_DICT_LIMIT_KIB = 17 * 1024;
    private static final String FONT_PACK_INDEX = "/fonts/fonts.pack.tsv";
    private static final String FONT_PACK_ARCHIVE = "/fonts/fonts.pack.xz";

    /** Load one bundled face the way embedding does, so the manifest test pins that path. */
    static byte[] bundledProgram(String resource) throws IOException {
        return program(new Face(null, FONT_RESOURCE_ROOT + resource, -1, 0, true, 0));
    }

    static byte[] bundledProgram(Face face) throws IOException {
        return program(face);
    }

    private static String resourcePath(String name) {
        return !name.isEmpty() && name.charAt(0) == '/' ? name.substring(1) : name;
    }

    private static byte[] readDirectFont(InputStream raw, String resource) throws IOException {
        try (XZInputStream xz = new XZInputStream(raw, XZ_DICT_LIMIT_KIB)) {
            byte[] data = xz.readNBytes(32 * 1024 * 1024 + 1);
            if (data.length > 32 * 1024 * 1024) {
                throw new IOException("bundled font exceeds 32 MiB: " + resource);
            }
            return data;
        }
    }

    private static byte[] readBundledFontBytes(String resource, ClassLoader preferred)
            throws IOException {
        String directPath = resourcePath(resource);
        String indexPath = resourcePath(FONT_PACK_INDEX);
        String archivePath = resourcePath(FONT_PACK_ARCHIVE);
        String fileName = resource.startsWith(FONT_RESOURCE_ROOT)
                ? resource.substring(FONT_RESOURCE_ROOT.length())
                : resource;
        boolean sawPack = false;
        for (ClassLoader loader : bundledLoaders(preferred)) {
            try (InputStream raw = loader.getResourceAsStream(directPath)) {
                if (raw != null) {
                    return readDirectFont(raw, resource);
                }
            }
            try (InputStream indexStream = loader.getResourceAsStream(indexPath)) {
                if (indexStream == null) continue;
                sawPack = true;
                List<String> lines =
                        new String(indexStream.readAllBytes(), StandardCharsets.UTF_8)
                                .lines()
                                .toList();
                try (InputStream pack = loader.getResourceAsStream(archivePath)) {
                    if (pack == null) {
                        throw new IOException("bundled font pack is missing: " + FONT_PACK_ARCHIVE);
                    }
                    byte[] data = readFontFromPack(pack, lines, fileName);
                    if (data != null) return data;
                }
            }
        }
        throw new IOException(
                (sawPack
                                ? "bundled font resource is missing from pack: "
                                : "bundled font resource is missing: ")
                        + resource);
    }

    private static byte[] readFontFromPack(InputStream pack, List<String> lines, String fileName)
            throws IOException {
        try (XZInputStream xz = new XZInputStream(pack, XZ_DICT_LIMIT_KIB)) {
            for (String line : lines) {
                if (line.isBlank()) continue;
                int tab = line.indexOf('\t');
                if (tab <= 0) {
                    throw new IOException("malformed " + FONT_PACK_INDEX + " row: " + line);
                }
                String entryName = line.substring(0, tab).trim();
                int size;
                try {
                    size = Integer.parseInt(line.substring(tab + 1).trim());
                } catch (NumberFormatException e) {
                    throw new IOException("invalid bundled font size for " + entryName, e);
                }
                if (size < 0 || size > 32 * 1024 * 1024) {
                    throw new IOException(
                            "invalid bundled font size for " + entryName + ": " + size);
                }
                if (entryName.equals(fileName)) {
                    byte[] data = xz.readNBytes(size);
                    if (data.length != size) {
                        throw new IOException("truncated bundled font pack for " + entryName);
                    }
                    return data;
                }
                long remaining = size;
                while (remaining > 0) {
                    long skipped = xz.skip(remaining);
                    if (skipped <= 0) {
                        if (xz.read() < 0) {
                            throw new IOException(
                                    "truncated bundled font pack before " + fileName);
                        }
                        remaining--;
                    } else {
                        remaining -= skipped;
                    }
                }
            }
        }
        return null;
    }

    private static byte[] program(Face face) throws IOException {
        synchronized (PROGRAMS) {
            byte[] cached = PROGRAMS.get(face);
            if (cached != null) return cached;
        }
        if (face.resource() != null) {
            ClassLoader preferred =
                    face.resourceLoader() == null ? null : face.resourceLoader().get();
            byte[] data = readBundledFontBytes(face.resource(), preferred);
            synchronized (PROGRAMS) {
                byte[] raced = PROGRAMS.get(face);
                if (raced != null) return raced;
                PROGRAMS.put(face, data);
                programBytes += data.length;
                evictPrograms();
            }
            return data;
        }
        long size = Files.size(face.path());
        long mtime = Files.getLastModifiedTime(face.path()).toMillis();
        // A replaced font file invalidates the cached face even when the path and
        // TTC offset are unchanged.
        Face key =
                size == face.size() && mtime == face.mtime()
                        ? face
                        : new Face(
                                face.path(),
                    null,
                                face.offset(),
                                size,
                                mtime,
                                face.embeddable(),
                                face.fsType());
        byte[] all = Files.readAllBytes(face.path());
        byte[] data = face.offset() < 0 ? all : extractFace(all, face.offset());
        if (data.length > MAX_PROGRAM_BYTES) {
            return data;
        }
        synchronized (PROGRAMS) {
            byte[] raced = PROGRAMS.get(key);
            if (raced != null) return raced;
            PROGRAMS.put(key, data);
            programBytes += data.length;
            evictPrograms();
        }
        return data;
    }

    /** Enforce the shared program-cache limits after either insertion path. */
    private static void evictPrograms() {
        Iterator<Map.Entry<Face, byte[]>> it = PROGRAMS.entrySet().iterator();
        while (it.hasNext()
                && (PROGRAMS.size() > MAX_PROGRAMS || programBytes > MAX_PROGRAM_BYTES)) {
            Map.Entry<Face, byte[]> eldest = it.next();
            programBytes -= eldest.getValue().length;
            it.remove();
        }
    }

    private static byte[] singleFace(byte[] data, String name) {
        ByteBuffer b = ByteBuffer.wrap(data);
        if (data.length < 16 || b.getInt(0) != TTCF) return data;
        String wanted = key(name);
        for (int f = 0; f < b.getInt(8); f++) {
            if (names(b, b.getInt(12 + 4 * f)).stream().map(PdfFontEmbedder::key).anyMatch(wanted::equals)) {
                return extractFace(data, b.getInt(12 + 4 * f));
            }
        }
        return extractFace(data, b.getInt(12));
    }

    private static byte[] extractFace(byte[] collection, int face) {
        ByteBuffer in = ByteBuffer.wrap(collection);
        requireRange(in, face, 12);
        int tables = in.getShort(face + 4) & 0xFFFF;
        if (tables < 1 || tables > 4096) {
            throw new IllegalArgumentException("invalid font collection table count: " + tables);
        }
        int header = 12 + 16 * tables;
        requireRange(in, face, header);
        long size = header;
        for (int i = 0; i < tables; i++) {
            int record = face + 12 + 16 * i;
            int offset = in.getInt(record + 8);
            int length = in.getInt(record + 12);
            if (length < 0) throw new IllegalArgumentException("negative font table length");
            requireRange(in, offset, length);
            size += (length + 3) & ~3L;
        }
        if (size > 64L * 1024 * 1024) {
            throw new IllegalArgumentException("font face is unreasonably large: " + size);
        }
        ByteBuffer out = ByteBuffer.allocate((int) size).put(0, collection, face, header);
        for (int i = 0, pos = header; i < tables; i++) {
            int record = 12 + 16 * i;
            int offset = in.getInt(face + record + 8);
            int length = in.getInt(face + record + 12);
            out.put(pos, collection, offset, length).putInt(record + 8, pos);
            pos += (length + 3) & ~3;
        }
        return out.array();
    }

    private static void requireRange(ByteBuffer buffer, int offset, int length) {
        if (offset < 0 || length < 0 || offset > buffer.capacity() - length) {
            throw new IllegalArgumentException("font table is outside the collection");
        }
    }
}
