# Installation

JPDFium publishes to https://maven.stirlingpdf.com under the `com.stirling` group. Each release is then also sent to Maven Central, but that copy is best effort: a release can be on maven.stirlingpdf.com before, or without, reaching Central. The current release is **1.3.3**.

## Requirements

- Java 25. JPDFium calls native libraries through Java's Foreign Function and Memory API.
- The JVM flag `--enable-native-access=ALL-UNNAMED`.
- One native module matching the platform that runs your application.

Java 25 is the version JPDFium is built and tested against. Earlier releases are not supported.

## Modules

| Module | Purpose | Scope |
|---|---|---|
| `com.stirling:jpdfium` | The library. Pure Java, no native code of its own. | compile |
| `com.stirling:jpdfium-fonts` | Optional deterministic fallback font pack for offline font embedding. Available from 1.3.4 (unreleased). | runtime |
| `com.stirling:jpdfium-bom` | Bill of materials. Pins a consistent version across all modules below. | platform |
| `com.stirling:jpdfium-natives-<platform>` | Prebuilt PDFium binaries for one platform. | runtime |
| `com.stirling:jpdfium-vips` | Optional libvips image codec for additional formats. | runtime |
| `com.stirling:jpdfium-natives-vips-<platform>` | Prebuilt libvips binaries for one platform. | runtime |
| `com.stirling:jpdfium-spring` | Property holders for Spring Boot applications. No auto-configuration yet. | compile |

## Gradle (Kotlin DSL)

Windows x64. Substitute the native module for your platform from the table below.

```kotlin
repositories {
    maven("https://maven.stirlingpdf.com") {
        content { includeGroup("com.stirling") }
    }
    mavenCentral()
}

dependencies {
    implementation(platform("com.stirling:jpdfium-bom:1.3.3"))
    implementation("com.stirling:jpdfium")
    runtimeOnly("com.stirling:jpdfium-natives-windows-x64")
}
```

## Maven

Windows x64.

```xml
<repositories>
    <repository>
        <id>stirling</id>
        <url>https://maven.stirlingpdf.com</url>
    </repository>
</repositories>

<dependencyManagement>
    <dependencies>
        <dependency>
            <groupId>com.stirling</groupId>
            <artifactId>jpdfium-bom</artifactId>
            <version>1.3.3</version>
            <type>pom</type>
            <scope>import</scope>
        </dependency>
    </dependencies>
</dependencyManagement>

<dependencies>
    <dependency>
        <groupId>com.stirling</groupId>
        <artifactId>jpdfium</artifactId>
    </dependency>
    <dependency>
        <groupId>com.stirling</groupId>
        <artifactId>jpdfium-natives-windows-x64</artifactId>
        <scope>runtime</scope>
    </dependency>
</dependencies>
```

## Platform artifacts

Every artifact is published for `x64` and `arm64`.

| Runtime platform | Native module |
|---|---|
| Linux (glibc) | `jpdfium-natives-linux-x64`, `jpdfium-natives-linux-arm64` |
| Linux musl, such as Alpine | `jpdfium-natives-linux-musl-x64`, `jpdfium-natives-linux-musl-arm64` |
| macOS | `jpdfium-natives-darwin-x64`, `jpdfium-natives-darwin-arm64` |
| Windows | `jpdfium-natives-windows-x64`, `jpdfium-natives-windows-arm64` |

Every coordinate uses the `com.stirling` group. The optional libvips modules insert `vips`, for example `com.stirling:jpdfium-natives-vips-linux-x64`.

### Bundled fallback fonts

`com.stirling:jpdfium-fonts` is optional. It carries the bundled metric-compatible fallback faces used by `PdfFontEmbedder` when a document is missing fonts and no matching system font is installed. Without it, embedding still uses installed system fonts; offline containers may have no suitable fallback.

On the module path, a named application that requires only `stirling.software.jpdfium`
does not automatically resolve the resource-only `jpdfium-fonts` automatic module. Add
`--add-modules stirling.software.jpdfium.fonts` (or an explicit requirement) when relying
on the bundled pack.

The module first ships in 1.3.4, which is unreleased. The published 1.3.3 BOM and POMs do not manage it, so add it with an explicit version. When a release BOM manages the module, the version can be omitted.

Gradle:

```kotlin
dependencies {
    runtimeOnly("com.stirling:jpdfium-fonts:1.3.4")
}
```

Maven:

```xml
<dependency>
    <groupId>com.stirling</groupId>
    <artifactId>jpdfium-fonts</artifactId>
    <version>1.3.4</version>
    <scope>runtime</scope>
</dependency>
```

The musl modules are experimental. They are packaged only when the Alpine PDFium prebuild is available, so a release can publish them without libraries, and loading then fails with `NativeNotFoundException`. Use a glibc base image, or build the natives yourself as described in the [contributing guide](../CONTRIBUTING.md).

## Spring Boot

`com.stirling:jpdfium-spring` holds the JPDFium property types for Spring Boot applications. The module ships no auto-configuration, so `JPDFiumProperties` carries no annotations and an application has to register it:

```java
@Configuration(proxyBeanMethods = false)
class JpdfiumConfiguration {

    @Bean
    @ConfigurationProperties(prefix = "jpdfium")
    JPDFiumProperties jpdfiumProperties() {
        return new JPDFiumProperties();
    }
}
```

Declare the native module for your platform as a runtime dependency in the usual way.

Binding the properties does not configure JPDFium. Application code has to apply the values when it loads the native libraries, renders, or builds redaction options.

## Optional image formats

Add `com.stirling:jpdfium-vips` and the matching `jpdfium-natives-vips-<platform>` module to read and write WebP, HEIC, AVIF, JXL, and JPEG 2000. Without them, JPDFium uses `javax.imageio` and supports whatever your JDK supports. See [images.md](images.md).

The vips native artifacts are published for Linux x64 and arm64, macOS x64 and arm64, and Windows x64 and arm64. FreeBSD x64 is produced by the Prebuild libvips workflow and joins the release matrix once its prebuild asset is pinned.

## Verifying the installation

Run the JVM with `--enable-native-access=ALL-UNNAMED` and open a PDF you know is readable:

```java
void verify(Path pdf) {
    try (var document = PdfDocument.open(pdf)) {
        System.out.println(document.pageCount() + " pages");
    }
}
```

If the native module resolved, this prints the page count. If it did not, the failure appears as `NativeNotFoundException`; see [troubleshooting.md](troubleshooting.md).

