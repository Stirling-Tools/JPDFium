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
            }
        }
    }
}
