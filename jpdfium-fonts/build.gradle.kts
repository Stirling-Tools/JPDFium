import java.util.zip.CRC32
import java.util.zip.Deflater
import java.util.zip.ZipEntry
import java.util.zip.ZipFile
import java.util.zip.ZipOutputStream
import org.tukaani.xz.LZMA2Options
import org.tukaani.xz.XZ
import org.tukaani.xz.XZInputStream
import org.tukaani.xz.XZOutputStream

plugins {
    id("jpdfium.library-conventions")
}

// Solid-pack the 25 fallback TrueType faces into one LZMA2 stream (16 MiB
// dictionary, under PdfFontEmbedder's 17 MiB decoder cap). Sharing tables
// across font families saves ~699 KB (-12.8%) vs 25 separate .ttf.xz entries.
val packBundledFonts = tasks.register("packBundledFonts") {
    description = "Solid-compress bundled fallback fonts into fonts/fonts.pack.xz"
    group = "build"
    val srcDir = layout.projectDirectory.dir("src/main/resources/fonts")
    val outDir = layout.buildDirectory.dir("packed-fonts/fonts")
    inputs.dir(srcDir)
    outputs.dir(outDir)
    doLast {
        val src = srcDir.asFile
        val dst = outDir.get().asFile
        dst.deleteRecursively()
        dst.mkdirs()
        val manifestLines = src.resolve("manifest.tsv").readLines()
        val resources = manifestLines
            .map { it.trim() }
            .filter { it.isNotEmpty() && !it.startsWith("#") }
            .map { it.substringBefore('\t').trim() }
        val sizes = StringBuilder()
        val lzma = LZMA2Options(9).apply {
            dictSize = 16 shl 20
            niceLen = 273
            depthLimit = 0
            setLcLp(3, 0)
            setPb(2)
        }
        XZOutputStream(dst.resolve("fonts.pack.xz").outputStream().buffered(), lzma, XZ.CHECK_CRC32).use { out ->
            for (name in resources) {
                val packed = src.resolve(name)
                val raw = packed.inputStream().buffered().use { input ->
                    XZInputStream(input).use { it.readBytes() }
                }
                sizes.append(name).append('\t').append(raw.size).append('\n')
                out.write(raw)
            }
        }
        dst.resolve("fonts.pack.tsv").writeText(sizes.toString())
    }
}

// Resource-only module: ships the deterministic fallback font pack. The core
// jpdfium jar stays small; applications that need offline metric-compatible
// fallbacks opt in with a runtime dependency on this artifact.
tasks.named<Jar>("jar") {
    dependsOn(packBundledFonts)
    exclude("fonts/*.ttf.xz")
    from(packBundledFonts.map { layout.buildDirectory.dir("packed-fonts") })
    manifest {
        attributes["Automatic-Module-Name"] = "stirling.software.jpdfium.fonts"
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

// The resource-only jar already contains the pack; do not duplicate the fonts
// into the published sources artifact.
tasks.named<Jar>("sourcesJar") {
    exclude("fonts/**")
}

publishing {
    publications {
        getByName<MavenPublication>("mavenJava") {
            pom {
                name.set("JPDFium bundled fallback fonts")
                description.set("Optional deterministic fallback font pack for JPDFium")
                // This resource-only artifact carries fonts under OFL, Bitstream
                // Vera, and Apache-2.0; the shared convention skips its MIT entry
                // for this module.
                licenses {
                    license {
                        name.set("SIL Open Font License 1.1")
                        url.set("https://openfontlicense.org/")
                    }
                    license {
                        name.set("Bitstream Vera License")
                        url.set("https://dejavu-fonts.github.io/License.html")
                    }
                    license {
                        name.set("Apache License 2.0")
                        url.set("https://www.apache.org/licenses/LICENSE-2.0")
                    }
                }
            }
        }
    }
}
