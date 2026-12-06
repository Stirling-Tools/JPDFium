plugins {
    id("jpdfium.library-conventions")
}

// Resource-only module: ships the deterministic fallback font pack. The core
// jpdfium jar stays small; applications that need offline metric-compatible
// fallbacks opt in with a runtime dependency on this artifact.
tasks.named<Jar>("jar") {
    manifest {
        attributes["Automatic-Module-Name"] = "stirling.software.jpdfium.fonts"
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
