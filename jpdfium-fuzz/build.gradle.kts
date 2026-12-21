import jpdfium.HostPlatform
import org.gradle.api.file.RelativePath

plugins {
    java
}

java {
    toolchain {
        languageVersion = JavaLanguageVersion.of(25)
    }
}

repositories {
    mavenCentral()
}

val nativePlatform = (findProperty("jpdfium.testNatives") ?: HostPlatform.detect()).toString()

dependencies {
    implementation(project(":jpdfium"))
    runtimeOnly("com.code-intelligence:jazzer:0.30.0")
    // The stub bridge is staged into native/dist by native/build-stub.sh; the
    // native project packages it so the fuzz targets exercise the same Java
    // loading path as the test suite.
    runtimeOnly(project(":jpdfium-natives:jpdfium-natives-$nativePlatform"))
}

tasks.withType<JavaCompile>().configureEach {
    options.encoding = "UTF-8"
    options.compilerArgs.addAll(listOf("-Xlint:all", "-Xlint:-restricted", "-Werror"))
}

// Keep fuzz seeds outside src/test so the fuzz targets and their corpus are
// visible to Scorecard and to anyone running the fuzz tasks directly. The
// JSON configuration has no test source set dependency.
val maxSeedBytes = 4L * 1024 * 1024

// Jazzer treats the first corpus argument as writable and additional
// directories as read-only seeds. Keeping them separate lets a Sync refresh
// the committed seeds without deleting inputs discovered by earlier runs.
val pdfSeedDir = layout.buildDirectory.dir("fuzz/seeds/pdfs")
val imageSeedDir = layout.buildDirectory.dir("fuzz/seeds/images")
val pdfCorpusDir = layout.buildDirectory.dir("fuzz/corpus/pdfs")
val imageCorpusDir = layout.buildDirectory.dir("fuzz/corpus/images")

val imageExtensions = listOf(
    "png", "jpg", "jpeg", "gif", "bmp", "tif", "tiff", "webp",
    "jp2", "jxl", "heic", "heif", "avif"
)

val pdfCorpus = tasks.register<Sync>("pdfCorpus") {
    duplicatesStrategy = DuplicatesStrategy.EXCLUDE
    from(rootProject.file("jpdfium/src/test/resources/pdfs")) {
        include("**/*.pdf")
        eachFile {
            if (file.length() > maxSeedBytes) exclude()
            relativePath = RelativePath(true, name)
        }
    }
    from(rootProject.file("native/bridge/fuzz/regressions")) {
        include("*.pdf")
        eachFile {
            if (file.length() > maxSeedBytes) exclude()
            relativePath = RelativePath(true, name)
        }
    }
    into(pdfSeedDir)
}

val imageCorpus = tasks.register<Sync>("imageCorpus") {
    from(rootProject.file("jpdfium/src/test/resources/images")) {
        imageExtensions.forEach { include("**/*.$it") }
        eachFile { relativePath = RelativePath(true, name) }
    }
    from(layout.projectDirectory.dir("src/main/resources/fuzz/images")) {
        eachFile { relativePath = RelativePath(true, name) }
    }
    into(imageSeedDir)
}

fun registerJazzerTask(
    name: String,
    target: String,
    corpus: TaskProvider<Sync>,
    seedDir: Provider<Directory>,
    corpusDir: Provider<Directory>
) {
    tasks.register<JavaExec>(name) {
        group = "verification"
        description = "Run the Jazzer target $target"
        dependsOn(corpus)

        classpath = sourceSets.main.get().runtimeClasspath
        mainClass.set("com.code_intelligence.jazzer.Jazzer")
        workingDir = layout.buildDirectory.dir("fuzz").get().asFile

        val duration = (findProperty("jpdfium.fuzz.duration") ?: "60s").toString()
        val fuzzDir = layout.buildDirectory.dir("fuzz").get().asFile
        args(
            "--target_class=$target",
            "--instrumentation_includes=stirling.software.jpdfium.**",
            "--max_duration=$duration",
            "--reproducer_path=$fuzzDir/reproducers",
            "-timeout=60",
            "-artifact_prefix=$fuzzDir/artifacts/"
        )
        // A fixed seed keeps the pull-request gate reproducible.
        findProperty("jpdfium.fuzz.seed")?.let { args("-seed=$it") }
        args(corpusDir.get().asFile.absolutePath, seedDir.get().asFile.absolutePath)

        jvmArgs(
            "--enable-native-access=ALL-UNNAMED",
            "-Djava.awt.headless=true",
            "-Djpdfium.maxRenderPixels=1000000",
            "-Djpdfium.image.max_pixels=1000000",
            "-Djpdfium.image.max_frames=8",
            "-Xmx2g",
            "-XX:+HeapDumpOnOutOfMemoryError",
            "-XX:HeapDumpPath=${fuzzDir.absolutePath}/heapdump.hprof",
            "-XX:+ExitOnOutOfMemoryError"
        )

        doFirst {
            fuzzDir.resolve("reproducers").mkdirs()
            fuzzDir.resolve("artifacts").mkdirs()
            corpusDir.get().asFile.mkdirs()
        }
    }
}

registerJazzerTask(
    "fuzzPdf",
    "stirling.software.jpdfium.fuzz.PdfFuzzTarget",
    pdfCorpus,
    pdfSeedDir,
    pdfCorpusDir
)

registerJazzerTask(
    "fuzzPdfText",
    "stirling.software.jpdfium.fuzz.PdfTextFuzzTarget",
    pdfCorpus,
    pdfSeedDir,
    pdfCorpusDir
)

registerJazzerTask(
    "fuzzPdfRender",
    "stirling.software.jpdfium.fuzz.PdfRenderFuzzTarget",
    pdfCorpus,
    pdfSeedDir,
    pdfCorpusDir
)

registerJazzerTask(
    "fuzzPdfEdit",
    "stirling.software.jpdfium.fuzz.PdfEditFuzzTarget",
    pdfCorpus,
    pdfSeedDir,
    pdfCorpusDir
)

registerJazzerTask(
    "fuzzPdfStructure",
    "stirling.software.jpdfium.fuzz.PdfStructureFuzzTarget",
    pdfCorpus,
    pdfSeedDir,
    pdfCorpusDir
)

registerJazzerTask(
    "fuzzImage",
    "stirling.software.jpdfium.fuzz.ImageFuzzTarget",
    imageCorpus,
    imageSeedDir,
    imageCorpusDir
)

registerJazzerTask(
    "fuzzImageEncode",
    "stirling.software.jpdfium.fuzz.ImageEncodeFuzzTarget",
    imageCorpus,
    imageSeedDir,
    imageCorpusDir
)

registerJazzerTask(
    "fuzzImageFrames",
    "stirling.software.jpdfium.fuzz.ImageFramesFuzzTarget",
    imageCorpus,
    imageSeedDir,
    imageCorpusDir
)

// Local triage helper: replay every file in a corpus directory through the
// edit target and print the active file before each call. A native crash
// leaves the offending file name as the last RUN line.
tasks.register<JavaExec>("replayPdfEdit") {
    group = "verification"
    description = "Replay a Jazzer PDF corpus through PdfEditFuzzTarget"
    classpath = sourceSets.main.get().runtimeClasspath
    mainClass.set("stirling.software.jpdfium.fuzz.CorpusReplay")
    args(layout.buildDirectory.dir("fuzz/corpus/pdfs").get().asFile.absolutePath)
    jvmArgs(
        "--enable-native-access=ALL-UNNAMED",
        "-Djava.awt.headless=true",
        "-Djpdfium.maxRenderPixels=1000000",
        "-Xmx2g"
    )
}
