plugins {
    `kotlin-dsl`
}

repositories {
    mavenCentral()
    gradlePluginPortal()
    google()
}

dependencies {
    implementation("com.diffplug.spotless:spotless-plugin-gradle:8.12.0")
    implementation("com.github.spotbugs.snom:spotbugs-gradle-plugin:6.0.27")
    implementation("net.ltgt.gradle:gradle-errorprone-plugin:5.1.1")
    implementation("de.thetaphi:forbiddenapis:3.11")
    // 0BSD; resolved from Maven Central so the repository contains no
    // executable build-time binaries. Published jars still declare the Maven
    // xz dependency for consumers.
    implementation("org.tukaani:xz:1.12")
}

dependencyLocking {
    lockAllConfigurations()
}

// Usage: ../gradlew resolveAndLockAll --write-locks
tasks.register("resolveAndLockAll") {
    notCompatibleWithConfigurationCache("Resolves every configuration at execution time")
    doFirst {
        require(gradle.startParameter.isWriteDependencyLocks) {
            "Run with --write-locks"
        }
    }
    doLast {
        configurations.filter { it.isCanBeResolved }.forEach { it.resolve() }
    }
}
