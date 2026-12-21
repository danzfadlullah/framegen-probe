package dev.framegen.probe;

import android.hardware.HardwareBuffer;
import android.view.Surface;

/**
 * JNI bridge to libprobe.so. v45: the Vulkan side only. The EGL/GLES import and the presentation
 * pipeline of v1 to v44 is gone, so no drawing call is left here.
 */
public final class GpuBridge {
    private static boolean loaded;

    private GpuBridge() {}

    /** Loads the native library from an absolute path (the Shizuku process has no app class path). */
    public static synchronized void ensureLoaded(String path) {
        if (!loaded) {
            System.load(path);
            loaded = true;
        }
    }

    /** Loads libprobe.so into the app process (the probe loads it in the Shizuku process). */
    public static synchronized void ensureLoaded() {
        if (!loaded) {
            System.loadLibrary("probe");
            loaded = true;
        }
    }

    /**
     * Prints what the Vulkan driver of this device offers. It loads libvulkan.so itself, so no
     * Shizuku and no GPU context are needed. The report names every extension the frame generation
     * path needs, in particular VK_EXT_robustness2.
     */
    public static native String nativeVulkanReport();

    /**
     * v43: runs the frame generation chains on the stock Vulkan driver, offscreen, and returns a text
     * report. Three chains, each pass alone and the whole chain in one submit, 200 frames per shape,
     * p50/p95/p99, and each chain twice. It also compares FP16 frames with 8-bit frames.
     */
    public static native String nativeComputeBench(int width, int height, int frames);

    /** v41: creates a Vulkan device for the capture buffer import. Returns 0 when that fails. */
    public static native long nativeAhbInit();

    /** v41: device name and whether the device has the AHB import extension. */
    public static native String nativeAhbReport(long handle);

    /**
     * v42: imports one capture buffer as a VkImage, samples four points before and after a CPU
     * lock, then reads the same four points on the CPU. out[0] import us, out[1] first sample us,
     * out[2] CPU lock wait us, out[3] second sample us, out[7] AHB format, out[8] lock result,
     * out[9..10] width and height, out[11] layers, out[12] VkFormat. rgb[0..15] GPU points before
     * the lock, rgb[16..31] after the lock, rgb[32..47] on the CPU. Returns 0 on ok.
     */
    public static native int nativeAhbImport(long handle, HardwareBuffer buffer, int[] out,
                                             float[] rgb);

    /** v41: the message of the last import failure. */
    public static native String nativeAhbLastError();

    /** v46: creates the device for the quality test; capture in, 720x1600 out. Returns 0 on fail. */
    public static native long nativeQualityInit(int fullW, int fullH);

    /** v46: device name and whether the capture import works. */
    public static native String nativeQualityReport(long handle);

    /**
     * v46: imports three consecutive captures A, B, C, builds the middle frame from A and C at
     * t = 0.5 with each chain, and compares every result with B. mae[0] is the scene motion
     * (mean |C-A|), mae[1..4] are the errors of the four chains. cost[0..7] are their p50 and p95
     * in microseconds. Returns the number of timed frames, or a negative error.
     */
    public static native int nativeQualityRun(long handle, HardwareBuffer a, HardwareBuffer b,
                                              HardwareBuffer c, int frames, int[] cost,
                                              float[] mae);

    /** v46: the message of the last quality failure. */
    public static native String nativeQualityLastError();

    /** v46: destroys the device made by nativeQualityInit. */
    public static native void nativeQualityRelease(long handle);

    /** v41: destroys the device made by nativeAhbInit. */
    public static native void nativeAhbRelease(long handle);

    /** M4: presents one generated frame to the given Surface. Returns a status string. */
    public static native String nativeOverlayPresentOnce(Surface surface);

    /** M4: presents a moving test pattern for the given number of seconds. Returns a status string. */
    public static native String nativeOverlayPresentLoop(Surface surface, int seconds);

    /** M4: presents captured frames for the given number of seconds. Returns a status string. */
    public static native String nativeOverlayPresentCapture(Surface surface, int seconds);
}
