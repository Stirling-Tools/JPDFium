package stirling.software.jpdfium.vips;

import stirling.software.jpdfium.panama.NativeLoader;

import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;

public final class VipsAvailability {

    private static volatile State cached;

    private VipsAvailability() {}

    public static State probe() {
        State s = cached;
        if (s != null) return s;
        synchronized (VipsAvailability.class) {
            if (cached != null) return cached;
            cached = doProbe();
            return cached;
        }
    }

    public static boolean isAvailable() {
        return probe().available;
    }

    public static boolean isFormatAvailable(VipsFormat format) {
        State s = probe();
        if (!s.available) return false;
        return switch (format) {
            case HEIC, HEIF, AVIF -> s.heifsave;
            case JXL -> s.jxlsave;
            case WEBP -> s.webpsave;
            case PNG -> s.pngsave;
            case JPEG -> s.jpegsave;
            case TIFF -> s.tiffsave;
            case JPEG2000 -> s.jp2ksave;
        };
    }

    /**
     * Whether {@link VipsDecoder} can read the given format on this platform
     * (requires the corresponding libvips loader operation).
     */
    public static boolean isFormatDecodable(VipsFormat format) {
        State s = probe();
        if (!s.available) return false;
        return switch (format) {
            case HEIC, HEIF, AVIF -> s.heifload;
            case JXL -> s.jxlload;
            case WEBP -> s.webpload;
            case PNG -> s.pngload;
            case JPEG -> s.jpegload;
            case TIFF -> s.tiffload;
            case JPEG2000 -> s.jp2kload;
        };
    }

    public static void require(VipsFormat format) {
        State s = probe();
        if (!s.available) {
            throw new VipsUnavailableException(installMessage(s));
        }
        if (!isFormatAvailable(format)) {
            throw new VipsUnavailableException(
                    "libvips is available but operation '" + format.operation()
                    + "' is not available for format " + format
                    + ". Platform: " + s.platform + ". " + formatGuidance(format));
        }
    }

    private static State doProbe() {
        String platform = NativeLoader.detectPlatform();
        try {
            // Extract bundled libvips (if jpdfium-natives-vips-<platform> is on
            // the classpath) and point vips-ffm at it before Vips.init() runs.
            VipsNatives.configure();
            Class<?> vipsClass = Class.forName("app.photofox.vipsffm.Vips");
            vipsClass.getMethod("init").invoke(null);
            String version = "unknown";
            try {
                Object v = vipsClass.getMethod("version").invoke(null);
                if (v != null) version = v.toString();
            } catch (Exception _) {
                // Version method optional across libvips bindings
            }

            Method typeFind;
            try {
                typeFind = vipsClass.getMethod("typeFind", String.class, String.class);
            } catch (NoSuchMethodException _) {
                typeFind = null;
            }

            // Save ops (encoding)
            boolean heifsave = probeOperation(typeFind, "heifsave");
            boolean jxlsave = probeOperation(typeFind, "jxlsave");
            boolean webpsave = probeOperation(typeFind, "webpsave");
            boolean tiffsave = probeOperation(typeFind, "tiffsave");
            boolean jp2ksave = probeOperation(typeFind, "jp2ksave");

            // Load ops (decoding)
            boolean heifload = probeOperation(typeFind, "heifload");
            boolean jxlload = probeOperation(typeFind, "jxlload");
            boolean webpload = probeOperation(typeFind, "webpload");
            boolean pngload = probeOperation(typeFind, "pngload");
            boolean jpegload = probeOperation(typeFind, "jpegload");
            boolean tiffload = probeOperation(typeFind, "tiffload");
            boolean jp2kload = probeOperation(typeFind, "jp2kload");

            return new State(true, platform, version,
                    heifsave, jxlsave, webpsave, true, true, tiffsave, jp2ksave,
                    heifload, jxlload, webpload, pngload, jpegload, tiffload, jp2kload,
                    null);
        } catch (Throwable t) {
            Throwable root = unwrap(t);
            return new State(false, platform, null,
                    false, false, false, false, false, false, false,
                    false, false, false, false, false, false, false,
                    root);
        }
    }

    private static boolean probeOperation(Method typeFind, String name) {
        if (typeFind == null) return true;
        try {
            Object found = typeFind.invoke(null, "VipsOperation", name);
            if (found instanceof Boolean b) return b;
            if (found instanceof Long l) return l != 0;
            return found != null;
        } catch (Throwable t) {
            return false;
        }
    }

    private static Throwable unwrap(Throwable t) {
        while (t.getCause() != null
                && (t instanceof InvocationTargetException)) {
            t = t.getCause();
        }
        return t;
    }

    static String installMessage(State s) {
        String msg = "libvips not available on " + s.platform;
        if (s.error != null) msg += ": " + s.error.getMessage();
        msg += ". Install: " + installGuidance(s.platform);
        return msg;
    }

    static String installGuidance(String platform) {
        if (platform.contains("darwin")) return "brew install vips";
        if (platform.contains("linux")) return "apt install libvips-dev  or  dnf install vips-devel";
        if (platform.contains("freebsd")) return "pkg install vips";
        if (platform.contains("windows")) return "download libvips Windows binaries from https://github.com/libvips/build-win64-mxe/releases";
        return "install libvips (https://www.libvips.org/install.html)";
    }

    static String formatGuidance(VipsFormat format) {
        return switch (format) {
            case HEIC, HEIF, AVIF -> "requires libheif with x265 (HEIC) or aom/rav1e (AVIF)";
            case JXL -> "requires libjxl";
            case WEBP -> "requires libwebp";
            case TIFF -> "requires libtiff";
            case JPEG2000 -> "requires libvips with openjpeg (JPEG 2000) support";
            default -> "requires libvips with " + format.operation() + " support";
        };
    }

    public record State(
            boolean available,
            String platform,
            String version,
            boolean heifsave,
            boolean jxlsave,
            boolean webpsave,
            boolean pngsave,
            boolean jpegsave,
            boolean tiffsave,
            boolean jp2ksave,
            boolean heifload,
            boolean jxlload,
            boolean webpload,
            boolean pngload,
            boolean jpegload,
            boolean tiffload,
            boolean jp2kload,
            Throwable error) {}
}
