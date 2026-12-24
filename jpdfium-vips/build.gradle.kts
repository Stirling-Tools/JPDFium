import jpdfium.HostPlatform
import org.gradle.api.file.RelativePath

plugins {
    id("jpdfium.library-conventions")
}

// The module has no descriptor because it is compiled against vips-ffm's
// automatic modules, so give the jar a stable module name for the module path.
tasks.named<Jar>("jar") {
    manifest {
        attributes["Automatic-Module-Name"] = "stirling.software.jpdfium.vips"
    }
}

publishing {
    publications {
        getByName<MavenPublication>("mavenJava") {
            pom {
                name.set("JPDFium libvips support")
                description.set("Optional libvips image encoding for JPDFium: WebP, HEIC, AVIF, JXL, and JPEG 2000")
            }
        }
    }
}

// The vips natives platform for tests: -Pjpdfium.testVipsNatives=vips-<platform>,
// defaulting to the same host platform as -Pjpdfium.testNatives.
val hostPlatform = HostPlatform.detect()
val testNatives = (findProperty("jpdfium.testNatives") ?: hostPlatform).toString()
val testVipsNatives = (findProperty("jpdfium.testVipsNatives") ?: "vips-$testNatives").toString()

// The vips tests read a sample PDF from the classpath. jpdfium leaves its
// GraalVM smoke fixtures out of the published jar, so this module carries its own
// copy under src/test/resources instead of depending on jpdfium's artifact.
dependencies {
    api(project(":jpdfium"))
    implementation(libs.vips.ffm)
    implementation(libs.xz)
    testImplementation(libs.pdfbox)
    // Bring the bundled vips natives onto the TEST runtime classpath only, so
    // VipsNatives finds /natives/vips-<platform>/ and the vipsSmokeTest (and
    // the other vips tests) exercise the exact bundled libvips being shipped.
    // Resolved lazily by Gradle; a no-op when the dist dir is empty (tests then
    // fall back to a system libvips or skip).
    findProject(":jpdfium-natives:jpdfium-natives-$testNatives")?.let {
        testRuntimeOnly(it)
    }
    findProject(":jpdfium-natives:jpdfium-natives-$testVipsNatives")?.let {
        testRuntimeOnly(it)
    }
}

tasks.named<Test>("test") {
    systemProperty(
        "jpdfium.test.runtimeClasspath",
        sourceSets.test.get().runtimeClasspath.asPath
    )
}

// Jazzer fuzz source set. It lives outside src/test so the target is visible
// to fuzzing tooling and to Scorecard's Fuzzing check.
val fuzzSourceSet = sourceSets.create("fuzz") {
    java.srcDir("src/fuzz/java")
    compileClasspath += sourceSets.main.get().output
    runtimeClasspath += output + compileClasspath
}
configurations["fuzzImplementation"].extendsFrom(configurations.implementation.get())
configurations["fuzzRuntimeOnly"].extendsFrom(configurations.runtimeOnly.get())
configurations["fuzzRuntimeClasspath"].extendsFrom(configurations.runtimeClasspath.get())

dependencies {
    "fuzzRuntimeOnly"("com.code-intelligence:jazzer:0.30.0")
    findProject(":jpdfium-natives:jpdfium-natives-$testNatives")?.let {
        "fuzzRuntimeOnly"(it)
    }
    findProject(":jpdfium-natives:jpdfium-natives-$testVipsNatives")?.let {
        "fuzzRuntimeOnly"(it)
    }
}

val vipsSeedDir = layout.buildDirectory.dir("fuzz/seeds/images")
val vipsCorpusDir = layout.buildDirectory.dir("fuzz/corpus/images")
val vipsImageExtensions = listOf(
    "png", "jpg", "jpeg", "gif", "bmp", "tif", "tiff", "webp",
    "jp2", "jxl", "heic", "heif", "avif"
)
val vipsCorpus = tasks.register<Sync>("vipsCorpus") {
    from(rootProject.file("jpdfium-fuzz/src/main/resources/fuzz/images")) {
        eachFile { relativePath = RelativePath(true, name) }
    }
    from(rootProject.file("jpdfium/src/test/resources/images")) {
        vipsImageExtensions.forEach { include("**/*.$it") }
        eachFile { relativePath = RelativePath(true, name) }
    }
    into(vipsSeedDir)
}

tasks.register<JavaExec>("fuzzVips") {
    group = "verification"
    description = "Run Jazzer against the libvips image decode path"
    dependsOn(vipsCorpus)

    classpath = fuzzSourceSet.runtimeClasspath
    mainClass.set("com.code_intelligence.jazzer.Jazzer")
    workingDir = layout.buildDirectory.dir("fuzz").get().asFile

    val duration = (findProperty("jpdfium.fuzz.duration") ?: "60s").toString()
    val fuzzDir = layout.buildDirectory.dir("fuzz").get().asFile
    args(
        "--target_class=stirling.software.jpdfium.vips.fuzz.VipsFuzzTarget",
        "--instrumentation_includes=stirling.software.jpdfium.**",
        "--max_duration=$duration",
        "--reproducer_path=$fuzzDir/reproducers",
        "-artifact_prefix=$fuzzDir/artifacts/",
        vipsCorpusDir.get().asFile.absolutePath,
        vipsSeedDir.get().asFile.absolutePath
    )

    jvmArgs(
        "--enable-native-access=ALL-UNNAMED",
        "-Djava.awt.headless=true",
        "-Djpdfium.image.max_pixels=1000000",
        "-Djpdfium.image.max_frames=64",
        "-Xmx2g"
    )

    // Malformed images make libvips emit a warning per decode attempt; that
    // floods the fuzz log without affecting findings (errors still surface).
    environment("VIPS_WARNING", "1")

    doFirst {
        fuzzDir.resolve("reproducers").mkdirs()
        fuzzDir.resolve("artifacts").mkdirs()
        vipsCorpusDir.get().asFile.mkdirs()
    }
}

// Run: ./gradlew :jpdfium-vips:vipsSmokeTest -Pjpdfium.testNatives=<platform> -Pjpdfium.testVipsNatives=vips-<platform>
// Functional smoke of the bundled vips natives: renders a real PDF through the
// production NativeLoader path and encodes it to every major format (HEIF,
// HEIC, AVIF, JXL, PNG, JPEG, WEBP, TIFF), verifying each round-trips. The
// PDFium natives come from the jpdfium api dependency (resolved via
// -Pjpdfium.testNatives); the vips natives come from the testRuntimeOnly dep
// above.
tasks.register<Test>("vipsSmokeTest") {
    group = "verification"
    description = "Smoke test the bundled vips natives: render a PDF to every major image format"
    useJUnitPlatform()
    testClassesDirs = sourceSets.test.get().output.classesDirs
    classpath = sourceSets.test.get().runtimeClasspath
    systemProperty("jpdfium.vips.smoke", "true")
    filter { includeTestsMatching("*VipsSmokeTest") }
    jvmArgs("--enable-native-access=ALL-UNNAMED")
    maxHeapSize = "2g"
    testLogging {
        events("passed", "skipped", "failed", "standardOut", "standardError")
        exceptionFormat = org.gradle.api.tasks.testing.logging.TestExceptionFormat.FULL
        showStackTraces = true
        showCauses = true
    }
}
