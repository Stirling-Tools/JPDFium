import jpdfium.HostPlatform

plugins {
    id("jpdfium.library-conventions")
    alias(libs.plugins.graalvm.native)
    alias(libs.plugins.jmh)
    application
}

application {
    mainClass.set("stirling.software.jpdfium.GraalVmSmokeApp")
}

// The GraalVM smoke fixtures stay on the build classpath, because GraalVmSmokeApp
// reads them as classpath resources when the native image runs, but they are about
// 1 MB of test data with nothing to offer a library consumer, so they are left out
// of the published jar. Nothing may read them across a project boundary: the
// jpdfium-vips tests keep their own copy of the one fixture they need.
tasks.named<Jar>("jar") {
    exclude("pdfs/**")
}

tasks.named<Jar>("sourcesJar") {
    // Fixtures and the binary ICC profile are not source code; the main jar
    // already excludes pdfs, so keep the published sources artifact lean too.
    exclude("pdfs/**")
    exclude("icc/**")
}

val cliFeature = sourceSets.create("cliFeature")

val graalVmBuilderJars = run {
    val home = listOfNotNull(
        System.getenv("GRAALVM_HOME"),
        System.getenv("JAVA_HOME"),
        System.getProperty("java.home")
    )
        .filter { it.isNotBlank() }
        .firstOrNull { file("$it/lib/svm/builder").isDirectory }
    if (home != null) {
        files(
            fileTree(file("$home/lib/svm/builder")) { include("*.jar") },
            fileTree(file("$home/lib/svm")) { include("*.jar") }
        )
    } else {
        files()
    }
}

val compileCliFeatureJava = tasks.named<JavaCompile>("compileCliFeatureJava") {
    options.compilerArgs.remove("-Werror")
    onlyIf { !graalVmBuilderJars.isEmpty }
}

dependencies {
    "cliFeatureCompileOnly"(graalVmBuilderJars)
}

graalvmNative {
    metadataRepository {
        enabled.set(false)
    }
    binaries {
        val nativeGc = project.findProperty("jpdfium.native.gc")?.toString()
        val nativePgo = project.findProperty("jpdfium.native.pgo")?.toString()
        val maxHeap = project.findProperty("jpdfium.native.maxHeap")?.toString() ?: "2g"

        named("main") {
            imageName.set("jpdfium-native-smoke")
            mainClass.set("stirling.software.jpdfium.GraalVmSmokeApp")
            sharedLibrary.set(false)
            buildArgs.add("--enable-native-access=ALL-UNNAMED")
            buildArgs.add("--initialize-at-run-time=stirling.software.jpdfium.panama")
            buildArgs.add("-H:IncludeLocales=en")
            buildArgs.add("--no-fallback")
            buildArgs.add("-H:+ReportExceptionStackTraces")
            buildArgs.add("--future-defaults=all")
            buildArgs.add("-R:MaxHeapSize=$maxHeap")
            val march = project.findProperty("jpdfium.native.march")?.toString() ?: "native"
            buildArgs.add("-march=$march")
            if (!nativeGc.isNullOrBlank()) buildArgs.add("--gc=$nativeGc")
            if (!nativePgo.isNullOrBlank()) buildArgs.add("--pgo=$nativePgo")
        }
        create("cli") {
            imageName.set("jpdfium")
            mainClass.set("stirling.software.jpdfium.JpdfiumCli")
            sharedLibrary.set(false)
            buildArgs.add("--enable-native-access=ALL-UNNAMED")
            // Native library loading and FFM symbol lookup must happen at runtime
            // on the target host, never during image build.
            buildArgs.add("--initialize-at-run-time=stirling.software.jpdfium.panama")
            // Only the C locale is needed; trims ~10 MB of locale data.
            buildArgs.add("-H:IncludeLocales=en")
            buildArgs.add("--no-fallback")
            buildArgs.add("-H:+ReportExceptionStackTraces")
            buildArgs.add("--future-defaults=all")
            // Optimize generated code for size for distributable CLI binaries;
            // older GraalVM toolchains without -O can pass sizeOpt=false.
            val cliSizeOpt = (findProperty("jpdfium.native.cli.sizeOpt")?.toString() ?: "true")
                .toBoolean()
            if (cliSizeOpt) {
                buildArgs.add("-Os")
                // Coarser code-info index granularity (4096) trims ~528 KB on
                // darwin-arm64 with no functional change (IP->metadata stride).
                buildArgs.add("-H:+UnlockExperimentalVMOptions")
                buildArgs.add("-H:CodeInfoIndexGranularity=4096")
                // Disabling trivial method inlining cuts ~1.72 MB on darwin-arm64
                // with no impact on native PDFium throughput.
                buildArgs.add("-H:-AOTTrivialInline")
                // Standalone CLI embeds its own platform native library, so
                // fold out NativeDownloader and its HTTP/TLS/CA-cert closure.
                buildArgs.add("--initialize-at-build-time=stirling.software.jpdfium.panama.NativeDownloadPolicy")
                buildArgs.add("-Djpdfium.native.download.disabled=true")
                // Windows NIO loads Cp1252 while initializing sun.nio.fs.Util.
                // Register only Cp1252 via a build-time Feature so all CLI
                // platforms (including Windows) drop -H:+AddAllCharsets.
                val cliTarget = (findProperty("jpdfium.testNatives") ?: HostPlatform.detect()).toString()
                buildArgs.add("-H:-AddAllCharsets")
                if (cliTarget.startsWith("windows-")) {
                    buildArgs.add("-J--add-exports=org.graalvm.nativeimage.builder/com.oracle.svm.hosted.jdk.localization=ALL-UNNAMED")
                    buildArgs.add("--features=stirling.software.jpdfium.cli.Cp1252OnlyFeature")
                    classpath.from(cliFeature.output)
                }
            }
            // The CLI embeds the native payload, not the test PDF fixtures.
            resources {
                excludedPatterns.add(".*pdfs/.*")
            }
            buildArgs.add("-R:MaxHeapSize=$maxHeap")
            // Default to compatibility for distributed CLI binaries to ensure portability
            val march = project.findProperty("jpdfium.native.march")?.toString() ?: "compatibility"
            if (march.isNotBlank()) buildArgs.add("-march=$march")
            if (!nativeGc.isNullOrBlank()) buildArgs.add("--gc=$nativeGc")
            if (!nativePgo.isNullOrBlank()) buildArgs.add("--pgo=$nativePgo")
        }
    }
}

val localNatives = configurations.create("localNatives") {
    isCanBeConsumed = false
    isCanBeResolved = false
}
configurations.named("runtimeClasspath") { extendsFrom(localNatives) }
configurations.named("testRuntimeClasspath") { extendsFrom(localNatives) }
// GraalVM's native-image classpath is created from a snapshot of the runtime
// dependencies, so extending runtimeClasspath is not enough for nativeCompile.
configurations.named("nativeImageClasspath") { extendsFrom(localNatives) }
configurations.findByName("nativeImageCliClasspath")?.extendsFrom(localNatives)
configurations.findByName("nativeImageTestClasspath")?.extendsFrom(localNatives)

tasks.matching { it.name == "nativeCliCompile" }.configureEach {
    val target = (findProperty("jpdfium.testNatives") ?: HostPlatform.detect()).toString()
    if (target.startsWith("windows-")) {
        dependsOn(compileCliFeatureJava)
    }
}

// CI helper: materialize the exact xz runtime jar so compatibility checks can
// put it on the module path without a vendored copy in the repository.
tasks.register<Copy>("copyXzRuntimeJar") {
    group = "build"
    description = "Copies the resolved xz runtime jar to build/ci/xz.jar"
    from(configurations.runtimeClasspath) {
        include("xz-*.jar")
    }
    into(layout.buildDirectory.dir("ci"))
    rename { "xz.jar" }
}

dependencies {
    // No imageio-webp or imageio-tiff runtime dependency: jpdfium-vips
    // registers a libvips-backed ImageCodec and handles TIFF, including
    // multi-page output. Core-only users can add a TIFF ImageIO plugin; the
    // core test path deliberately uses only the stock JDK TIFF writer.
    compileOnly(libs.imageio.tiff)
    // Decompresses the xz-compressed native payload in the per-platform
    // native jars. Kept tiny (~120 KiB) and pure Java so the runtime has no
    // additional native dependency.
    implementation(libs.xz)
    // Which platform's native jar lands on the classpath. Auto-detects host OS
    // and arch by default; CI overrides per matrix job with
    // -Pjpdfium.testNatives=<platform> so the smoke loads the native it built.
    val defaultPlatform = HostPlatform.detect()
    val testNatives = (findProperty("jpdfium.testNatives") ?: defaultPlatform).toString()
    // Local run/native-image/test classpaths only. This must NOT be a
    // runtimeOnly dependency: that is published in the POM and Gradle module
    // metadata, which forced every consumer to download the Linux x64 natives
    // even on macOS/Windows/ARM. Consumers pick their platform artifact.
    localNatives(project(":jpdfium-natives:jpdfium-natives-$testNatives"))
    // The fallback font pack is an optional published artifact; tests exercise
    // the bundled-pack path, so keep it on the test runtime only.
    testRuntimeOnly(project(":jpdfium-fonts"))
    testImplementation(libs.pdfbox)
    jmhImplementation(libs.jmh.core)
    jmhAnnotationProcessor(libs.jmh.annproc)
    jmhRuntimeOnly(project(":jpdfium-vips"))
    // The jmh source set needs the same platform natives as testRuntimeOnly.
    // Without it every benchmark dies in JpdfiumLib's static initializer with
    // "Symbol not found", so JMH silently measures nothing.
    jmhRuntimeOnly(project(":jpdfium-natives:jpdfium-natives-$testNatives"))
}

jmh {
    // CI defaults stay fast (1 fork, 2+3 x 1s). Annotations in bench sources
    // request the trustworthy shape (Fork 3, 5 warmup + 10 measurement) but the
    // plugin overrides them, so pass explicit properties for a ranking you can
    // actually compare:
    //   ./gradlew :jpdfium:jmh -Pjmh.include=PdfOperationBenchmark \
    //     -Pjmh.forks=3 -Pjmh.warmupIterations=5 -Pjmh.iterations=10
    //   ./gradlew :jpdfium:jmh -Pjmh.include=PdfOperationBenchmark -Pjmh.profilers=gc
    // Ranking rule: do not claim X faster than Y when 99.9% CIs overlap. With
    // Cnt=3 the CI is mostly noise (t-distribution); Cnt>=15 is the minimum
    // for a comparison, Cnt=30 (3x10) is the trustworthy default.
    warmupIterations.set((findProperty("jmh.warmupIterations") as String? ?: "2").toInt())
    iterations.set((findProperty("jmh.iterations") as String? ?: "3").toInt())
    fork.set((findProperty("jmh.forks") as String? ?: findProperty("jmh.fork") as String? ?: "1").toInt())
    timeUnit.set("ms")
    resultFormat.set("JSON")
    resultsFile.set(layout.buildDirectory.file("results/jmh/results.json"))
    jvmArgsAppend.add("--enable-native-access=ALL-UNNAMED")
    findProperty("jmh.profilers")?.let { prof ->
        profilers.addAll((prof as String).split(",").map { it.trim() })
    }
    // Include only benchmarks in the jpdfium bench package.
    val includePattern = findProperty("jmh.include") as String? ?: "stirling.software.jpdfium.bench.*"
    includes.add(includePattern)
}

// Version stamp for the runtime natives downloader: lets a JVM that has the
// pure-Java jar but no natives jar resolve the matching
// com.stirling:jpdfium-natives-<platform>:<version> from Maven Central when
// -Djpdfium.native.download=true is set. Written to the build dir (never the
// source tree) and added to processResources below.
val writeVersionProperties = tasks.register("writeVersionProperties") {
    description = "Write the library version for runtime natives resolution"
    val outDir = layout.buildDirectory.dir("generated/version")
    // The file embeds project.version: without this input a version bump can
    // leave the task up-to-date and package the previous version, making the
    // runtime downloader request the wrong natives artifact.
    inputs.property("projectVersion", project.version.toString())
    outputs.dir(outDir)
    doLast {
        val pkg = outDir.get().asFile.resolve("stirling/software/jpdfium/panama")
        pkg.mkdirs()
        pkg.resolve("jpdfium-version.properties").writeText("version=${project.version}\n")
    }
}

tasks.named<Copy>("processResources") {
    dependsOn(writeVersionProperties)
    from(writeVersionProperties)
}

// Set jpdfium.jextractHome in ~/.gradle/gradle.properties or JEXTRACT_HOME env var.
val jextractBin: String = run {
    val home = findProperty("jpdfium.jextractHome")?.toString()
        ?: System.getenv("JEXTRACT_HOME")
        ?: "${System.getProperty("user.home")}/Downloads/jextract-25"
    val isWindows = System.getProperty("os.name").lowercase().contains("win")
    val ext = if (isWindows) ".bat" else ""
    "$home/bin/jextract$ext"
}

val jpdfiumFunctions = listOf(
    "jpdfium_abi_version", "jpdfium_abi_query",
    "jpdfium_init",
    "jpdfium_init_ex", "jpdfium_active_renderer", "jpdfium_destroy",
    "jpdfium_doc_open", "jpdfium_doc_open_bytes", "jpdfium_doc_open_bytes_protected", "jpdfium_doc_open_protected",
    "jpdfium_doc_create",
    "jpdfium_doc_page_count", "jpdfium_doc_save", "jpdfium_doc_save_bytes", "jpdfium_doc_save_to_file", "jpdfium_doc_set_sanitize_on_save", "jpdfium_doc_close",
    "jpdfium_page_open", "jpdfium_page_width", "jpdfium_page_height", "jpdfium_page_info",
    "jpdfium_doc_rotate_pages",
    "jpdfium_page_close",
    "jpdfium_render_page", "jpdfium_render_page_flags", "jpdfium_render_page_into", "jpdfium_render_page_form_into",
    "jpdfium_render_page_progressive_start", "jpdfium_render_page_progressive_continue", "jpdfium_render_page_progressive_close",
    "jpdfium_free_buffer",
    "jpdfium_text_get_chars", "jpdfium_text_find", "jpdfium_free_string",
    "jpdfium_text_get_char_positions",
    "jpdfium_redact_region", "jpdfium_redact_pattern", "jpdfium_redact_words",
    "jpdfium_redact_words_ex", "jpdfium_crop_remove_content",
    "jpdfium_crop_remove_content_ex",
    "jpdfium_page_flatten", "jpdfium_page_to_image", "jpdfium_page_to_image_nv",
    "jpdfium_doc_rebuild_clean", "jpdfium_page_replace_with_jpeg", "jpdfium_page_replace_with_jpeg_nv",
    "jpdfium_doc_verify_roundtrip",
    "jpdfium_doc_flatten_annotations", "jpdfium_doc_flatten_to_images",
    "jpdfium_doc_flatten_to_images_ex",
    // Advanced Pattern Engine (PCRE2 JIT)
    "jpdfium_pcre2_compile", "jpdfium_pcre2_match_all", "jpdfium_pcre2_free",
    "jpdfium_luhn_validate",
    // FlashText Dictionary NER
    "jpdfium_flashtext_create", "jpdfium_flashtext_add_keyword",
    "jpdfium_flashtext_add_keywords_json", "jpdfium_flashtext_find", "jpdfium_flashtext_free",
    // Font Normalization Pipeline
    "jpdfium_font_get_data", "jpdfium_font_classify",
    "jpdfium_font_fix_tounicode", "jpdfium_font_repair_widths",
    "jpdfium_font_normalize_page", "jpdfium_font_subset", "jpdfium_font_covers_text",
    "jpdfium_text_shape",
    // Glyph-Level Redaction
    "jpdfium_redact_glyph_aware",
    // XMP Metadata Redaction
    "jpdfium_xmp_redact_patterns", "jpdfium_xmp_redact_snapshot", "jpdfium_xmp_redact_file",
    "jpdfium_xmp_redact_commit", "jpdfium_metadata_strip", "jpdfium_metadata_strip_all",
    // ICU4C Text Processing
    "jpdfium_icu_normalize_nfc", "jpdfium_icu_break_sentences", "jpdfium_icu_bidi_reorder",
    // Annotation-Based Redaction (Mark → Commit pattern)
    "jpdfium_annot_create_redact", "jpdfium_redact_mark_words",
    "jpdfium_annot_count_redacts", "jpdfium_annot_get_redacts_json",
    "jpdfium_annot_remove_redact", "jpdfium_annot_clear_redacts",
    "jpdfium_redact_commit", "jpdfium_doc_save_incremental",
    "jpdfium_doc_sanitize_report",
    // Raw handle extraction (for direct PDFium FFM bindings)
    "jpdfium_doc_raw_handle", "jpdfium_page_raw_handle", "jpdfium_page_doc_raw_handle",
    // PDF Repair Pipeline
    "jpdfium_repair_pdf", "jpdfium_repair_inspect",
    // Brotli Codec
    "jpdfium_brotli_decode", "jpdfium_brotli_to_flate",
    // PDFio Structural Repair
    "jpdfium_pdfio_try_repair",
    // lcms2 ICC Profile Validation
    "jpdfium_validate_icc_profile", "jpdfium_generate_replacement_icc",
    // OpenJPEG JPEG2000
    "jpdfium_validate_jpx_stream", "jpdfium_jpx_to_raw",
    // Image to PDF
    "jpdfium_image_to_pdf", "jpdfium_doc_add_image_page",
    // N-Up Layout
    "jpdfium_import_n_pages_to_one",
    // compression, repair, and image resize
    "jpdfium_rust_compress_pdf",
    "jpdfium_rust_repair_lopdf",
    "jpdfium_rust_resize_pixels",
    "jpdfium_rust_unpack_pixels",
    "jpdfium_rust_svg_to_rgba",
    "jpdfium_rust_free",
    // QPDF in-process functions
    "jpdfium_qpdf_optimize",
    "jpdfium_qpdf_optimize_ex",
    "jpdfium_qpdf_optimize_file",
    "jpdfium_qpdf_optimize_ex_file",
    "jpdfium_qpdf_inspect",
    "jpdfium_qpdf_inspect_file",
    "jpdfium_qpdf_set_docinfo",
    "jpdfium_qpdf_set_docinfo_file",
    "jpdfium_qpdf_sanitize",
    "jpdfium_qpdf_sanitize_file",
    "jpdfium_qpdf_merge",
    "jpdfium_qpdf_merge_files",
    "jpdfium_qpdf_extract_pages",
    "jpdfium_qpdf_extract_pages_file",
    "jpdfium_qpdf_encrypt",
    "jpdfium_qpdf_encrypt_file",
    "jpdfium_qpdf_decrypt",
    "jpdfium_qpdf_decrypt_file",
    // Signatures
    "jpdfium_signature_count",
    "jpdfium_signature_revision_count",
    "jpdfium_signature_info",
    "jpdfium_signature_digest"
)

val generateBindings = tasks.register<Exec>("generateBindings") {
    description = "Generate FFM bindings from jpdfium.h using jextract"
    val outputDir = layout.buildDirectory.dir("generated/jextract/java")
    val headerFile = rootProject.file("native/bridge/include/jpdfium.h")

    inputs.file(headerFile)
    outputs.dir(outputDir)

    val args = mutableListOf(
        jextractBin,
        "--output", outputDir.get().asFile.absolutePath,
        "--target-package", "stirling.software.jpdfium.panama",
        "--header-class-name", "JpdfiumH"
    )
    jpdfiumFunctions.forEach { fn -> args += listOf("--include-function", fn) }
    args += headerFile.absolutePath

    commandLine(args)

    val javaHome = System.getenv("JAVA_HOME") ?: System.getProperty("java.home")
    if (!javaHome.isNullOrEmpty()) {
        environment("JAVA_HOME", javaHome)
        val os = System.getProperty("os.name").lowercase()
        if (!os.contains("win") && !os.contains("mac")) {
            val ldPath = System.getenv("LD_LIBRARY_PATH") ?: ""
            environment("LD_LIBRARY_PATH", "$javaHome/lib:$javaHome/lib/server:$ldPath")
        }
    }

    // Skip via onlyIf when jextract is absent; fail loudly when jextract runs and fails.
    onlyIf {
        val jextract = file(jextractBin)
        if (!jextract.exists()) {
            logger.warn("jextract not found at $jextractBin - skipping binding generation. " +
                "Set JEXTRACT_HOME or jpdfium.jextractHome to the jextract installation directory.")
        }
        jextract.exists()
    }
}

// jextract on Linux emits `JpdfiumH$shared` with `C_LONG` typed as
// `ValueLayout.OfLong` and initialized from `Linker.nativeLinker()
// .canonicalLayouts().get("long")`. On Windows that returns `OfInt`
// (LLP64: C long is 4 bytes), so the OfLong cast throws ClassCastException
// during class init the first time anything in the panama/ package is touched.
// C_LONG is not actually referenced by any binding generated for jpdfium.h
// (the C bridge uses fixed-size int/int64_t types throughout), so the safest
// fix is to neutralize the platform-specific init. Patch the generated
// source between jextract and compileJava so the published jar works on
// both LP64 (Linux/macOS) and LLP64 (Windows) hosts.
val patchBindingsForCrossPlatform = tasks.register("patchBindingsForCrossPlatform") {
    description = "Make JpdfiumH\$shared.C_LONG init Windows-safe (OfInt vs OfLong)"
    dependsOn(generateBindings)
    val outputDir = layout.buildDirectory.dir("generated/jextract/java")
    outputs.dir(outputDir)
    doLast {
        val genMain = outputDir.get().asFile.resolve("stirling/software/jpdfium/panama/JpdfiumH.java")
        val genShared = outputDir.get().asFile.resolve("stirling/software/jpdfium/panama/JpdfiumH\$shared.java")
        val committedDir = file("src/main/java/stirling/software/jpdfium/panama")

        if (genMain.exists() && genShared.exists()) {
            genMain.copyTo(committedDir.resolve("JpdfiumH.java"), overwrite = true)
            genShared.copyTo(committedDir.resolve("JpdfiumH\$shared.java"), overwrite = true)
            logger.lifecycle("Updated committed JpdfiumH bindings from jextract generation.")
        }

        val targetShared = committedDir.resolve("JpdfiumH\$shared.java")
        if (targetShared.exists()) {
            val original = targetShared.readText()
            if (original.contains("/* patched: jextract emits a platform-specific cast")) {
                logger.lifecycle("JpdfiumH\$shared.C_LONG already patched - skipping")
            } else {
                val pattern = Regex(
                    """public\s+static\s+final\s+(?:java\.lang\.foreign\.)?ValueLayout\.OfLong\s+C_LONG\s*=\s*[^;]+;""")
                val patched = pattern.replace(original,
                    "public static final ValueLayout.OfLong C_LONG = ValueLayout.JAVA_LONG; " +
                    "/* patched: jextract emits a platform-specific cast that crashes on Windows; " +
                    "this constant is unused by any jpdfium binding so a placeholder is fine */")
                if (patched != original) {
                    targetShared.writeText(patched)
                    logger.lifecycle("Patched JpdfiumH\$shared.C_LONG for cross-platform class init")
                }
            }
        }

        // jextract maps int64_t to C_LONG_LONG on macOS but C_LONG on Linux
        // (both are the same 8-byte layout on LP64). Normalize to C_LONG so the
        // committed bindings are byte-identical no matter which host generated
        // them - the ffm-layout CI check diffs regenerated vs committed output
        // and must not see host-dependent churn.
        val targetMain = committedDir.resolve("JpdfiumH.java")
        if (targetMain.exists()) {
            var text = targetMain.readText()
            text = text.replace("JpdfiumH.C_LONG_LONG", "JpdfiumH.C_LONG")

            // qpdf symbols are optional in stub/non-qpdf builds. Make their lookup graceful.
            val qpdfFuncs = listOf(
                "jpdfium_qpdf_optimize", "jpdfium_qpdf_optimize_ex",
                "jpdfium_qpdf_optimize_file", "jpdfium_qpdf_optimize_ex_file",
                "jpdfium_qpdf_inspect", "jpdfium_qpdf_inspect_file",
                "jpdfium_qpdf_set_docinfo", "jpdfium_qpdf_set_docinfo_file",
                "jpdfium_qpdf_sanitize", "jpdfium_qpdf_merge",
                "jpdfium_qpdf_extract_pages", "jpdfium_qpdf_encrypt", "jpdfium_qpdf_decrypt"
            )
            for (fn in qpdfFuncs) {
                text = text.replace(
                    "public static final MemorySegment ADDR = SYMBOL_LOOKUP.findOrThrow(\"$fn\");\n\n        public static final MethodHandle HANDLE = Linker.nativeLinker().downcallHandle(ADDR, DESC);",
                    "public static final MemorySegment ADDR = SYMBOL_LOOKUP.find(\"$fn\").orElse(null);\n\n        public static final MethodHandle HANDLE = ADDR != null ? Linker.nativeLinker().downcallHandle(ADDR, DESC) : null;"
                )
            }

            // jextract emits a plain downcall, which routes heap pointers through
            // SharedUtils.checkNative and rejects them; only critical(true) allows heap.
            val plainUnpackBinding =
                "public static final MemorySegment ADDR = SYMBOL_LOOKUP.findOrThrow(\"jpdfium_rust_unpack_pixels\");\n\n        public static final MethodHandle HANDLE = Linker.nativeLinker().downcallHandle(ADDR, DESC);"
            val criticalUnpackBinding =
                "public static final MemorySegment ADDR = SYMBOL_LOOKUP.findOrThrow(\"jpdfium_rust_unpack_pixels\");\n\n        public static final MethodHandle HANDLE = Linker.nativeLinker().downcallHandle(ADDR, DESC, Linker.Option.critical(true));"
            // Fail loudly if jextract changes the emitted shape: silently skipping the
            // rewrite would leave the plain (heap-rejecting) binding in place.
            check(text.contains(plainUnpackBinding) || text.contains(criticalUnpackBinding)) {
                "jpdfium_rust_unpack_pixels binding is neither the plain nor the critical form; " +
                    "jextract output changed, update this patch"
            }
            text = text.replace(plainUnpackBinding, criticalUnpackBinding)

            // Ownership-boundary contract for the raw bindings: jextract output
            // carries no hand documentation, so re-apply it here on every
            // regeneration, idempotently like the C_LONG patch above. Without
            // this the committed file drifts from regeneration and the
            // ffm-layout CI check fails.
            if (!text.contains("Ownership boundary: handles created through these raw")) {
                val anchor = "public class JpdfiumH extends JpdfiumH\$shared {"
                val ownershipNote = """
                    /**
                     * Raw jextract bindings to the native bridge: no execution-domain admission,
                     * no lifecycle accounting, no argument validation.
                     *
                     * <p>Ownership boundary: handles created through these raw entry points bypass
                     * {@link PdfiumRuntime} tracking, so they must never be passed to the managed
                     * {@link JpdfiumLib} wrappers (e.g. a raw-created document given to
                     * {@code JpdfiumLib.docClose} would consume another document's live count and
                     * let shutdown destroy PDFium early). Normal callers use
                     * {@code PdfDocument} and friends, which keep both
                     * sides consistent.
                     */
                    """.trimIndent() + "\n"
                if (text.contains(anchor)) {
                    text = text.replace(anchor, ownershipNote + anchor)
                    logger.lifecycle("Re-applied JpdfiumH ownership-boundary contract")
                }
            }

            if (text != targetMain.readText()) {
                targetMain.writeText(text)
                logger.lifecycle("Normalized JpdfiumH descriptors and patched optional qpdf bindings for stability")
            }
        }
    }
}

tasks.named<JavaExec>("run") {
    group       = "application"
    description = "Run a main class from the test classpath"
    if (project.hasProperty("mainClass")) mainClass.set(project.property("mainClass").toString())
    classpath = sourceSets.test.get().runtimeClasspath
    jvmArgs("--enable-native-access=ALL-UNNAMED")
}

// Run: ./gradlew :jpdfium:generateTestPdfs
tasks.register<JavaExec>("generateTestPdfs") {
    group       = "verification"
    description = "Generate test PDFs for redaction and coordinate tests"
    dependsOn(":jpdfium:compileTestJava")
    mainClass.set("stirling.software.jpdfium.redact.RedactTestPdfGenerator")
    classpath = sourceSets.test.get().runtimeClasspath
    jvmArgs("--enable-native-access=ALL-UNNAMED")
    systemProperty("pdfgen.outdir", file("src/test/resources/pdfs/redact").absolutePath)
}

// Run: ./gradlew :jpdfium:integrationTest
tasks.register<Test>("integrationTest") {
    group       = "verification"
    description = "Run integration tests against real PDFium"
    useJUnitPlatform()
    testClassesDirs = sourceSets.test.get().output.classesDirs
    classpath       = sourceSets.test.get().runtimeClasspath
    systemProperty("jpdfium.integration", "true")
    // Forward bench/compress/PDF-X test knobs from the invocation.
    System.getProperties().forEach { k, v ->
        val key = k.toString()
        if (key.startsWith("jpdfium.bench") || key.startsWith("jpdfium.compress")
            || key.startsWith("jpdfium.pdfx") || key.startsWith("jpdfium.test.")) {
            systemProperty(key, v.toString())
        }
    }
    jvmArgs("--enable-native-access=ALL-UNNAMED", "-Xmx4g")
    maxHeapSize = "4g"
    forkEvery = 20
}

// Run: ./gradlew :jpdfium:corpusTest -Pjpdfium.testNatives=<platform>
// Corpus suite (downloaded + local + synthetic PDFs) against real PDFium.
// Correctness assertions are hard; perf/alloc metrics are reported only, so
// environment-sensitive timing can never fail the build.
tasks.register<Test>("corpusTest") {
    group       = "verification"
    description = "Run the corpus test suite against real PDFium (downloads test PDFs)"
    useJUnitPlatform {
        includeTags("corpus")
    }
    testClassesDirs = sourceSets.test.get().output.classesDirs
    classpath       = sourceSets.test.get().runtimeClasspath
    systemProperty("jpdfium.integration", "true")
    systemProperty("jpdfium.corpus", "true")
    // Forward corpus shard selection (used by the sharded CI job).
    System.getProperties().forEach { k, v ->
        val key = k.toString()
        if (key.startsWith("jpdfium.corpus.") || key.startsWith("jpdfium.pdfx")) {
            systemProperty(key, v.toString())
        }
    }
    jvmArgs("--enable-native-access=ALL-UNNAMED")
    maxHeapSize = System.getProperty("jpdfium.bench.xmx", "4g")
}

// Run: ./gradlew :jpdfium:generateCorpus -Pcorpus.count=3000 -Pcorpus.seed=42
// Generates the synthetic PDF corpus with PDFBox (DiversePdfGenerator).
tasks.register<JavaExec>("generateCorpus") {
    group       = "verification"
    description = "Generate the synthetic PDFBox corpus (count/seed via -Pcorpus.count/-Pcorpus.seed)"
    dependsOn("compileTestJava")
    mainClass.set("stirling.software.jpdfium.corpus.DiversePdfGenerator")
    classpath = sourceSets.test.get().runtimeClasspath
    args(
        project.findProperty("corpus.outDir")?.toString()
            ?: layout.buildDirectory.dir("test-corpus/generated").get().asFile.absolutePath,
        project.findProperty("corpus.count")?.toString() ?: "300",
        project.findProperty("corpus.seed")?.toString() ?: "42"
    )
    jvmArgs("--enable-native-access=ALL-UNNAMED")
    maxHeapSize = "2g"
}

// Run: ./gradlew :jpdfium:nativeSmokeTest -Pjpdfium.testNatives=<platform>
// Fast per-platform functional check: load the bundled native via the
// production NativeLoader path and open a PDF. Used by CI to verify each
// freshly-built native actually runs (not just that a file was produced).
tasks.register<Test>("nativeSmokeTest") {
    group       = "verification"
    description = "Load the bundled native and open a PDF (per-platform CI smoke)"
    useJUnitPlatform()
    testClassesDirs = sourceSets.test.get().output.classesDirs
    classpath       = sourceSets.test.get().runtimeClasspath
    systemProperty("jpdfium.smoke", "true")
    filter {
        includeTestsMatching("*NativeSmokeTest")
        // Flatten assertions need real PDFium: the stub-based :test task skips them.
        includeTestsMatching("*FlattenApiTest")
        includeTestsMatching("*PdfEncryptionCopyTest")
    }
    jvmArgs("--enable-native-access=ALL-UNNAMED")
    // CI has no access to the HTML report; a load failure must name the
    // missing library in the console.
    testLogging {
        exceptionFormat = org.gradle.api.tasks.testing.logging.TestExceptionFormat.FULL
        showStackTraces = true
        showCauses = true
    }
}

// The compatibility gate must exercise the real qpdf paths on each Ubuntu runtime.
tasks.register<Test>("nativeCompatibilityTest") {
    group = "verification"
    description = "Verify native loading, pattern matching and merge/extract preservation"
    useJUnitPlatform()
    testClassesDirs = sourceSets.test.get().output.classesDirs
    classpath = sourceSets.test.get().runtimeClasspath
    systemProperty("jpdfium.smoke", "true")
    filter {
        includeTestsMatching("*NativeSmokeTest")
        includeTestsMatching("*PdfMergeSplitPreservationTest")
        includeTestsMatching("*PatternEngineTest")
    }
    jvmArgs("--enable-native-access=ALL-UNNAMED")
    testLogging {
        exceptionFormat = org.gradle.api.tasks.testing.logging.TestExceptionFormat.FULL
        showCauses = true
    }
}

// Run: ./gradlew :jpdfium:graalvmNativeSmokeTest -Pjpdfium.testNatives=<platform>
tasks.register<Exec>("graalvmNativeSmokeTest") {
    group       = "verification"
    description = "Compile and execute GraalVM Native Image smoke test binary"
    dependsOn("nativeCompile")
    val binaryFile = layout.buildDirectory.file("native/nativeCompile/jpdfium-native-smoke")
    executable(binaryFile.get().asFile.absolutePath)
}

// Run: ./gradlew :jpdfium:cliTest -Pjpdfium.testNatives=<platform>
// End-to-end CLI regression + correctness gate: runs every operation through the
// JVM-testable JpdfiumCli.run() seam against real PDFs and verifies each output
// opens, keeps the expected page count, and reflects the mutation (removed text
// stays removed, rotation swaps dimensions, merges sum, splits divide, renders
// decode). Requires the real native on the classpath (-Djpdfium.smoke).
tasks.register<Test>("cliTest") {
    group       = "verification"
    description = "Run JpdfiumCli end-to-end correctness tests against the real native"
    useJUnitPlatform()
    testClassesDirs = sourceSets.test.get().output.classesDirs
    classpath       = sourceSets.test.get().runtimeClasspath
    jvmArgs("--enable-native-access=ALL-UNNAMED", "-XX:+UnlockExperimentalVMOptions", "-XX:-UseJVMCICompiler", "-Xmx2g")
    maxHeapSize     = "2g"
    systemProperty("jpdfium.smoke", "true")
    filter { includeTestsMatching("*JpdfiumCliTest") }
    testLogging {
        exceptionFormat = org.gradle.api.tasks.testing.logging.TestExceptionFormat.FULL
        showStackTraces = true
        showCauses = true
    }
}
