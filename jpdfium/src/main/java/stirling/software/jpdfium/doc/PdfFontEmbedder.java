package stirling.software.jpdfium.doc;

import stirling.software.jpdfium.PdfDocument;
import stirling.software.jpdfium.panama.NativeRuntime;
import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.StringReader;
import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.Charset;
import java.nio.charset.CodingErrorAction;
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
import java.util.HashMap;
import java.util.HashSet;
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

import stirling.software.jpdfium.exception.JPDFiumException;
import stirling.software.jpdfium.fonts.FontNormalizer;
import stirling.software.jpdfium.panama.FontLib;
import stirling.software.jpdfium.panama.QpdfLib;
import stirling.software.jpdfium.text.PageText;
import stirling.software.jpdfium.text.PdfTextExtractor;
import stirling.software.jpdfium.text.TextChar;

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
 * <p>A font without a descriptor gains one from the program. A missing font gains widths
 * from the substitute, or has existing widths recomputed, so PDF/A-2 6.2.11.5 and PDF/UA
 * 7.21.5 metrics match the embedded program. Explicitly supplied programs keep existing
 * widths. Missing simple fonts are embedded whole; compression can subset an already embedded
 * TrueType or OpenType program. Signed documents are refused because the rewrite invalidates
 * their signatures, and a CIDFont keeps its CID-to-glyph mapping, so its program must use the
 * original glyph order.
 */
public final class PdfFontEmbedder {

    /**
     * The rewritten document, the fonts embedded into it, and the fonts in use that are still
     * not embedded, as {@link PdfFontAuditor} reports them on the output.
     */
    public record Result(
            byte[] pdf, List<String> embedded, List<String> unresolved, List<FontStatus> statuses) {
        public Result {
            pdf = pdf == null ? new byte[0] : pdf.clone();
            embedded = embedded == null ? List.of() : List.copyOf(embedded);
            unresolved = unresolved == null ? List.of() : List.copyOf(unresolved);
            statuses = statuses == null ? List.of() : List.copyOf(statuses);
        }

        public Result(byte[] pdf, List<String> embedded, List<String> unresolved) {
            this(pdf, embedded, unresolved, List.of());
        }

        @Override
        public byte[] pdf() {
            return pdf.clone();
        }

        /**
         * Reject a result that still has unembedded fonts.
         *
         * <p>PDF/A work must not silently accept a document whose font program could not be
         * supplied, especially for a predefined-CMap CID font whose code-to-glyph mapping cannot
         * be preserved. Callers that only want the best-effort rewrite use {@link #pdf()}.
         */
        public Result requireAllEmbedded() {
            if (!unresolved.isEmpty()) {
                throw new JPDFiumException(
                        "fonts still not embedded: " + String.join(", ", unresolved));
            }
            return this;
        }
    }

    /** Diagnostic result for one requested font name. */
    public record FontStatus(
            String baseName, String source, int fsType, boolean resolved, String reason) {}

    /** Outcome of the file-backed embedding pass. */
    public record FileResult(List<String> embedded, List<String> unresolved) {
        public FileResult {
            embedded = embedded == null ? List.of() : List.copyOf(embedded);
            unresolved = unresolved == null ? List.of() : List.copyOf(unresolved);
        }
    }

    record Face(
            Path path,
            String resource,
            int offset,
            long size,
            long mtime,
            boolean embeddable,
            int fsType) {
        Face(Path path, int offset, long size, long mtime) {
            this(path, null, offset, size, mtime, true, -1);
        }

        Face(
                Path path,
                String resource,
                int offset,
                long size,
                boolean embeddable,
                int fsType) {
            this(path, resource, offset, size, 0, embeddable, fsType);
        }
    }

    private static final int TTCF = 0x74746366;
    private static final String[] STRIPPED_SUFFIXES = {"Regular", "Roman", "Book", "Normal"};
    private static final String[] FONT_EXTENSIONS = {"ttf", "otf", "ttc", "otc", "pfb", "pfa", "t1"};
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

    private static final List<String> CJK_FAMILY_HINTS = List.of(
            "heisei", "mincho", "gothic", "simsun", "simhei", "fangsong", "kaiti",
            "song", "kai", "kozgothic", "msmincho", "msgothic");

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
            List.of("notosanssc", "simsun", "stsong", "stsongtiscblack", "pmingliu",
                    "msungstdlightacro", "simsunextb", "songti"),
            List.of("notosanssc", "xiaobiaosong"),
            List.of("notosanssc", "ºúìå", "ëîìå", "âëîgb2312", "âëî"),
            List.of("notosanssc", "arialunicode", "arialunicodems"),
            List.of("applegothic", "batang", "gulim", "dotum", "gungsuh", "nanumgothic", "malgungothic",
                    "baekmukdotum"),
            List.of("notosansarabic", "traditionalarabic"),
            List.of("liberationsans", "swiss742"),
            List.of("notosanssc", "gonotocurrent"));
    private static final String FONT_MANIFEST = "/fonts/manifest.tsv";
    private static final String FONT_RESOURCE_ROOT = "/fonts/";
    private static volatile Map<String, Face> BUNDLED_FACES;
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
    private static final Map<List<Path>, Map<String, Face>> INDEXES =
            Collections.synchronizedMap(
                    new LinkedHashMap<>(MAX_INDEXES, 0.75f, true) {
                        @Override
                        protected boolean removeEldestEntry(
                                Map.Entry<List<Path>, Map<String, Face>> eldest) {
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
        return embed(pdf, fonts, false);
    }

    /**
     * Embed font programs keyed by exact {@code /BaseFont}, optionally stripping digital
     * signatures so that the output remains valid and unsigned.
     *
     * @param stripSignatures when true, digital signature fields, {@code /ByteRange}, and
     *                        permissions dictionaries are stripped before embedding
     */
    public static byte[] embed(byte[] pdf, Map<String, byte[]> fonts, boolean stripSignatures) {
        if (pdf == null || pdf.length == 0) throw new IllegalArgumentException("pdf must not be empty");
        if (fonts == null || fonts.isEmpty()) return pdf;
        Map<String, byte[]> normalized = new LinkedHashMap<>();
        Map<String, byte[]> originals = new HashMap<>();
        for (var entry : fonts.entrySet()) {
            String rawName = entry.getKey();
            String name = rawName == null ? "" : rawName.trim().replaceFirst("^/", "");
            byte[] data = entry.getValue();
            if (name.isBlank() || (rawName != null && rawName.indexOf('\0') >= 0)
                    || data == null || data.length == 0) {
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
        byte[] out = QpdfLib.embedFonts(pdf, normalized, false, stripSignatures);
        if (out == null) throw new JPDFiumException("no font matching /BaseFont " + normalized.keySet());
        return out;
    }

    /** File-backed variant of {@link #embed(byte[], Map)}. */
    public static byte[] embed(Path input, Map<String, byte[]> fonts) throws IOException {
        return embed(input, fonts, false);
    }

    /** File-backed variant of {@link #embed(byte[], Map, boolean)}. */
    public static byte[] embed(Path input, Map<String, byte[]> fonts, boolean stripSignatures) throws IOException {
        return embed(Files.readAllBytes(input), fonts, stripSignatures);
    }

    /** Alias of {@link #embed(byte[], Map)}. */
    public static byte[] replace(byte[] pdf, Map<String, byte[]> fonts) {
        return embed(pdf, fonts, false);
    }

    /** Alias of {@link #embed(byte[], Map, boolean)}. */
    public static byte[] replace(byte[] pdf, Map<String, byte[]> fonts, boolean stripSignatures) {
        return embed(pdf, fonts, stripSignatures);
    }

    /** Alias of {@link #embed(Path, Map)}. */
    public static byte[] replace(Path input, Map<String, byte[]> fonts) throws IOException {
        return embed(input, fonts, false);
    }

    /** Alias of {@link #embed(Path, Map, boolean)}. */
    public static byte[] replace(Path input, Map<String, byte[]> fonts, boolean stripSignatures) throws IOException {
        return embed(input, fonts, stripSignatures);
    }

    /** The 62 basic alphanumerics Stirling-PDF's text editor probes. */
    public static final Set<Integer> BASIC_ALNUM = basicAlnum();

    /** Printable ASCII, U+0020 through U+007E. */
    public static final Set<Integer> PRINTABLE_ASCII = range(0x20, 0x7E);

    /**
     * Latin letters and digits through Latin Extended-B, including accented characters such as
     * {@code é}, {@code ł}, {@code ő} and {@code ȩ}.
     */
    public static final Set<Integer> LATIN_ALNUM = latinAlnum();

    /**
     * Printable ASCII plus the full Latin-1 Supplement and Latin Extended-A/B blocks; includes
     * punctuation, currency signs, symbols and accented letters.
     */
    public static final Set<Integer> LATIN_TEXT = latinText();

    private static Set<Integer> basicAlnum() {
        Set<Integer> out = new LinkedHashSet<>(62);
        for (int c = '0'; c <= '9'; c++) out.add(c);
        for (int c = 'A'; c <= 'Z'; c++) out.add(c);
        for (int c = 'a'; c <= 'z'; c++) out.add(c);
        return Collections.unmodifiableSet(out);
    }

    private static Set<Integer> range(int first, int last) {
        Set<Integer> out = new LinkedHashSet<>(last - first + 1);
        for (int c = first; c <= last; c++) out.add(c);
        return Collections.unmodifiableSet(out);
    }

    private static Set<Integer> latinAlnum() {
        Set<Integer> out = new LinkedHashSet<>(BASIC_ALNUM);
        for (int c = 0x00C0; c <= 0x024F; c++) {
            if (Character.isLetterOrDigit(c)) out.add(c);
        }
        return Collections.unmodifiableSet(out);
    }

    private static Set<Integer> latinText() {
        Set<Integer> out = new LinkedHashSet<>(PRINTABLE_ASCII);
        for (int c = 0x00A0; c <= 0x024F; c++) out.add(c);
        return Collections.unmodifiableSet(out);
    }

    private static boolean hasPdfHeader(byte[] data) {
        if (data == null || data.length < 5) return false;
        int limit = Math.min(data.length - 5, 1024);
        for (int i = 0; i <= limit; i++) {
            if (data[i] == '%' && data[i + 1] == 'P' && data[i + 2] == 'D'
                    && data[i + 3] == 'F' && data[i + 4] == '-') {
                return true;
            }
        }
        return false;
    }

    /**
     * Expand every embedded TrueType/OpenType font whose cmap does not cover the 62 basic
     * alphanumerics, using a full donor face from {@code fontDirs}. This is the condition
     * Stirling-PDF's text editor reports as "subset font missing glyphs"; the document text
     * itself is not changed. See {@link #expandCoverage(byte[], Set, Path...)}.
     */
    public static Result expandBasicAlnumCoverage(byte[] pdf, Path... fontDirs) throws IOException {
        return expandCoverage(pdf, BASIC_ALNUM, fontDirs);
    }

    /** Basic-alphanumeric expansion with explicit donor programs keyed by base font name. */
    public static Result expandBasicAlnumCoverage(
            byte[] pdf, Map<String, byte[]> donorPrograms) throws IOException {
        return expandCoverage(pdf, BASIC_ALNUM, donorPrograms);
    }

    /** Expand fonts until printable ASCII (U+0020..U+007E) is covered. */
    public static Result expandPrintableAsciiCoverage(byte[] pdf, Path... fontDirs) throws IOException {
        return expandCoverage(pdf, PRINTABLE_ASCII, fontDirs);
    }

    /** Expand fonts until Latin letters and digits through Latin Extended-B are covered. */
    public static Result expandLatinAlnumCoverage(byte[] pdf, Path... fontDirs) throws IOException {
        return expandCoverage(pdf, LATIN_ALNUM, fontDirs);
    }

    /**
     * Expand fonts until printable ASCII, Latin-1 Supplement, Latin Extended-A and Latin
     * Extended-B are covered. This is the broadest preset that common installed Latin donor
     * faces cover in full.
     */
    public static Result expandLatinCoverage(byte[] pdf, Path... fontDirs) throws IOException {
        return expandCoverage(pdf, LATIN_TEXT, fontDirs);
    }

    /**
     * Expand embedded font programs until their cmaps cover {@code requiredCodepoints}.
     *
     * <p>For each embedded font with a readable Unicode cmap that is missing a required
     * codepoint, this resolves a full donor face by font name, verifies the donor covers both
     * the required codepoints and every codepoint the document actually uses, and replaces
     * the program. CID fonts are replaced through the verified CID remap path, which rebuilds
     * {@code /CIDToGIDMap} and the ToUnicode-derived mapping while preserving the PDF's
     * existing {@code /W} advances; simple fonts keep their PDF encoding. Fonts without a cmap
     * (for example symbolic Type 1 programs) and
     * fonts with no resolvable donor are reported unresolved and left untouched.
     *
     * <p>This remakes the font program's cmap, not the PDF text layer. Existing glyphs and
     * rendered content are preserved; the donor's extra glyphs become available to text
     * editors that probe the embedded face.
     *
     * @param requiredCodepoints Unicode scalar values the resulting font cmaps must cover
     * @param fontDirs donor font directories; the system font index when empty
     * @return rewritten PDF, replaced font names, unresolved names and per-font statuses
     */
    public static Result expandCoverage(
            byte[] pdf, Set<Integer> requiredCodepoints, Path... fontDirs) throws IOException {
        return expandCoverageInternal(pdf, requiredCodepoints, Map.of(), fontDirs);
    }

    /**
     * Expand cmaps using explicit donor programs keyed by exact {@code /BaseFont} (with or
     * without the leading slash). This works for any font family without installing it or
     * relying on a bundled/system font index.
     *
     * @param donorPrograms donor font bytes keyed by the PDF's exact base font name
     */
    public static Result expandCoverage(
            byte[] pdf, Set<Integer> requiredCodepoints, Map<String, byte[]> donorPrograms)
            throws IOException {
        return expandCoverageInternal(
                pdf,
                requiredCodepoints,
                donorPrograms == null ? Map.of() : Map.copyOf(donorPrograms));
    }

    private static Result expandCoverageInternal(
            byte[] pdf,
            Set<Integer> requiredCodepoints,
            Map<String, byte[]> explicitDonors,
            Path... fontDirs)
            throws IOException {
        if (pdf == null || pdf.length == 0) throw new IllegalArgumentException("pdf must not be empty");
        if (!hasPdfHeader(pdf)) {
            throw new IllegalArgumentException("pdf must contain a %PDF- header");
        }
        if (requiredCodepoints == null || requiredCodepoints.isEmpty()) {
            return new Result(pdf, List.of(), List.of(), List.of());
        }
        Set<Integer> required = Set.copyOf(requiredCodepoints);
        PdfFontAuditor.FontInventorySnapshot before = PdfFontAuditor.inspectInventory(pdf);
        Map<String, Set<Integer>> used = null;
        Map<String, byte[]> replacements = new LinkedHashMap<>();
        List<FontStatus> statuses = new ArrayList<>();
        Map<Face, byte[]> operationPrograms = new HashMap<>();
        Set<String> seen = new HashSet<>();
        for (PdfFontAuditor.FontResource resource : before.allResources()) {
            String baseName = resource.baseName();
            if (baseName.isBlank()
                    || "Type3".equalsIgnoreCase(resource.subtype())
                    || !seen.add(baseName)) {
                continue;
            }
            if (!resource.embedded()) {
                statuses.add(new FontStatus(baseName, "", -1, false,
                        "not embedded; run embedMissing first"));
                continue;
            }
            byte[] current = QpdfLib.fontProgram(pdf, baseName);
            if (current == null) {
                statuses.add(new FontStatus(baseName, "", -1, false,
                        "no readable embedded program"));
                continue;
            }
            FontNormalizer.FontClassification classification;
            try {
                classification = FontNormalizer.classify(current);
            } catch (RuntimeException e) {
                statuses.add(new FontStatus(baseName, "", -1, true,
                        "cmap unreadable; skipped"));
                continue;
            }
            if (!classification.hasCmap() && !(resource.cid() && resource.hasToUnicode())) {
                statuses.add(new FontStatus(baseName, "", -1, true,
                        "no Unicode cmap to expand"));
                continue;
            }
            String uncovered = coverageGap(current, required);
            if (uncovered == null) {
                statuses.add(new FontStatus(baseName, "", -1, true, "coverage complete"));
                continue;
            }
            byte[] donorProgram;
            String donorSource = "";
            int donorFsType = -1;
            try {
                if (!explicitDonors.isEmpty()) {
                    donorProgram = explicitDonors.get(baseName);
                    if (donorProgram == null) donorProgram = explicitDonors.get("/" + baseName);
                    if (donorProgram == null) {
                        statuses.add(new FontStatus(baseName, "", -1, true,
                                "no explicit donor; skipped"));
                        continue;
                    }
                    donorSource = "explicit";
                    donorProgram = singleFace(donorProgram, baseName);
                } else {
                    Face exact = exactFace(baseName, fontDirs);
                    if (exact == null) {
                        statuses.add(new FontStatus(baseName, "", -1, true,
                                "no exact donor; skipped"));
                        continue;
                    }
                    donorSource = source(exact);
                    donorFsType = exact.fsType();
                    donorProgram = singleFace(program(exact, operationPrograms), baseName);
                }
            } catch (IOException e) {
                statuses.add(new FontStatus(baseName, donorSource, donorFsType, false,
                        "donor program unreadable"));
                continue;
            }
            if (used == null) {
                try {
                    used = usedCodepoints(pdf);
                } catch (Exception e) {
                    used = Map.of();
                }
            }
            Set<Integer> needed = new LinkedHashSet<>(required);
            needed.addAll(used.getOrDefault(key(baseName), Set.of()));
            String donorGap = coverageGap(donorProgram, needed);
            if (donorGap != null) {
                statuses.add(new FontStatus(baseName, donorSource, donorFsType, false,
                        "donor lacks U+" + donorGap));
                continue;
            }
            replacements.put(baseName, donorProgram);
            statuses.add(new FontStatus(baseName, donorSource, donorFsType, true,
                    "donor covers required codepoints"));
        }
        byte[] out = pdf;
        if (!replacements.isEmpty()) {
            try {
                byte[] rewritten = QpdfLib.embedFonts(pdf, replacements, false, false, true);
                if (rewritten == null) {
                    return new Result(pdf, List.of(),
                            replacements.keySet().stream().sorted().toList(),
                            withReason(statuses, "native replace rejected the font set"));
                }
                out = rewritten;
            } catch (RuntimeException e) {
                return new Result(pdf, List.of(),
                        replacements.keySet().stream().sorted().toList(),
                        withReason(statuses, "native replace failed: " + e.getMessage()));
            }
        }
        List<String> replaced = new ArrayList<>();
        List<String> unresolved = new ArrayList<>();
        List<FontStatus> finalStatuses = new ArrayList<>(statuses.size());
        for (FontStatus status : statuses) {
            if (!status.resolved() || !replacements.containsKey(status.baseName())) {
                if (!status.resolved()) unresolved.add(status.baseName());
                finalStatuses.add(status);
                continue;
            }
            byte[] after = QpdfLib.fontProgram(out, status.baseName());
            if (after != null && coverageGap(after, required) == null) {
                replaced.add(status.baseName());
                finalStatuses.add(new FontStatus(status.baseName(), status.source(),
                        status.fsType(), true, "expanded"));
            } else {
                unresolved.add(status.baseName());
                finalStatuses.add(new FontStatus(status.baseName(), status.source(),
                        status.fsType(), false, "native replacement left the cmap incomplete"));
            }
        }
        return new Result(out, List.copyOf(replaced), List.copyOf(unresolved),
                List.copyOf(finalStatuses));
    }

    private static List<FontStatus> withReason(List<FontStatus> statuses, String reason) {
        List<FontStatus> out = new ArrayList<>(statuses.size());
        for (FontStatus status : statuses) {
            out.add(status.resolved()
                    ? new FontStatus(status.baseName(), status.source(), status.fsType(), false,
                            reason)
                    : status);
        }
        return out;
    }

    /** Resolve only a face whose own name matches the PDF font, never a metric alias. */
    private static Face exactFace(String baseName, Path... fontDirs) {
        Map<String, Face> index = indexFor(fontDirs);
        for (String candidate : new LinkedHashSet<>(List.of(exactKey(baseName), key(baseName)))) {
            if (candidate.isEmpty()) continue;
            Face face = index.get(candidate);
            if (face != null && face.embeddable()) return face;
        }
        return null;
    }

    /**
     * Embed every non-embedded font in use from {@code fontDirs}, searched recursively and
     * indexed once per distinct list; the system font directories when none are given.
     */
    public static Result embedMissing(byte[] pdf, Path... fontDirs) throws IOException {
        return embedMissing(pdf, false, fontDirs);
    }

    /**
     * Embed every non-embedded font resource, optionally stripping digital signatures so
     * signed documents can have missing fonts embedded.
     */
    public static Result embedMissing(byte[] pdf, boolean stripSignatures, Path... fontDirs) throws IOException {
        return embedMissingCore(pdf, stripSignatures, false, fontDirs);
    }

    private static Result embedMissingCore(
            byte[] pdf, boolean stripSignatures, boolean includeInvisibleText, Path... fontDirs)
            throws IOException {
        if (pdf == null || pdf.length == 0) {
            return new Result(pdf == null ? new byte[0] : pdf, List.of(), List.of(), List.of());
        }
        PdfFontAuditor.FontInventorySnapshot before = PdfFontAuditor.inspectInventory(pdf);
        List<PdfFontAuditor.FontResource> resources = before.unembeddedResources();
        Set<String> corrupt = new LinkedHashSet<>(before.corruptEmbeddedKeys());
        Set<String> names = new LinkedHashSet<>(corrupt);
        Map<String, String> blockers = new HashMap<>();
        for (PdfFontAuditor.FontResource resource : resources) {
            names.add(resource.baseName());
            String blocker = substitutionBlocker(resource);
            if (blocker != null) blockers.putIfAbsent(resource.baseName(), blocker);
        }
        List<String> missing = List.copyOf(names);
        if (missing.isEmpty()) return new Result(pdf, List.of(), List.of(), List.of());
        PdfFontAuditor.FontUsageScan usage = null;
        Map<String, Set<Integer>> usedCodepoints = Map.of();
        try (PdfDocument doc = PdfDocument.open(pdf)) {
            usage = PdfFontAuditor.scanFontUsage(doc);
            usedCodepoints = usedCodepoints(doc);
        } catch (Exception _) {
            // If the document cannot be walked, do not suppress any font.
        }
        Map<String, Face> bundled = fontDirs.length == 0 ? bundledFaces() : null;
        Map<String, Face> index = null;
        Map<String, byte[]> found = new LinkedHashMap<>();
        Map<String, byte[]> corruptFound = new LinkedHashMap<>();
        Map<Face, byte[]> operationPrograms = new HashMap<>();
        List<FontStatus> statuses = new ArrayList<>(missing.size());
        for (String name : missing) {
            // Best-effort embedding may skip fonts whose text is entirely invisible
            // (render mode 3). The strict path must not: PDF/A-2 6.2.11.5 requires
            // invisible-text fonts to carry an embedded program too.
            if (!includeInvisibleText
                    && usage != null
                    && !usage.visible().isEmpty()
                    && usage.invisibleOnly(key(name))) {
                statuses.add(new FontStatus(name, "", -1, false,
                        "font is only used in invisible text (Tr 3)"));
                continue;
            }
            String blocker = blockers.get(name);
            if (blocker != null) {
                statuses.add(new FontStatus(name, "", -1, false, blocker));
                continue;
            }
            String key = key(name);
            Face face = null;
            boolean fromBundledFallback = false;
            if (bundled != null) {
                for (String candidate : nameKeys(name)) {
                    face = bundled.get(candidate);
                    if (face != null && face.embeddable()) break;
                    face = null;
                }
            }
            if (face == null) {
                if (index == null) index = indexFor(fontDirs);
                for (String candidate : nameKeys(name)) {
                    face = index.get(candidate);
                    if (face != null && face.embeddable()) break;
                    face = null;
                }
            }
            if (face == null && bundled != null) {
                face = resolveName(bundled, name);
                fromBundledFallback = face != null;
            }
            if (face == null) {
                if (index == null) index = indexFor(fontDirs);
                face = resolveName(index, name);
            }
            if (face == null && bundled != null) {
                Face bundledAlt = restrictedName(bundled, name);
                if (bundledAlt != null && bundledAlt.embeddable()) {
                    face = bundledAlt;
                    fromBundledFallback = true;
                }
            }
            if (face == null) {
                if (index == null) index = indexFor(fontDirs);
                Face restricted = restrictedName(index, name);
                statuses.add(restricted == null
                        ? new FontStatus(name, "", -1, false, "no matching font")
                        : new FontStatus(name, source(restricted), restricted.fsType(), false,
                                "embedding restricted by fsType " + restricted.fsType()));
                continue;
            }
            byte[] data = program(face, operationPrograms);
            Set<Integer> needed = usedCodepoints.get(key);
            String missingCp = uncoveredCodepoint(data, needed);
            if (missingCp != null && fromBundledFallback) {
                if (index == null) index = indexFor(fontDirs);
                Face alt = resolveName(index, name);
                if (alt != null && !alt.equals(face)) {
                    byte[] altData = program(alt, operationPrograms);
                    if (uncoveredCodepoint(altData, needed) == null) {
                        face = alt;
                        data = altData;
                        missingCp = null;
                    }
                }
            }
            if (missingCp != null) {
                statuses.add(new FontStatus(name, source(face), face.fsType(), false,
                        "candidate font does not cover used codepoint U+" + missingCp));
                continue;
            }
            int fsType = programFsType(face, data);
            if (!embeddableProgram(fsType)) {
                statuses.add(new FontStatus(name, source(face), fsType, false,
                        "embedding restricted by fsType " + fsType));
                continue;
            }
            if (corrupt.contains(name)) {
                corruptFound.put(name, singleFace(data, name));
            } else {
                found.put(name, singleFace(data, name));
            }
            statuses.add(new FontStatus(name, source(face), fsType, true, "embedded"));
        }
        byte[] out = pdf;
        if (!found.isEmpty()) {
            out = QpdfLib.embedFonts(out, found, true, stripSignatures);
        }
        if (out != null && !corruptFound.isEmpty()) {
            out = QpdfLib.embedFonts(out, corruptFound, false, stripSignatures, true);
        }
        if (found.isEmpty() && corruptFound.isEmpty()) out = null;
        if (out == null) {
            List<FontStatus> failed = new ArrayList<>(statuses.size());
            for (FontStatus status : statuses) {
                failed.add(status.resolved()
                        ? new FontStatus(status.baseName(), status.source(), status.fsType(), false,
                                "native embedder left the font unchanged (glyph order or width coverage)")
                        : status);
            }
            return new Result(pdf, List.of(), missing, failed);
        }
        PdfFontAuditor.FontInventorySnapshot after = PdfFontAuditor.inspectInventory(out);
        Set<String> remaining = new LinkedHashSet<>(after.unembeddedNames());
        remaining.addAll(after.corruptEmbeddedKeys());
        List<FontStatus> finalStatuses = new ArrayList<>(statuses.size());
        for (FontStatus status : statuses) {
            finalStatuses.add(status.resolved()
                            && (remaining.contains(status.baseName()))
                    ? new FontStatus(status.baseName(), status.source(), status.fsType(), false,
                            "native embedder left the font unchanged")
                    : status);
        }
        return new Result(out,
                missing.stream()
                        .filter(n -> !remaining.contains(n))
                        .toList(),
                List.copyOf(remaining), finalStatuses);
    }

    /**
     * Coverage gap for the cmap-expansion path. Unlike {@link #uncoveredCodepoint}, an
     * unreadable program is reported as unknown instead of silently treated as complete.
     */
    private static String coverageGap(byte[] font, Set<Integer> codepoints) {
        if (font == null || font.length == 0 || codepoints == null || codepoints.isEmpty()) {
            return null;
        }
        int[] cps = codepoints.stream().mapToInt(Integer::intValue).toArray();
        boolean[] covered;
        try {
            covered = FontLib.coversText(font, cps);
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return "?";
        }
        if (covered == null) return "?";
        for (int i = 0; i < covered.length; i++) {
            if (!covered[i]) return Integer.toHexString(cps[i]).toUpperCase(Locale.ROOT);
        }
        return null;
    }

    private static String uncoveredCodepoint(byte[] data, Set<Integer> needed) {
        if (needed == null || needed.isEmpty()) return null;
        int[] cps = needed.stream().mapToInt(Integer::intValue).toArray();
        boolean[] covered;
        try {
            covered = FontLib.coversText(data, cps);
        } catch (Throwable t) {
            NativeRuntime.rethrowFatal(t);
            return null;
        }
        if (covered == null) return null;
        for (int i = 0; i < covered.length; i++) {
            if (!covered[i]) return Integer.toHexString(cps[i]).toUpperCase(Locale.ROOT);
        }
        return null;
    }

    /**
     * Embed missing fonts and reject any result that still has an unembedded font.
     *
     * @throws JPDFiumException when a font could not be embedded, including a CID font with a
     *     predefined CMap whose code-to-glyph mapping cannot be preserved
     */
    public static Result embedMissingStrict(byte[] pdf, Path... fontDirs) throws IOException {
        return embedMissingStrict(pdf, false, fontDirs);
    }

    /**
     * Embed missing fonts, optionally stripping signatures, and reject any result that still has
     * an unembedded font. Fonts used only by invisible text (render mode 3) are embedded too:
     * PDF/A-2 6.2.11.5 requires them to carry a font program, so the strict path never skips
     * them the way the best-effort {@link #embedMissing(byte[], boolean, Path...)} entry does.
     */
    public static Result embedMissingStrict(byte[] pdf, boolean stripSignatures, Path... fontDirs) throws IOException {
        if (!QpdfLib.isFontInventorySupported()) {
            throw new JPDFiumException(
                    "strict font embedding requires the native font inventory");
        }
        return embedMissingCore(pdf, stripSignatures, true, fontDirs).requireAllEmbedded();
    }

    /**
     * The native bridge can rewrite {@code /CIDToGIDMap} and {@code /ToUnicode} for
     * Identity-encoded CID fonts and for predefined CJK CMaps (Adobe-Japan1 {@code 90ms-RKSJ-H},
     * {@code 90ms-RKSJ-V}, {@code 90msp-RKSJ-H}, {@code 90msp-RKSJ-V}, Adobe-Korea1 {@code KSC-EUC-H},
     * {@code KSC-EUC-V}, Adobe-GB1 {@code GB-EUC-H}, {@code GB-EUC-V}), whose code-to-CID and
     * CID-to-Unicode mappings are bundled. Other predefined CMaps or an existing CID-to-GID stream carry an ordering that a substitute program does not
     * share; embedding them would keep the document renderable but change its text.
     */
    private static String substitutionBlocker(PdfFontAuditor.FontResource resource) {
        if (!resource.cidKnown()) {
            return "page-audit fallback cannot establish whether the font is CID";
        }
        boolean supportedCjk = isSupportedCjkPredefinedCMap(resource.encoding());
        if (!resource.hasToUnicode() && !isAscii(resource.baseName()) && !supportedCjk) {
            // Legacy CJK producers put GBK/Shift-JIS bytes in /BaseFont and rely on the
            // original font's glyph order. A substitute would change both text extraction
            // and the drawn glyphs because there is no /ToUnicode to preserve.
            return "legacy non-ASCII /BaseFont without /ToUnicode cannot be mapped safely";
        }
        if (!resource.cid()) {
            String encoding = resource.encoding();
            if (!encoding.isEmpty() && !"custom".equals(encoding)
                    && !"WinAnsiEncoding".equals(encoding)
                    && !"MacRomanEncoding".equals(encoding)
                    && !"StandardEncoding".equals(encoding)) {
                return "unknown simple-font encoding " + encoding
                        + " cannot be mapped without the original glyph names";
            }
            String normalized = key(resource.baseName());
            boolean symbolicFamily = normalized.startsWith("symbol")
                    || normalized.startsWith("standardsymbol")
                    || normalized.startsWith("zapfdingbats")
                    || normalized.startsWith("dingbats");
            if (symbolicFamily && resource.encoding().isEmpty()) {
                // A built-in Symbol/ZapfDingbats encoding maps codes through the
                // producer's glyph names, not through Unicode. A substitute
                // program without the same glyph-name table would silently
                // change every character, so leave it unresolved.
                return "built-in symbolic encoding cannot be preserved by a substitute program";
            }
            return null;
        }
        boolean identityEncoding = "Identity-H".equals(resource.encoding())
                || "Identity-V".equals(resource.encoding())
                || supportedCjk;
        if (!identityEncoding) {
            return "CID encoding: predefined CMap " + resource.encoding()
                    + " cannot be rewritten without a verified code-to-glyph mapping";
        }
        boolean identityMap = resource.cidToGidMap().isEmpty()
                || "Identity".equals(resource.cidToGidMap());
        if (!identityMap) {
            return "CIDToGIDMap " + resource.cidToGidMap()
                    + " carries a glyph order a substitute program does not share";
        }
        return null;
    }

    static boolean safeToSubstitute(PdfFontAuditor.FontResource resource) {
        return substitutionBlocker(resource) == null;
    }

    private static boolean isSupportedCjkPredefinedCMap(String encoding) {
        return "90ms-RKSJ-H".equals(encoding)
                || "90ms-RKSJ-V".equals(encoding)
                || "90msp-RKSJ-H".equals(encoding)
                || "90msp-RKSJ-V".equals(encoding)
                || "KSC-EUC-H".equals(encoding)
                || "KSC-EUC-V".equals(encoding)
                || "GB-EUC-H".equals(encoding)
                || "GB-EUC-V".equals(encoding);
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
        boolean allowCjkHints = fontDirs.length == 0;
        Face face = resolveName(index, baseName, allowCjkHints);
        if (face != null) {
            return new FontStatus(baseName, source(face), face.fsType(), true, "available");
        }
        Face restricted = restrictedName(index, baseName, allowCjkHints);
        return restricted == null
                ? new FontStatus(baseName, "", -1, false, "no matching font")
                : new FontStatus(baseName, source(restricted), restricted.fsType(), false,
                        "embedding restricted by fsType " + restricted.fsType());
    }

    private static List<Path> configuredFontDirs() {
        List<Path> dirs = new ArrayList<>(SYSTEM_FONT_DIRS);
        String extra = System.getProperty("jpdfium.font.path");
        if (extra == null || extra.isBlank()) extra = System.getenv("JPDFIUM_FONT_PATH");
        if (extra != null) {
            for (String part : extra.split(Pattern.quote(java.io.File.pathSeparator))) {
                if (!part.isBlank()) dirs.add(Path.of(part));
            }
        }
        return List.copyOf(dirs);
    }

    private static Map<String, Face> indexFor(Path... fontDirs) {
        // An empty key selects the default index, which puts the bundled pack
        // ahead of system fonts. Passing the directory list here would make the
        // default index look like a caller-supplied list and let a system face
        // shadow the deterministic bundled fallback.
        List<Path> dirs = fontDirs.length == 0 ? List.of() : List.of(fontDirs);
        Map<String, Face> index = INDEXES.computeIfAbsent(dirs, PdfFontEmbedder::index);
        if (fontDirs.length == 0) return index;
        boolean hasLocalFace = index.values().stream().anyMatch(face -> face.resource() == null);
        if (!hasLocalFace) return index;
        // Caller-supplied directories are authoritative; the bundled pack is only
        // a fallback when no directories were given.
        Map<String, Face> isolated = new HashMap<>(index);
        isolated.entrySet().removeIf(entry -> entry.getValue().resource() != null);
        return isolated;
    }

    private static String source(Face face) {
        return face.resource() != null ? face.resource() : face.path().toString();
    }

    /** File-backed variant that lets native qpdf read the input and write the output. */
    public static FileResult embedMissingTo(Path input, Path output, Path... fontDirs)
            throws IOException {
        return embedMissingTo(input, output, false, fontDirs);
    }

    /** File-backed variant that lets native qpdf read the input and write the output, optionally stripping signatures. */
    public static FileResult embedMissingTo(
            Path input, Path output, boolean stripSignatures, Path... fontDirs) throws IOException {
        List<PdfFontAuditor.FontResource> resources =
                PdfFontAuditor.unembeddedResources(input);
        Map<String, String> blockers = new HashMap<>();
        for (PdfFontAuditor.FontResource resource : resources) {
            String blocker = substitutionBlocker(resource);
            if (blocker != null) blockers.putIfAbsent(resource.baseName(), blocker);
        }
        List<String> allMissing = resources.stream()
                .map(PdfFontAuditor.FontResource::baseName)
                .distinct()
                .toList();
        if (allMissing.isEmpty()) {
            if (!Files.exists(output) || !Files.isSameFile(input, output)) {
                Files.copy(input, output, StandardCopyOption.REPLACE_EXISTING);
            }
            return new FileResult(List.of(), List.of());
        }
        Map<String, byte[]> found = programsFor(allMissing, blockers, fontDirs);
        if (found.isEmpty()
                || !QpdfLib.embedFontsToFile(input, output, found, true, stripSignatures)) {
            if (!Files.exists(output) || !Files.isSameFile(input, output)) {
                Files.copy(input, output, StandardCopyOption.REPLACE_EXISTING);
            }
            return new FileResult(List.of(), allMissing);
        }
        List<String> unresolved = nonEmbedded(output);
        return new FileResult(
                allMissing.stream().filter(n -> !unresolved.contains(n)).toList(), unresolved);
    }

    private static Map<String, byte[]> programsFor(
            List<String> missing, Map<String, String> blockers, Path... fontDirs)
            throws IOException {
        Map<String, Face> index = indexFor(fontDirs);
        Map<String, byte[]> found = new LinkedHashMap<>();
        Map<Face, byte[]> operationPrograms = new HashMap<>();
        for (String name : missing) {
            if (blockers.containsKey(name)) continue;
            Face face = resolveName(index, name);
            if (face == null) continue;
            byte[] data = program(face, operationPrograms);
            if (!embeddableProgram(programFsType(face, data))) continue;
            found.put(name, singleFace(data, name));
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
        return embedMissing(input, false, fontDirs);
    }

    /** File-backed variant of {@link #embedMissing(byte[], boolean, Path...)}. */
    public static Result embedMissing(Path input, boolean stripSignatures, Path... fontDirs) throws IOException {
        return embedMissing(Files.readAllBytes(input), stripSignatures, fontDirs);
    }

    private static Face preferEmbeddable(Face existing, Face replacement) {
        if (!existing.embeddable() && replacement.embeddable()) return replacement;
        if (existing.embeddable() && !replacement.embeddable()) return existing;
        // A real installed face beats a bundled alias with the same name.
        if (existing.resource() != null && replacement.resource() == null) return replacement;
        return existing;
    }

    private static Face resolveName(Map<String, Face> index, String name) {
        return lookupName(index, name, true, true);
    }

    private static Face resolveName(
            Map<String, Face> index, String name, boolean allowCjkHints) {
        return lookupName(index, name, true, allowCjkHints);
    }

    private static Face restrictedName(Map<String, Face> index, String name) {
        return restrictedName(index, name, true);
    }

    private static Face restrictedName(
            Map<String, Face> index, String name, boolean allowCjkHints) {
        Face face = lookupName(index, name, false, allowCjkHints);
        return face != null && !face.embeddable() ? face : null;
    }
    private static Face lookupName(
            Map<String, Face> index, String name, boolean embeddableOnly, boolean allowCjkHints) {
        String exactName = exactKey(name);
        if (!exactName.isEmpty()) {
            Face exact = index.get(exactName);
            if (exact != null && (!embeddableOnly || exact.embeddable())) return exact;
        }
        List<String> candidates = nameKeys(name);
        for (String candidate : candidates) {
            if (candidate.isEmpty()) continue;
            Face exact = index.get(candidate);
            if (exact != null && (!embeddableOnly || exact.embeddable())) return exact;
        }
        for (String candidate : candidates) {
            Face fallback = lookupFallback(index, candidate, embeddableOnly, allowCjkHints);
            if (fallback != null) return fallback;
        }
        return null;
    }

    static List<String> nameKeys(String name) {
        List<String> keys = new ArrayList<>(2);
        String direct = key(name);
        if (!direct.isEmpty()) keys.add(direct);
        boolean latin1 = !name.isEmpty() && name.chars().allMatch(c -> c <= 0xFF);
        if (latin1) {
            try {
                String decoded = StandardCharsets.UTF_8.newDecoder()
                        .onMalformedInput(CodingErrorAction.REPORT)
                        .onUnmappableCharacter(CodingErrorAction.REPORT)
                        .decode(ByteBuffer.wrap(name.getBytes(StandardCharsets.ISO_8859_1)))
                        .toString();
                String decodedKey = key(decoded);
                if (!decodedKey.isEmpty() && !keys.contains(decodedKey)) keys.add(decodedKey);
            } catch (CharacterCodingException ignored) {
                // Not a UTF-8 byte sequence after the Latin-1 round trip.
            }
        }
        return keys;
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
                for (String suffix : STRIPPED_SUFFIXES) {
                    int separator = end - suffix.length() - 1;
                    if (separator >= start
                            && (name.charAt(separator) == '-' || name.charAt(separator) == ',')
                            && name.regionMatches(true, separator + 1, suffix, 0, suffix.length())) {
                        end = separator;
                        trimmed = true;
                        break;
                    }
                }
            }
        }
        StringBuilder normalized = new StringBuilder(end - start);
        for (int i = start; i < end; ) {
            if (name.regionMatches(true, i, "PS", 0, 2)
                    && (i + 2 == end || name.charAt(i + 2) == '-'
                            || (i + 4 == end && name.regionMatches(true, i + 2, "MT", 0, 2)))) {
                i += 2;
                continue;
            }
            if (i + 2 == end && name.regionMatches(true, i, "MT", 0, 2)) break;
            if (name.regionMatches(true, i, "TM", 0, 2) && !alnumAfter(name, i + 2, end)) {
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

    private static Map<String, Set<Integer>> usedCodepoints(byte[] pdf) {
        try (PdfDocument doc = PdfDocument.open(pdf)) {
            return usedCodepoints(doc);
        } catch (Exception e) {
            return Map.of();
        }
    }

    private static Map<String, Set<Integer>> usedCodepoints(PdfDocument doc) {
        Map<String, Set<Integer>> result = new HashMap<>();
        try {
            for (PageText page : PdfTextExtractor.extractAll(doc)) {
                for (TextChar ch : page.chars()) {
                    if (ch.unicode() <= 0 || ch.fontName() == null || ch.fontName().isEmpty()) {
                        continue;
                    }
                    // PDFium reports raw character codes for glyphs without a
                    // Unicode mapping and U+FFFD when a ToUnicode entry is
                    // missing entirely. Requiring a substitute to "cover" those
                    // would reject every candidate (no fallback font carries a
                    // C0/C1 control glyph), so control characters and the
                    // replacement marker are excluded from the required set.
                    // The original font never renders them through a real glyph
                    // mapping either, so dropping them cannot change the text.
                    if (ch.unicode() <= 0x1F || (ch.unicode() >= 0x7F && ch.unicode() <= 0x9F)
                            || ch.unicode() == 0xFFFD) {
                        continue;
                    }
                    result.computeIfAbsent(key(ch.fontName()), k -> new HashSet<>())
                            .add(ch.unicode());
                }
            }
        } catch (Exception _) {
            return Map.of();
        }
        return result;
    }

    private static boolean isKoreanFamilyKey(String key) {
        return key.contains("batang")
                || key.contains("gulim")
                || key.contains("dotum")
                || key.contains("gungsuh")
                || key.contains("nanum")
                || key.contains("malgun")
                || key.contains("baekmuk")
                || key.contains("myeongjo")
                || key.contains("haansoft");
    }

    private static Face lookupFallback(
            Map<String, Face> index, String key, boolean embeddableOnly, boolean allowCjkHints) {
        if (key.isEmpty()) return null;
        for (String candidate : scriptFallbackKeys(key)) {
            Face face = index.get(candidate);
            if (face != null && (!embeddableOnly || face.embeddable())) return face;
        }
        if (allowCjkHints && !isKoreanFamilyKey(key)) {
            for (String hint : CJK_FAMILY_HINTS) {
                if (key.contains(hint)) {
                    Face cjk = index.get("notosansscregular");
                    if (cjk != null && (!embeddableOnly || cjk.embeddable())) return cjk;
                    break;
                }
            }
        }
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

    /**
     * Candidate family keys for CJK and world-script fallbacks, in preference
     * order. A Japanese mincho/gothic face should not silently become a
     * Simplified-Chinese face when a script-specific face is installed.
     */
    static List<String> scriptFallbackKeys(String key) {
        if (key.isEmpty()) return List.of();
        List<String> keys = new ArrayList<>();
        boolean jp = containsAny(key, "mincho", "gothic", "heisei", "koz", "ryumin", "msgothic",
                "msmincho", "hiragino", "futogo", "shin", "toppan", "ipa");
        boolean kr = containsAny(key, "batang", "gulim", "dotum", "gungsuh", "nanum", "malgun",
                "baekmuk", "myeongjo", "haansoft");
        boolean tc = containsAny(key, "mingliu", "pmingliu", "msung", "dfkai", "lihei",
                "pingfangtc", "microsoftjhenghei", "jhenghei");
        boolean sc = containsAny(key, "simsun", "simhei", "fangsong", "stsong", "yahei", "songti",
                "kaiti", "pingfangsc", "microsoftyahei", "notosanssc");
        // Korean/Chinese family names often contain "gothic"/"song"; check
        // those scripts before the generic Japanese hint.
        if (kr) {
            keys.addAll(List.of("applegothic", "notosanskr"));
        } else if (tc) {
            keys.addAll(List.of("pingfangtc", "notosanstc"));
        } else if (sc) {
            keys.addAll(List.of("pingfangsc", "notosanssc"));
        } else if (jp) {
            if (containsAny(key, "mincho", "kozmin", "ryumin", "toppan")) keys.add("hiraginomincho");
            keys.addAll(List.of("hiraginosans", "hiraginokakugothicpro", "notosansjp"));
        }
        if (sc) keys.add("notosanssc");
        return keys;
    }

    private static boolean containsAny(String key, String... needles) {
        for (String needle : needles) {
            if (key.contains(needle)) return true;
        }
        return false;
    }

    private static boolean isFontExtension(String name) {
        int dot = name.lastIndexOf('.');
        if (dot < 0 || dot == name.length() - 1) return false;
        int length = name.length() - dot - 1;
        for (String extension : FONT_EXTENSIONS) {
            if (length == extension.length()
                    && name.regionMatches(true, dot + 1, extension, 0, length)) {
                return true;
            }
        }
        return false;
    }

    private static Map<String, Face> index(List<Path> dirs) {
        boolean bundledFirst = dirs.isEmpty();
        Map<String, Face> index = new HashMap<>();
        if (bundledFirst) index.putAll(bundledFaces());
        for (Path dir : bundledFirst ? configuredFontDirs() : dirs) {
            if (!Files.isDirectory(dir)) continue;
            List<Path> files = new ArrayList<>();
            try {
                Files.walkFileTree(
                        dir,
                        new SimpleFileVisitor<>() {
                            @Override
                            public FileVisitResult visitFile(
                                    Path file, BasicFileAttributes attrs) {
                                Path fileName = file.getFileName();
                                if (fileName == null) return FileVisitResult.CONTINUE;
                                String name = fileName.toString().toLowerCase(Locale.ROOT);
                                if ((attrs.isRegularFile()
                                                || (attrs.isSymbolicLink()
                                                    && Files.isRegularFile(file)))
                                        && isFontExtension(name)) {
                                    files.add(file);
                                }
                                return FileVisitResult.CONTINUE;
                            }

                            @Override
                            public FileVisitResult visitFileFailed(Path file, IOException exc) {
                                return FileVisitResult.CONTINUE;
                            }
                        });
            } catch (IOException | RuntimeException ignored) {
            }
            for (Path file : files.stream().sorted().toList()) indexFile(file, index);
        }
        if (!bundledFirst) bundledFaces().forEach(index::putIfAbsent);
        return index;
    }

    static Map<String, Face> parseBundledManifest(String manifest) {
        Map<String, Face> index = new HashMap<>();
        try (BufferedReader reader = new BufferedReader(new StringReader(manifest))) {
            String line;
            while ((line = reader.readLine()) != null) {
                if (line.isBlank() || line.startsWith("#")) continue;
                String[] columns = line.split("\t", 3);
                if (columns.length < 2) continue;
                String resource = columns[0].trim();
                String postScriptName = columns[1].trim();
                if (resource.isEmpty() || postScriptName.isEmpty()) continue;
                int fsType = -1;
                if (columns.length > 2) {
                    try {
                        fsType = Integer.parseInt(columns[2].trim());
                    } catch (NumberFormatException malformed) {
                        // A malformed durability hint means "unknown", not a broken pack.
                    }
                }
                index.putIfAbsent(
                        key(postScriptName),
                        new Face(null, FONT_RESOURCE_ROOT + resource, -1, 0, true, fsType));
            }
        } catch (IOException impossible) {
            throw new AssertionError(impossible);
        }
        return index;
    }

    private static Map<String, Face> bundledFaces() {
        Map<String, Face> cached = BUNDLED_FACES;
        if (cached != null) return cached;
        synchronized (PdfFontEmbedder.class) {
            if (BUNDLED_FACES != null) return BUNDLED_FACES;
            Map<String, Face> index = new HashMap<>();
            List<String> exactNames = new ArrayList<>();
            List<Face> faces = new ArrayList<>();
            try (InputStream manifest = PdfFontEmbedder.class.getResourceAsStream(FONT_MANIFEST)) {
                if (manifest == null) return Map.of();
                try (BufferedReader reader = new BufferedReader(
                        new InputStreamReader(manifest, StandardCharsets.UTF_8))) {
                    String line;
                    while ((line = reader.readLine()) != null) {
                        if (line.isBlank() || line.startsWith("#")) continue;
                        String[] columns = line.split("\t", 3);
                        if (columns.length < 2) continue;
                        String resource = columns[0].trim();
                        String postScriptName = columns[1].trim();
                        if (resource.isEmpty() || postScriptName.isEmpty()) continue;
                        int fsType = -1;
                        if (columns.length > 2) {
                            try {
                                fsType = Integer.parseInt(columns[2].trim());
                            } catch (NumberFormatException malformed) {
                                // Unknown durability is safer than failing the pack.
                            }
                        }
                        Face face = new Face(null, FONT_RESOURCE_ROOT + resource, -1, 0, true, fsType);
                        exactNames.add(postScriptName);
                        faces.add(face);
                        index.putIfAbsent(key(postScriptName), face);
                        index.putIfAbsent(exactKey(postScriptName), face);
                    }
                }
            } catch (IOException ignored) {
                // Do not cache a failed read; a later call can retry.
                return Map.of();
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
            BUNDLED_FACES = Map.copyOf(index);
            return BUNDLED_FACES;
        }
    }

    private static void indexFile(Path path, Map<String, Face> index) {
        try (FileChannel channel = FileChannel.open(path);
                Arena arena = Arena.ofConfined()) {
            BasicFileAttributes attrs = Files.readAttributes(path, BasicFileAttributes.class);
            long size = attrs.size();
            if (size <= 0 || size > MAX_PROGRAM_BYTES) {
                return;
            }
            long mtime = attrs.lastModifiedTime().toMillis();
            MemorySegment mapped = channel.map(FileChannel.MapMode.READ_ONLY, 0, size, arena);
            ByteBuffer b = mapped.asByteBuffer();
            if (b.getShort(0) == (short) 0x8001 || b.get(0) == '%') {
                byte[] head = new byte[Math.min(b.capacity(), 8192)];
                b.get(0, head);
                Matcher m = TYPE1_NAME.matcher(new String(head, StandardCharsets.ISO_8859_1));
                if (m.find()) index.putIfAbsent(key(m.group(1)), new Face(path, -1, size, mtime));
                return;
            }
            boolean collection = b.getInt(0) == TTCF;
            int faceCount = collection
                    ? Math.max(0, Math.min(b.getInt(8), (b.capacity() - 12) / 4))
                    : 1;
            for (int f = 0; f < faceCount; f++) {
                int offset = collection ? b.getInt(12 + 4 * f) : 0;
                if (offset < 0 || offset > b.capacity() - 12) continue;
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
        }
    }

    private static int fsType(ByteBuffer b, int face) {
        int n = b.getShort(face + 4) & 0xFFFF;
        for (int i = 0; i < n; i++) {
            int record = face + 12 + 16 * i;
            if (b.getInt(record) == 0x4F532F32) {
                int tableOffset = b.getInt(record + 8);
                if (tableOffset < 0 || tableOffset > b.capacity() - 10) return 0;
                return b.getShort(tableOffset + 8) & 0xFFFF;
            }
        }
        return 0;
    }

    private static List<String> names(ByteBuffer b, int face) {
        List<String> names = new ArrayList<>();
        int n = b.getShort(face + 4) & 0xFFFF;
        for (int i = 0; i < n; i++) {
            int record = face + 12 + 16 * i;
            if (b.getInt(record) != 0x6E616D65) continue;
            int table = b.getInt(record + 8);
            int strings = table + (b.getShort(table + 4) & 0xFFFF);
            int count = b.getShort(table + 2) & 0xFFFF;
            for (int j = 0; j < count; j++) {
                int q = table + 6 + 12 * j;
                int platform = b.getShort(q) & 0xFFFF;
                int id = b.getShort(q + 6);
                int language = b.getShort(q + 4) & 0xFFFF;
                boolean english = platform == 3 ? language == 0x409 : platform == 1 && language == 0;
                if (id != 6 && !(id == 4 && english)) continue;
                byte[] raw = new byte[b.getShort(q + 8) & 0xFFFF];
                b.get(strings + (b.getShort(q + 10) & 0xFFFF), raw);
                names.add(
                        new String(
                                raw,
                                platform == 1
                                        ? Charset.forName("x-MacRoman")
                                        : StandardCharsets.UTF_16BE));
            }
        }
        return names;
    }

    /** XZ dictionary cap in KiB: NotoSansSC uses 16 MiB, every other bundled face 1 MiB. */
    private static final int XZ_DICT_LIMIT_KIB = 17 * 1024;

    /** fsType of the bytes actually selected for embedding, not the cached index entry. */
    private static int programFsType(Face face, byte[] data) {
        if (face.resource() != null) return face.fsType();
        if (isType1Program(data)) {
            // Type 1 containers have no OS/2 table and therefore no fsType.
            // Treat them as embeddable; the native writer validates the program
            // before installing it.
            return 0;
        }
        try {
            return data.length < 12 ? -1 : fsType(ByteBuffer.wrap(data), 0);
        } catch (RuntimeException malformed) {
            return -1;
        }
    }

    private static boolean isType1Program(byte[] data) {
        if (data.length >= 2 && (data[0] & 0xFF) == 0x80 && (data[1] & 0xFF) == 0x01) {
            return true;  // PFB segment header (little-endian 0x8001).
        }
        int probe = Math.min(data.length, 8192);
        String header = new String(data, 0, probe, StandardCharsets.ISO_8859_1);
        return header.startsWith("%!PS-AdobeFont")
                || header.startsWith("%!FontType1")
                || (header.startsWith("%!PS-Adobe-")
                        && (header.contains("/FontType 1") || header.contains("eexec")));
    }

    private static boolean embeddableProgram(int fsType) {
        return fsType >= 0 && (fsType & 0xF) != 2 && (fsType & 0x0200) == 0;
    }

    private static byte[] program(Face face, Map<Face, byte[]> operationPrograms)
            throws IOException {
        // A replaced font file invalidates the cached face even when the path and
        // TTC offset are unchanged; resolve the current key before looking up.
        Face key = face;
        if (face.resource() == null) {
            long size = Files.size(face.path());
            if (size > MAX_PROGRAM_BYTES) {
                throw new IOException(
                        "font file exceeds " + MAX_PROGRAM_BYTES + " bytes: " + face.path());
            }
            long mtime = Files.getLastModifiedTime(face.path()).toMillis();
            if (size != face.size() || mtime != face.mtime()) {
                key = new Face(
                        face.path(),
                        face.resource(),
                        face.offset(),
                        size,
                        mtime,
                        face.embeddable(),
                        face.fsType());
            }
        }
        if (operationPrograms != null) {
            byte[] cached = operationPrograms.get(key);
            if (cached != null) return cached;
        }
        synchronized (PROGRAMS) {
            byte[] cached = PROGRAMS.get(key);
            if (cached != null) return cached;
        }
        if (face.resource() != null) {
            byte[] data;
            try (InputStream raw = PdfFontEmbedder.class.getResourceAsStream(face.resource())) {
                if (raw == null) {
                    throw new IOException("bundled font resource is missing: " + face.resource());
                }
                // The limit is the dictionary size in KiB: each bundled file is
                // compressed with a 64 MiB LZMA2 dictionary, so decompression
                // transiently needs that much regardless of this cap.
                try (XZInputStream xz = new XZInputStream(raw, XZ_DICT_LIMIT_KIB)) {
                    data = xz.readNBytes(32 * 1024 * 1024 + 1);
                    if (data.length > 32 * 1024 * 1024) {
                        throw new IOException("bundled font exceeds 32 MiB: " + face.resource());
                    }
                }
            }
            if (operationPrograms != null) operationPrograms.put(key, data);
            synchronized (PROGRAMS) {
                byte[] raced = PROGRAMS.get(key);
                if (raced != null) return raced;
                cacheProgram(face, data);
            }
            return data;
        }
        byte[] all = Files.readAllBytes(face.path());
        byte[] data = face.offset() < 0 ? all : extractFace(all, face.offset());
        if (operationPrograms != null) operationPrograms.put(key, data);
        if (data.length > MAX_PROGRAM_BYTES) {
            return data;
        }
        synchronized (PROGRAMS) {
            byte[] raced = PROGRAMS.get(key);
            if (raced != null) return raced;
            cacheProgram(key, data);
        }
        return data;
    }

    private static void cacheProgram(Face key, byte[] data) {
        if (data.length > MAX_PROGRAM_BYTES) {
            // A single oversized program stays out of the cache; returning it
            // directly must not push programBytes past the byte bound.
            return;
        }
        programBytes += data.length;
        PROGRAMS.put(key, data);
        Iterator<Map.Entry<Face, byte[]>> eldest = PROGRAMS.entrySet().iterator();
        while ((PROGRAMS.size() > MAX_PROGRAMS || programBytes > MAX_PROGRAM_BYTES)
                && eldest.hasNext()) {
            Map.Entry<Face, byte[]> entry = eldest.next();
            if (entry.getKey().equals(key)) continue;
            programBytes -= entry.getValue().length;
            eldest.remove();
        }
    }

    private static byte[] singleFace(byte[] data, String name) {
        ByteBuffer b = ByteBuffer.wrap(data);
        byte[] face = data;
        if (data.length >= 16 && b.getInt(0) == TTCF) {
            String wanted = key(name);
            int foundFace = -1;
            int count = Math.max(0, Math.min(b.getInt(8), (data.length - 12) / 4));
            for (int f = 0; f < count; f++) {
                int faceOffset = b.getInt(12 + 4 * f);
                requireRange(b, faceOffset, 12);
                if (names(b, faceOffset).stream().map(PdfFontEmbedder::key).anyMatch(wanted::equals)) {
                    foundFace = faceOffset;
                    break;
                }
            }
            face = extractFace(data, foundFace >= 0 ? foundFace : b.getInt(12));
        }
        if (isSymbolicName(name)) {
            face = sanitizeSymbolicTrueType(face);
        }
        return face;
    }

    private static boolean isSymbolicName(String name) {
        String n = name.toLowerCase(Locale.ROOT).replaceFirst("^[a-z]{6}\\+", "");
        return "symbol".equals(n) || "zapfdingbats".equals(n) || n.startsWith("symbol,")
                || n.startsWith("zapfdingbats,") || "dingbats".equals(n) || n.startsWith("dingbats,");
    }

    private static byte[] sanitizeSymbolicTrueType(byte[] fontData) {
        if (fontData.length < 12) return fontData;
        ByteBuffer buf = ByteBuffer.wrap(fontData);
        int tag = buf.getInt(0);
        if (tag != 0x00010000 && tag != 0x74727565) return fontData;
        int numTables = buf.getShort(4) & 0xFFFF;
        if (numTables < 1 || 12 + numTables * 16 > fontData.length) return fontData;
        int cmapRecordOffset = -1;
        int headOffset = -1;
        for (int i = 0; i < numTables; i++) {
            int rec = 12 + i * 16;
            int tableTag = buf.getInt(rec);
            if (tableTag == 0x636D6170) {
                cmapRecordOffset = rec;
            } else if (tableTag == 0x68656164) {
                headOffset = buf.getInt(rec + 8);
            }
        }
        if (cmapRecordOffset < 0) return fontData;
        int cmapOffset = buf.getInt(cmapRecordOffset + 8);
        int cmapLength = buf.getInt(cmapRecordOffset + 12);
        if (cmapOffset < 0 || cmapLength < 12 || (long) cmapOffset + cmapLength > fontData.length) {
            return fontData;
        }

        int numSubtables = buf.getShort(cmapOffset + 2) & 0xFFFF;
        if (numSubtables <= 1) return fontData;

        int selectedSubtableOffset = -1;
        for (int j = 0; j < numSubtables; j++) {
            int subRec = cmapOffset + 4 + j * 8;
            if (subRec + 8 > cmapOffset + cmapLength) break;
            int platformId = buf.getShort(subRec) & 0xFFFF;
            int encodingId = buf.getShort(subRec + 2) & 0xFFFF;
            int subtableOffset = buf.getInt(subRec + 4);
            if (subtableOffset < 0 || subtableOffset > cmapLength - 4) continue;
            if (platformId == 3 && encodingId == 0) {
                return fontData;
            }
            if (platformId == 1 && encodingId == 0) {
                selectedSubtableOffset = subRec;
            } else if (selectedSubtableOffset < 0 && platformId == 0) {
                selectedSubtableOffset = subRec;
            }
        }
        if (selectedSubtableOffset < 0) {
            selectedSubtableOffset = cmapOffset + 4;
        }
        if (selectedSubtableOffset + 8 > fontData.length) return fontData;
        int selectedOffset = buf.getInt(selectedSubtableOffset + 4);
        if (selectedOffset < 0 || selectedOffset > cmapLength - 4) return fontData;

        byte[] modified = fontData.clone();
        ByteBuffer out = ByteBuffer.wrap(modified);
        out.putShort(cmapOffset + 2, (short) 1);
        for (int b = 0; b < 8; b++) {
            modified[cmapOffset + 4 + b] = fontData[selectedSubtableOffset + b];
        }

        int checksum = 0;
        int nWords = (cmapLength + 3) / 4;
        for (int w = 0; w < nWords; w++) {
            int off = cmapOffset + w * 4;
            if (off + 4 <= modified.length) {
                checksum += out.getInt(off);
            } else {
                int last = 0;
                for (int b = 0; b < modified.length - off; b++) {
                    last |= (modified[off + b] & 0xFF) << (24 - 8 * b);
                }
                checksum += last;
            }
        }
        out.putInt(cmapRecordOffset + 4, checksum);
        if (headOffset >= 12 && headOffset <= modified.length - 54) {
            updateChecksumAdjustment(modified, headOffset + 8);
        }
        return modified;
    }

    private static void updateChecksumAdjustment(byte[] font, int adjustmentOffset) {
        ByteBuffer view = ByteBuffer.wrap(font);
        view.putInt(adjustmentOffset, 0);
        int sum = 0;
        int full = font.length & ~3;
        for (int off = 0; off < full; off += 4) {
            sum += view.getInt(off);
        }
        if (full < font.length) {
            int word = 0;
            for (int i = full; i < font.length; i++) {
                word = (word << 8) | (font[i] & 0xFF);
            }
            word <<= (4 - (font.length - full)) * 8;
            sum += word;
        }
        view.putInt(adjustmentOffset, 0xB1B0AFBA - sum);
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
        int pos = header;
        for (int i = 0; i < tables; i++) {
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
