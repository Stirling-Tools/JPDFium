import com.diffplug.gradle.spotless.SpotlessExtension
import com.github.spotbugs.snom.Confidence
import com.github.spotbugs.snom.Effort
import com.github.spotbugs.snom.SpotBugsTask
import java.util.zip.Deflater
import java.util.zip.ZipEntry
import java.util.zip.ZipFile
import java.util.zip.ZipOutputStream
import net.ltgt.gradle.errorprone.CheckSeverity
import net.ltgt.gradle.errorprone.errorprone
import org.gradle.jvm.toolchain.JavaLanguageVersion

plugins {
    `java-library`
    `maven-publish`
    signing
    checkstyle
    pmd
    jacoco
    id("com.github.spotbugs")
    id("net.ltgt.errorprone")
}

apply(plugin = "com.diffplug.spotless")

// SpotBugs: run as part of `check` and generate a report. The plugin resolves
// its own spotbugs core; keep it on a Java-25-capable version.
spotbugs {
    toolVersion.set("4.9.8")
    ignoreFailures.set(false)  // gate: the accepted-finding filter lives in config/spotbugs/excludes.xml
    effort.set(Effort.MAX)
    reportLevel.set(Confidence.MEDIUM)
    excludeFilter.set(rootProject.file("config/spotbugs/excludes.xml"))
}
dependencies {
    // Security patterns (SQL injection, weak crypto, unsafe deserialization)
    // run as a SpotBugs plugin; findings go through the same excludes filter.
    spotbugsPlugins("com.h3xstream.findsecbugs:findsecbugs-plugin:1.14.0")
}
tasks.withType<SpotBugsTask>().configureEach {
    reports {
        create("xml") { required.set(true) }
        create("html") { required.set(true) }
    }
}

java {
    // Modern idiom: a JVM toolchain auto-selects (and can auto-provision via
    // the foojay resolver) a JDK matching the language level, instead of
    // pinning source/targetCompatibility to the daemon JVM.
    toolchain {
        languageVersion = JavaLanguageVersion.of(25)
    }
    withJavadocJar()
    withSourcesJar()
}

// Checkstyle is a gate: the tree has no warnings, so any new one fails `check`.
checkstyle {
    toolVersion = "13.10.0"
    configFile = rootProject.file("config/checkstyle/checkstyle.xml")
    isIgnoreFailures = false
    maxErrors = 0
    maxWarnings = 0
}

tasks.withType<Checkstyle>().configureEach {
    isIgnoreFailures = false
    maxErrors = 0
    maxWarnings = 0
    exclude("**/stirling/software/jpdfium/panama/**")
    exclude("**/module-info.java")
}

pmd {
    toolVersion = "7.26.0"
    isConsoleOutput = true
    isIgnoreFailures = false
    maxFailures = 0
    ruleSets = emptyList()
    ruleSetFiles = files(rootProject.file("config/pmd/ruleset.xml"))
}

tasks.withType<Pmd>().configureEach {
    exclude("**/stirling/software/jpdfium/panama/**")
}

// Test sources run under a test-scoped ruleset: the main ruleset's
// assertion-message and resource-ownership rules do not fit fixtures.
tasks.withType<Pmd>().configureEach {
    if (name == "pmdTest") {
        ruleSetFiles = files(rootProject.file("config/pmd/ruleset-test.xml"))
    }
}

configure<SpotlessExtension> {
    java {
        target("src/**/*.java")
        targetExclude("**/panama/**")
        removeUnusedImports()
        trimTrailingWhitespace()
        endWithNewline()
    }
}

tasks.withType<Javadoc> {
    (options as StandardJavadocDocletOptions).apply {
        // Real validation for the public documentation: doclint checks links, HTML
        // and references, and `-missing` only silences the "no comment" group so
        // accessors are not required to carry boilerplate. The flags are booleans:
        // a string option would append its value to the option list as a separate
        // token after `-Xdoclint`, which is not what doclint expects. Gradle keeps
        // the progress chatter out of the log without an explicit `-quiet`.
        // Warnings are errors, matching the compiler settings below. The generated
        // `panama` bindings are part of the source set and currently pass, so they
        // are not validated separately.
        addBooleanOption("Xdoclint:all,-missing", true)
        addBooleanOption("Werror", true)
        // Trim the documentation artifact: skip bundled web fonts and timestamps.
        addBooleanOption("-no-fonts", true)
        addBooleanOption("notimestamp", true)
        encoding = "UTF-8"
        charSet = "UTF-8"
    }
    doLast {
        // Safely minify generated Javadoc HTML outside <pre> blocks to shrink
        // javadoc.jar while preserving all API docs and code formatting.
        val outDir = destinationDir ?: return@doLast
        val preSplit = Regex("(<pre\\b.*?</pre>)", setOf(RegexOption.DOT_MATCHES_ALL, RegexOption.IGNORE_CASE))
        val htmlComment = Regex("<!--(?!\\[).*?-->", RegexOption.DOT_MATCHES_ALL)
        val lineWs = Regex("[ \\t]*\\n[ \\t]*")
        val multiNl = Regex("\\n{2,}")
        outDir.walkTopDown().filter { it.isFile && it.extension == "html" }.forEach { file ->
            val text = file.readText(Charsets.UTF_8)
            val result = StringBuilder(text.length)
            var last = 0
            for (m in preSplit.findAll(text)) {
                val plain = text.substring(last, m.range.first)
                    .replace(htmlComment, "")
                    .replace(lineWs, "\n")
                    .replace(multiNl, "\n")
                result.append(plain).append(m.value)
                last = m.range.last + 1
            }
            if (last < text.length) {
                result.append(
                    text.substring(last)
                        .replace(htmlComment, "")
                        .replace(lineWs, "\n")
                        .replace(multiNl, "\n")
                )
            }
            val minified = result.toString()
            if (minified.length < text.length) {
                file.writeText(minified, Charsets.UTF_8)
            }
        }
    }
}

// Maximize standard DEFLATE compression (level 9) on library, sources, and
// javadoc jars without altering archive compatibility or entry order.
tasks.withType<Jar>().configureEach {
    doLast {
        if ((project.name == "jpdfium-fonts" && name == "jar") || name == "jmhJar") return@doLast
        val jarFile = archiveFile.get().asFile
        if (!jarFile.exists()) return@doLast
        val tmp = File(jarFile.parentFile, jarFile.name + ".repack")
        try {
            ZipFile(jarFile).use { zip ->
                ZipOutputStream(tmp.outputStream().buffered()).use { out ->
                    out.setLevel(Deflater.BEST_COMPRESSION)
                    zip.entries().asSequence().sortedBy { it.name }.forEach { entry ->
                        val bytes = zip.getInputStream(entry).use { it.readBytes() }
                        val copy = ZipEntry(entry.name)
                        copy.time = entry.time
                        copy.method = ZipEntry.DEFLATED
                        out.putNextEntry(copy)
                        out.write(bytes)
                        out.closeEntry()
                    }
                }
            }
            tmp.copyTo(jarFile, overwrite = true)
        } finally {
            tmp.delete()
        }
    }
}

// Strict compilation: every javac lint is an error (hand-written and test),
// except `restricted` - this library's entire purpose is the Foreign Function &
// Memory API, whose methods (Linker/downcallHandle, MemorySegment.reinterpret,
// System.load) are restricted by design and run under --enable-native-access.
tasks.withType<JavaCompile> {
    options.encoding = "UTF-8"
    // Keep SourceFile + LineNumberTable for stack traces while dropping
    // LocalVariableTable (~223 KB raw in jpdfium.jar).
    options.compilerArgs.addAll(listOf("-g:lines,source", "-Xlint:all", "-Xlint:-restricted", "-Werror"))
    // Error Prone bug patterns as compile errors; generated jextract
    // bindings are excluded (regenerated, not hand-maintained).
    options.errorprone {
        disableWarningsInGeneratedCode.set(true)
        excludedPaths.set(".*/panama/JpdfiumH.*")
        // Deprecated compat APIs are intentional; records carry byte arrays
        // by design; mixed-mutability returns are a deliberate API shape.
        check("InlineMeSuggester", CheckSeverity.OFF)
        check("ArrayRecordComponent", CheckSeverity.OFF)
        check("MixedMutabilityReturnType", CheckSeverity.OFF)
            check("StringSplitter", CheckSeverity.OFF)
    }
}

tasks.matching { it.name.lowercase().contains("jmh") }.configureEach {
    if (this is JavaCompile) {
        options.compilerArgs.remove("-Werror")
    }
}

dependencies {
    // JUnit lives in buildSrc convention plugins; version catalogs don't expose
    // accessors to precompiled script plugins in Gradle 9, so the coordinate
    // stays a literal here. The version is the single source of truth in
    // gradle/libs.versions.toml (`junit`) - keep the two in step.
    errorprone("com.google.errorprone:error_prone_core:2.52.0")
    testImplementation(platform("org.junit:junit-bom:6.1.3"))
    testImplementation("org.junit.jupiter:junit-jupiter")
    testRuntimeOnly("org.junit.platform:junit-platform-launcher")
}

tasks.withType<Test>().configureEach {
    useJUnitPlatform()
    jvmArgs("--enable-native-access=ALL-UNNAMED", "-XX:+UnlockExperimentalVMOptions", "-XX:-UseJVMCICompiler", "-Xmx2g")
    maxHeapSize = "2g"
    // Test-only image fixtures must not initialise AppKit on macOS runners.
    systemProperty("java.awt.headless", "true")
    systemProperties(System.getProperties().mapKeys { it.key.toString() }.filterKeys {
        it.startsWith("jpdfium.") || it.startsWith("vipsffm.")
    })
}

// JaCoCo coverage: emit the XML report CI consumes to enforce a coverage
// regression gate (see coverage.yml).
tasks.withType<JacocoReport>().configureEach {
    reports {
        xml.required.set(true)
        csv.required.set(false)
        html.required.set(true)
    }
}

tasks.withType<JavaExec> {
    jvmArgs("--enable-native-access=ALL-UNNAMED")
}

publishing {
    publications {
        create<MavenPublication>("mavenJava") {
            from(components["java"])

            pom {
                name.set("JPDFium")
                description.set("PDF rendering, editing, and redaction for Java, powered by PDFium")
                url.set("https://github.com/Stirling-Tools/JPDFium")

                // The resource-only font pack is distributed under the font
                // licenses, not the library's MIT license. Its module build
                // declares those licenses itself.
                if (project.name != "jpdfium-fonts") {
                    licenses {
                        license {
                            name.set("MIT License")
                            url.set("https://opensource.org/licenses/MIT")
                        }
                    }
                }

                developers {
                    developer {
                        id.set("stirling-tools")
                        name.set("Stirling Tools")
                        url.set("https://github.com/Stirling-Tools")
                    }
                }

                scm {
                    connection.set("scm:git:git://github.com/Stirling-Tools/JPDFium.git")
                    developerConnection.set("scm:git:ssh://github.com/Stirling-Tools/JPDFium.git")
                    url.set("https://github.com/Stirling-Tools/JPDFium")
                }
            }
        }
    }

    repositories {
        maven {
            name = "centralPortal"
            val releasesUrl = uri("https://ossrh-staging-api.central.sonatype.com/service/local/staging/deploy/maven2/")
            val snapshotsUrl = uri("https://central.sonatype.com/repository/maven-snapshots/")
            url = if (version.toString().endsWith("SNAPSHOT")) snapshotsUrl else releasesUrl
            credentials {
                username = findProperty("centralPortalUsername")?.toString()
                    ?: findProperty("ossrhUsername")?.toString()
                    ?: System.getenv("CENTRAL_PORTAL_USERNAME")
                    ?: System.getenv("OSSRH_USERNAME") ?: ""
                password = findProperty("centralPortalPassword")?.toString()
                    ?: findProperty("ossrhPassword")?.toString()
                    ?: System.getenv("CENTRAL_PORTAL_PASSWORD")
                    ?: System.getenv("OSSRH_PASSWORD") ?: ""
            }
        }
        maven {
            name = "githubPackages"
            val targetRepo = (findProperty("githubPackagesRepo")?.toString()
                ?: System.getenv("GITHUB_REPOSITORY")
                ?: "Stirling-Tools/JPDFium")
            url = uri("https://maven.pkg.github.com/$targetRepo")
            credentials {
                username = findProperty("githubActor")?.toString()
                    ?: System.getenv("GITHUB_ACTOR") ?: ""
                password = findProperty("githubToken")?.toString()
                    ?: System.getenv("GITHUB_TOKEN") ?: ""
            }
        }
    }
}

signing {
    val signingKey = findProperty("signing.key")?.toString() ?: System.getenv("GPG_SIGNING_KEY")
    val signingPassword = findProperty("signing.password")?.toString() ?: System.getenv("GPG_SIGNING_PASSWORD")
    if (signingKey != null && signingPassword != null) {
        useInMemoryPgpKeys(signingKey, signingPassword)
        sign(publishing.publications["mavenJava"])
    }
}
