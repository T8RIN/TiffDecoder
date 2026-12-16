package org.beyka.tiffbitmapfactory;

import android.graphics.Bitmap;

public final class Tiff16 {
    static {
        System.loadLibrary("tiff");
        System.loadLibrary("tifffactory");
    }

    private Tiff16() {}

    public static native boolean decode(String path, int page, Bitmap output, int sampleSize,
                                        boolean applyOrientation, long memoryLimit);

    public static int compressionValue(CompressionScheme compression) {
        return compression.ordinal;
    }

    public static native boolean save(String path, Bitmap image, boolean append, int compression);

    public static native boolean copyPage(String source, int page, String path, boolean append,
                                         int compression, long memoryLimit);
}