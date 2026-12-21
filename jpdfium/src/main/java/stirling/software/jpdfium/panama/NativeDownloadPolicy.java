package stirling.software.jpdfium.panama;

/**
 * Build-time toggle allowing standalone CLI native images (which embed their
 * own platform library) to omit {@link NativeDownloader} and its HTTP/TLS
 * closure without changing library consumer behavior.
 */
final class NativeDownloadPolicy {
    static final boolean DISABLED = Boolean.getBoolean("jpdfium.native.download.disabled");

    private NativeDownloadPolicy() {}
}
