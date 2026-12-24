package stirling.software.jpdfium.vips;

import stirling.software.jpdfium.internal.ImageCodecs;

public final class CodecDiscoveryProbe {

    private CodecDiscoveryProbe() {}

    public static void main(String[] args) {
        Thread.currentThread().setContextClassLoader(ClassLoader.getPlatformClassLoader());
        var codec = ImageCodecs.codec();
        System.out.println("codec=" + (codec == null ? "none" : codec.name()));
    }
}
