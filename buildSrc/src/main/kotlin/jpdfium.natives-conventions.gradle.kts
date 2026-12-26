// Resource-only JAR - ships the platform-specific native library.
import java.security.MessageDigest
import java.util.zip.CRC32
import java.util.zip.Deflater
import java.util.zip.ZipEntry
import java.util.zip.ZipFile
import java.util.zip.ZipOutputStream
import org.gradle.jvm.toolchain.JavaLanguageVersion
import org.tukaani.xz.ARM64Options
import org.tukaani.xz.LZMA2Options
import org.tukaani.xz.X86Options
import org.tukaani.xz.XZ
import org.tukaani.xz.XZOutputStream

plugins {
    `java-library`
    `maven-publish`
    signing
}

java {
    // Resource-only module: no Java sources to compile. A JVM toolchain keeps
    // the javadoc/sources tasks deterministic without forcing a specific JDK
    // on consumers. 25 matches the library module; these jars are empty.
    toolchain {
        languageVersion = JavaLanguageVersion.of(25)
    }
    // Central Portal requires sources + javadoc jars for every published artifact.
    // These jars are empty for resource-only modules - the presence is what matters.
    withSourcesJar()
    withJavadocJar()
}

// Convention: CI builds the per-platform native libraries outside the build
// tree, under native/dist/<platform>/, where <platform> matches the module
// suffix (e.g. linux-x64, darwin-arm64). stageNatives copies those binaries
// plus native/licenses/ into build/staged-natives, which is registered as a
// resources source directory below and also receives the native-libs.txt
// manifest that NativeLoader reads at runtime.

val platform: String = project.name.removePrefix("jpdfium-natives-")
val distDir = rootProject.layout.projectDirectory.dir("native/dist/$platform")
val stagedRoot = layout.buildDirectory.dir("staged-natives")           // added as resources srcDir
val stagedPlatformDir = stagedRoot.map { it.dir("natives/$platform") } // real files land here
val stagedLicensesDir = stagedRoot.map { it.dir("licenses") }
val licensesDir = rootProject.layout.projectDirectory.dir("native/licenses")

// Keep the packaged NOTICE internally consistent: every notice it references
// must travel with both native jar families. The notices are small text files,
// and shipping the complete set prevents a family from naming a license that
// was filtered out of its jar.
val allLicenses = licensesDir.asFile.listFiles()
    ?.filter { it.isFile }
    ?.map { it.name }
    ?.sorted()
    ?: emptyList()
val coreLicenses = allLicenses
val vipsLicenses = allLicenses
val bundledLicenses = when {
    platform.startsWith("vips-") -> vipsLicenses
    else -> coreLicenses
}

val stageNatives = tasks.register<Copy>("stageNatives") {
    description = "Copy pre-built native libraries and license notices into the jar resource tree"
    group = "build"
    from(distDir) {
        include(
            "*.so",        // Linux: lib*.so (incl. PDFium components, bridge)
            "*.so.*",      // Linux: versioned bundled deps (libicuuc.so.74 etc.)
            "*.dylib",     // macOS: lib*.dylib
            "*.dll"        // Windows: *.dll (incl. vcpkg runtime DLLs)
        )
        into("natives/$platform")
    }
    from(licensesDir) {
        include(bundledLicenses)
        into("licenses")
    }
    into(stagedRoot)
    // Always run so the doFirst cleanup below executes even when there are no
    // dist binaries: the licenses source keeps the task non-empty, and a
    // missing dist dir contributes nothing instead of failing the build (local
    // dev, stub builds, etc.). Skipping via onlyIf would leave a previous
    // build's staged bundle in place while writeNativeManifest regenerates
    // manifests from those stale binaries, publishing the wrong native set.
    // Copy never removes: without this, switching real<->stub locally leaves
    // the previous bundle's libraries beside the new ones, and the jar ships
    // a mixed bridge/dependency set that loads (or crashes) unpredictably.
    doFirst { stagedRoot.get().asFile.deleteRecursively() }
}

val writeNativeManifest = tasks.register("writeNativeManifest") {
    description = "Write native-libs.txt and native-libs.sha256 for the staged natives"
    group = "build"
    dependsOn(stageNatives)
    val manifest = stagedPlatformDir.map { it.file("native-libs.txt") }
    val checksums = stagedPlatformDir.map { it.file("native-libs.sha256") }
    // Without the dist input Gradle can keep a stale manifest after a rebuild.
    inputs.files(distDir).withPropertyName("dist").optional()
    inputs.property("platform", platform)
    outputs.files(manifest, checksums)
    doLast {
        val dir = stagedPlatformDir.get().asFile
        if (!dir.isDirectory) return@doLast
        // The checksum file drives the content-addressed runtime cache, so it
        // must cover exactly the files the manifest lists.
        val entries = dir.listFiles()
            ?.filter { it.isFile && it.name != "native-libs.txt" && it.name != "native-libs.sha256" }
            ?.sortedBy { it.name }
            ?: emptyList()
        manifest.get().asFile.writeText(entries.joinToString("\n") { it.name } + if (entries.isEmpty()) "" else "\n")
        val digest = MessageDigest.getInstance("SHA-256")
        val buffer = ByteArray(8192)
        val lines = entries.joinToString("\n") { file ->
            file.inputStream().use { input ->
                while (true) {
                    val read = input.read(buffer)
                    if (read < 0) break
                    digest.update(buffer, 0, read)
                }
            }
            val hash = digest.digest().joinToString("") { "%02x".format(it) }
            "$hash  ${file.name}"
        }
        checksums.get().asFile.writeText(if (lines.isEmpty()) "" else lines + "\n")
    }
}

sourceSets.named("main") {
    // native/dist is the only source of truth: CMake still drops a legacy
    // copy of the PDFium component libs into src/main/resources, and mixing
    // that with the stripped/bundled dist set could publish unstripped or
    // already-deduped-away libraries. Stub builds stage into native/dist too.
    resources.setSrcDirs(listOf(stagedRoot))
}

// Resource-only jars, so the module name would otherwise be derived from the
// file name (jpdfium.natives.linux.x64). Declare it explicitly instead.
tasks.named<Jar>("jar") {
    manifest {
        attributes["Automatic-Module-Name"] =
            "stirling.software.jpdfium.natives." + platform.replace('-', '.')
    }
    doLast {
        val jarFile = archiveFile.get().asFile
        val tmp = File(jarFile.parentFile, jarFile.name + ".repack")
        try {
            ZipFile(jarFile).use { zip ->
                ZipOutputStream(tmp.outputStream().buffered()).use { out ->
                    out.setLevel(Deflater.BEST_COMPRESSION)
                    zip.entries().asSequence().sortedBy { it.name }.forEach { entry ->
                        val bytes = zip.getInputStream(entry).use { it.readBytes() }
                        val copy = ZipEntry(entry.name)
                        copy.time = entry.time
                        if (entry.name.endsWith(".xz")) {
                            val crc = CRC32().apply { update(bytes) }
                            copy.method = ZipEntry.STORED
                            copy.size = bytes.size.toLong()
                            copy.compressedSize = bytes.size.toLong()
                            copy.crc = crc.value
                        } else {
                            copy.method = ZipEntry.DEFLATED
                        }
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

tasks.withType<AbstractCopyTask>().configureEach {
    duplicatesStrategy = DuplicatesStrategy.EXCLUDE
}

// Native payloads are deflated once by the jar already; xz adds a second,
// content-aware reduction (typically 20-35% on ELF/Mach-O/PE libraries). Keep
// the published jar smaller without changing the extracted cache layout or the
// raw checksums in native-libs.txt/sha256.
val nativePattern = Regex(""".*\.(so|dylib|dll)(\..*)?$""")
val xzNatives = (project.findProperty("jpdfium.natives.xz") ?: "true")
    .toString()
    .toBoolean()
val compressStagedNatives = tasks.register("compressStagedNatives") {
    description = "xz-compress staged native payloads for the published jars"
    group = "build"
    enabled = xzNatives
    dependsOn(writeNativeManifest)
    // Compression is deliberately cheap enough to run on every build; the
    // staged tree itself is the cache, so no separate output directory.
    outputs.upToDateWhen { false }
    doLast {
        val dir = stagedPlatformDir.get().asFile
        if (!dir.isDirectory) return@doLast
        val libs = dir.listFiles()
            ?.filter { it.isFile && nativePattern.matches(it.name) }
            ?.sortedBy { it.name }
            ?: emptyList()
        if (libs.isEmpty()) return@doLast

        if (libs.size > 1 || platform.startsWith("vips-")) {
            // Solid 16-byte-aligned BCJ+LZMA2 pack shares a 32 MiB dictionary
            // across all libraries in the jar (measured -0.57 MB on core
            // darwin-arm64 and -1.49 MB across the 6 vips jars).
            // Intentional: one solid bundle uses a single XZInputStream (one
            // decoder, capped at 64 MiB by NativeLoader.XZ_MEMORY_LIMIT_KB),
            // unlike the loose per-file .xz layout whose ~26 decoders are why
            // #359 shrinks the per-file dictionary to 1 MiB.
            val lzma = LZMA2Options(9).apply {
                dictSize = 32 shl 20
                niceLen = 273
                depthLimit = 0
                when {
                    platform == "darwin-x64" -> { setLcLp(3, 0); setPb(1) }
                    platform.endsWith("-arm64") -> { setLcLp(1, 2); setPb(2) }
                    platform.endsWith("-x64") -> { setLcLp(3, 0); setPb(2) }
                }
            }
            val filters = when {
                platform.endsWith("-x64") -> arrayOf(X86Options(), lzma)
                platform.endsWith("-arm64") -> arrayOf(ARM64Options(), lzma)
                else -> arrayOf(lzma)
            }
            val bundleFile = File(dir, "bundle.xz")
            val sizesFile = File(dir, "bundle.sizes")
            val sizeLines = StringBuilder()
            XZOutputStream(bundleFile.outputStream().buffered(), filters, XZ.CHECK_CRC32).use { out ->
                val padBuf = ByteArray(16)
                for (raw in libs) {
                    val len = raw.length()
                    sizeLines.append(raw.name).append('\t').append(len).append('\n')
                    raw.inputStream().buffered().use { it.copyTo(out) }
                    val pad = ((-len) and 15L).toInt()
                    if (pad > 0) out.write(padBuf, 0, pad)
                }
            }
            sizesFile.writeText(sizeLines.toString())
            libs.forEach { it.delete() }
        } else {
            // BCJ + tuned LZMA2 per platform (measured against release binaries).
            libs.forEach { raw ->
                val packed = File(raw.parentFile, raw.name + ".xz")
                val lzma = LZMA2Options(9).apply {
                    dictSize = 32 shl 20
                    niceLen = 273
                    depthLimit = 0
                    when (platform) {
                        "linux-x64", "windows-x64" -> { setLcLp(3, 0); setPb(2) }
                        "darwin-x64" -> { setLcLp(3, 0); setPb(1) }
                        "linux-arm64", "darwin-arm64" -> { setLcLp(1, 2); setPb(2) }
                        "windows-arm64" -> { setLcLp(2, 2); setPb(2) }
                        else -> when {
                            platform.endsWith("-arm64") -> { setLcLp(2, 2); setPb(2) }
                            platform.endsWith("-x64") -> { setLcLp(3, 0); setPb(2) }
                        }
                    }
                }
                val filters = when {
                    platform.endsWith("-x64") -> arrayOf(X86Options(), lzma)
                    platform.endsWith("-arm64") -> arrayOf(ARM64Options(), lzma)
                    else -> arrayOf(lzma)
                }
                XZOutputStream(packed.outputStream().buffered(), filters, XZ.CHECK_CRC32).use { out ->
                    raw.inputStream().buffered().use { it.copyTo(out) }
                }
                raw.delete()
            }
        }
    }
}

tasks.named("processResources") {
    dependsOn(compressStagedNatives)
}

// A platform leg can be intentionally skipped (see the release workflow
// matrix NOTE). Publishing its natives jar anyway would resolve for
// consumers while containing no binaries, so skip those publications with
// a loud warning instead of failing the whole release.
tasks.matching {
    it.name.startsWith("publish") &&
        (it.name.endsWith("Repository") || it.name.contains("MavenLocal"))
}.configureEach {
    onlyIf("natives bundle present, skipped otherwise (see release.yml matrix NOTE)") {
        val dir = stagedPlatformDir.get().asFile
        val nativePattern = Regex(""".*\.(so|dylib|dll)(\..*)?(\.xz)?$""")
        val hasRawOrXz = dir.listFiles()
            ?.any { it.isFile && nativePattern.matches(it.name) } == true
        val hasSolidBundle = File(dir, "bundle.xz").let { it.isFile && it.length() > 0L }
            && File(dir, "bundle.sizes").let { it.isFile && it.length() > 0L }
        val ok = hasRawOrXz || hasSolidBundle
        if (!ok) logger.warn("Skipping ${it.name}: no staged natives for $platform")
        ok
    }
}

tasks.named<Jar>("sourcesJar") {
    dependsOn(writeNativeManifest)
    eachFile {
        val p = relativePath.pathString
        // Binary jars carry all third-party license texts; empty source jars
        // only keep NOTICE.txt so 12 modules do not duplicate ~2.25 MB.
        if (p.startsWith("natives/") || (p.startsWith("licenses/") && p != "licenses/NOTICE.txt")) {
            exclude()
        }
    }
}
tasks.named("javadocJar") {
    dependsOn(writeNativeManifest)
}

publishing {
    publications {
        create<MavenPublication>("mavenJava") {
            from(components["java"])

            pom {
                name.set("JPDFium natives for ${project.name.removePrefix("jpdfium-natives-")}")
                description.set("Prebuilt JPDFium native libraries for ${project.name.removePrefix("jpdfium-natives-")}")
                url.set("https://github.com/Stirling-Tools/JPDFium")

                // Maven reads several <license> entries as alternatives, so the MIT bridge and the
                // bundled third-party libraries share one entry that points at the full notice.
                licenses {
                    license {
                        name.set("MIT License (JPDFium bridge) AND the licenses of the bundled third-party libraries in licenses/NOTICE.txt")
                        url.set("https://github.com/Stirling-Tools/JPDFium/blob/main/native/licenses/NOTICE.txt")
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
