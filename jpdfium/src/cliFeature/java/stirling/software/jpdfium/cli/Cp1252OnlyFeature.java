package stirling.software.jpdfium.cli;

import java.lang.reflect.Method;
import java.nio.charset.Charset;
import org.graalvm.nativeimage.hosted.Feature;

/**
 * Registers only Cp1252 (required by Windows NIO {@code sun.nio.fs.Util}) so the
 * Windows CLI native image can pass {@code -H:-AddAllCharsets} without bundling
 * every JDK charset table.
 */
public final class Cp1252OnlyFeature implements Feature {
    @Override
    public void beforeAnalysis(BeforeAnalysisAccess access) {
        try {
            Class<?> localization = Class.forName(
                    "com.oracle.svm.hosted.jdk.localization.LocalizationFeature");
            Method addCharset = localization.getMethod("addCharset", Charset.class);
            addCharset.invoke(null, Charset.forName("Cp1252"));
        } catch (ReflectiveOperationException e) {
            throw new IllegalStateException("Failed to register Cp1252 charset for Windows CLI", e);
        }
    }
}
