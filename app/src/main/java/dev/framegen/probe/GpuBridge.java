package dev.framegen.probe;

import android.content.Context;
import android.os.Build;

import java.io.File;

/**
 * JNI bridge for the native overlay present capture and the capture quality test.
 */
public final class GpuBridge {

    private static volatile boolean loaded = false;
    private static volatile boolean engineLoaded = false;

    public static synchronized void ensureLoaded(String libPath) {
        if (loaded) return;
        if (libPath != null && !libPath.isEmpty()) {
            System.load(libPath);
        } else {
            System.loadLibrary("vkbench");
        }
        loaded = true;
    }

    /** Loads libvkbench.so and libafg_engine.so from the native library directory (Shizuku process). */
    public static synchronized void ensureEngineLoaded(String libDir) {
        ensureLoaded(libDir + "/libvkbench.so");
        if (!engineLoaded) {
            System.load(libDir + "/libafg_engine.so");
            engineLoaded = true;
        }
    }

    // ---- afg-engine (Rust), Task 3: self-test mode 0 (AHB import) ----

    public static native long nativeEngineSelfTestInit();

    public static native int nativeEngineSelfTestImport(long ctx, android.hardware.HardwareBuffer hb,
            int[] vals, float[] rgb);

    public static native void nativeEngineSelfTestRelease(long ctx);

    public static native String nativeEngineLastError();

    // ---- afg-engine (Rust), Task 4: self-test mode 1 (chain quality) ----

    public static native long nativeEngineChainInit(int width, int height);

    public static native int nativeEngineChainRun(long ctx, android.hardware.HardwareBuffer a,
            android.hardware.HardwareBuffer b, android.hardware.HardwareBuffer c, int frames,
            int[] cost, float[] m);

    public static native void nativeEngineChainRelease(long ctx);

    // ---- afg-engine (Rust), Task 6/7: engine runtime ----

    public static native long nativeEngineStart(android.view.Surface surface, int seconds,
            long startStampNs);

    public static native int nativeEnginePushFrame(long ctx, android.hardware.HardwareBuffer hb,
            long stampNs, int seq);

    public static native void nativeEngineStop(long ctx);

    public static native String nativeEngineReport(long ctx);

    public static native void nativeEngineRelease(long ctx);

    /** Loads libvkbench.so into the app process (the probe loads it in the Shizuku process). */
    public static synchronized void ensureLoaded() {
        if (!loaded) {
            System.loadLibrary("vkbench");
            loaded = true;
        }
    }

    /** Prints what the Vulkan driver of this device offers. Loads libvulkan.so itself. */
    public static native String nativeVulkanReport();

    /** v43: runs the frame generation chains on the stock Vulkan driver, offscreen. */
    public static native String nativeComputeBench(int width, int height, int frames);

    /** M4: presents a moving test pattern for the given number of seconds. */
    public static native String nativeOverlayPresentLoop(android.view.Surface surface, int seconds);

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
