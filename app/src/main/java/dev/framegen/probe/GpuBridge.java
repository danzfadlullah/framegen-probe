package dev.framegen.probe;

import android.content.Context;
import android.os.Build;

import java.io.File;

/**
 * JNI bridge for the native overlay present capture and the capture quality test.
 */
public final class GpuBridge {

    private static volatile boolean loaded = false;

    public static synchronized void ensureLoaded(String libPath) {
        if (loaded) return;
        if (libPath != null && !libPath.isEmpty()) {
            System.load(libPath);
        } else {
            System.loadLibrary("vkbench");
        }
        loaded = true;
    }

    public static native long nativeQualityInit(int width, int height);
    public static native String nativeQualityReport(long ctx);
    public static native int nativeQualityRun(long ctx, android.hardware.HardwareBuffer a,
            android.hardware.HardwareBuffer b, android.hardware.HardwareBuffer c, int frames, int[] cost,
            float[] motion);
    public static native void nativeQualityRelease(long ctx);
    public static native String nativeQualityLastError();

    public static native long nativeAhbInit();
    public static native String nativeAhbReport(long ctx);
    public static native int nativeAhbImport(long ctx, android.hardware.HardwareBuffer hb, int[] vals,
            float[] rgb);
    public static native void nativeAhbRelease(long ctx);
    public static native String nativeAhbLastError();

    public static native String nativeOverlayPresentCapture(android.view.Surface surface, int seconds);

    private GpuBridge() {}
}
