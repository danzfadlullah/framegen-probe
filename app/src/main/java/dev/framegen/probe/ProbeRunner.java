package dev.framegen.probe;

import android.hardware.HardwareBuffer;
import android.os.Build;
import android.os.Process;

import java.lang.reflect.Constructor;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;

/**
 * Runs inside the Shizuku user-service process. It asks WindowManager/SurfaceFlinger for display
 * captures by reflection (hidden APIs), checks that each result carries an
 * android.hardware.HardwareBuffer, and imports that buffer into Vulkan.
 *
 * v45 keeps one test only: the capture buffer import. The probe and presentation pipeline of
 * v9 to v32 is gone, with its AIDL entry points, its EGL/GLES code and its pattern view.
 */
public final class ProbeRunner {

    public static final String CODE_TAG = "v62";

    /** Cached capture route for the overlay present path. */
    private static Candidate captureRoute;

    // ---------------------------------------------------------------- engine (v62)

    /** Engine host pointer (Rust); 0 = not running. */
    private static volatile long engineCtx = 0;
    private static volatile Thread captureThread;
    private static volatile boolean captureRunning = false;

    /**
     * Start the frame generation engine: Rust host + swapchain on the overlay
     * surface, then a paced capture thread in this process. Non-blocking; poll
     * {@link #engineReport()} until done/failed.
     */
    public static synchronized String startEngine(android.content.Context context,
            android.view.Surface surface, int seconds, String libPath) {
        if (engineCtx != 0) return "engine already running\n";
        String libDir = libPath == null ? null : libPath.substring(0, libPath.lastIndexOf('/'));
        try {
            GpuBridge.ensureEngineLoaded(libDir);
        } catch (Throwable t) {
            return "engine library load failed: " + describe(t) + "\n";
        }
        // Jangkar clock: stamp Java tepat sebelum JNI; engine memetakan stamp
        // capture ke domain Rust lewat jangkar ini (latensi capture->present).
        long j0 = System.nanoTime();
        long ctx = GpuBridge.nativeEngineStart(surface, seconds, j0);
        if (ctx == 0) {
            return "engine start failed: " + GpuBridge.nativeEngineLastError() + "\n";
        }
        // Refresh for pacing: the engine needs ~refresh/2 captures per second.
        int refreshHz = 60;
        try {
            android.hardware.display.DisplayManager dm = (android.hardware.display.DisplayManager)
                    context.getSystemService(android.content.Context.DISPLAY_SERVICE);
            if (dm != null) {
                android.view.Display d = dm.getDisplay(android.view.Display.DEFAULT_DISPLAY);
                if (d != null && d.getRefreshRate() > 0) refreshHz = Math.round(d.getRefreshRate());
            }
        } catch (Throwable ignored) {
            // 60 Hz default; the engine measures the present period itself.
        }
        engineCtx = ctx;
        captureRunning = true;
        final int refreshFinal = refreshHz;
        captureThread = new Thread(() -> captureLoop(ctx, refreshFinal), "capture-engine");
        captureThread.start();
        return "engine started (" + seconds + "s, target ~" + (refreshHz / 2) + " captures/s)\n";
    }

    /** Paced capture loop: ~refresh/2 captures per second, token pacing (v25/v29). */
    private static void captureLoop(long ctx, int refreshHz) {
        long intervalNs = 2_000_000_000L / Math.max(1, refreshHz);
        long seq = 0;
        long next = System.nanoTime();
        while (captureRunning) {
            long now = System.nanoTime();
            if (now < next) {
                try {
                    Thread.sleep((next - now) / 1_000_000L, (int) ((next - now) % 1_000_000L));
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    break;
                }
                if (!captureRunning) break;
            }
            long stamp = System.nanoTime();
            HardwareBuffer hb = null;
            try {
                hb = captureOne();
                int rc = GpuBridge.nativeEnginePushFrame(ctx, hb, stamp, (int) seq);
                if (rc != 0) {
                    // Engine not running (or error): stop pushing; report explains.
                    break;
                }
            } catch (Throwable t) {
                // Capture failed: continue to the next token; the gap shows in the report.
            } finally {
                closeQuietly(hb);
            }
            seq++;
            next += intervalNs;
            long after = System.nanoTime();
            if (after > next + intervalNs) {
                // Overran a whole token: reset the schedule, never burst (v25).
                next = after;
            }
        }
    }

    /** Stop: capture thread first, then the engine drains (spec stop sequence). */
    public static synchronized String stopEngine() {
        captureRunning = false;
        Thread t = captureThread;
        if (t != null) {
            try {
                t.join(500);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
            captureThread = null;
        }
        long ctx = engineCtx;
        if (ctx != 0) {
            GpuBridge.nativeEngineStop(ctx);
        }
        return "stop requested\n";
    }

    /**
     * Engine report; first line starts with running/done/failed. On a final
     * report the host is released (thread already stopped).
     */
    public static synchronized String engineReport() {
        long ctx = engineCtx;
        if (ctx == 0) return "failed: engine not running\n";
        String body = GpuBridge.nativeEngineReport(ctx);
        if (body == null) return "failed: report null\n";
        if (body.startsWith("done") || body.startsWith("failed")) {
            GpuBridge.nativeEngineRelease(ctx);
            engineCtx = 0;
        }
        StringBuilder out = new StringBuilder(body.length() + 256);
        out.append("FrameGenProbe ").append(CODE_TAG).append(" — engine\n");
        out.append("Device: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
                .append(", Android ").append(Build.VERSION.RELEASE)
                .append(" (SDK ").append(Build.VERSION.SDK_INT).append(")\n");
        int uid = Process.myUid();
        out.append("Probe process uid: ").append(uid)
                .append(uid == 2000 ? " (shell)" : uid == 0 ? " (root)" : "").append('\n');
        if (captureRoute != null) out.append("Route: ").append(captureRoute.name).append('\n');
        out.append(body);
        return out.toString();
    }

    /** Returns one captured frame. Used by the overlay present path. */
    public static synchronized HardwareBuffer captureOne() throws Exception {
        if (captureRoute == null) {
            List<String> notes = new ArrayList<>();
            captureRoute = pickRoute(notes);
            if (captureRoute == null) throw new IllegalStateException("No capture route worked.");
        }
        return captureRoute.capture();
    }

    /**
     * v45: size of the capture relative to the display. SurfaceFlinger composes into a smaller
     * target, so the capture buffer stays small.
     */
    private static final float CAPTURE_SCALE = 0.5f;

    private ProbeRunner() {}

    // ------------------------------------------------------------------ capture routes

    private abstract static class Candidate {
        final String name;

        Candidate(String name) {
            this.name = name;
        }

        abstract HardwareBuffer capture() throws Exception;

        String shotClass() {
            return "";
        }
    }

    /** Route 1: WindowManagerService.captureDisplay(CaptureArgs, ScreenCaptureListener). */
    private static final class WmsCandidate extends Candidate {
        private final Class<?> scClass;
        private final Class<?> argsClass;
        private final Class<?> listenerClass;
        private final Class<?> builderClass;
        private final Object wms;
        private final Method entry;
        private String lastShot = "";

        WmsCandidate() throws Exception {
            super("WindowManagerService.captureDisplay(CaptureArgs, ScreenCaptureListener)");
            scClass = Class.forName("android.window.ScreenCapture");
            argsClass = Class.forName("android.window.ScreenCapture$CaptureArgs");
            listenerClass = Class.forName("android.window.ScreenCapture$ScreenCaptureListener");
            builderClass = Class.forName("android.window.ScreenCapture$CaptureArgs$Builder");
            wms = invokeStatic(Class.forName("android.view.WindowManagerGlobal"),
                    "getWindowManagerService");
            if (wms == null) throw new IllegalStateException("WindowManagerService is not reachable");

            Method found = null;
            for (Method m : wms.getClass().getMethods()) {
                if (!m.getName().equals("captureDisplay")) continue;
                Class<?>[] p = m.getParameterTypes();
                if (p.length < 2 || p.length > 3) continue;
                boolean fits = true;
                for (Class<?> c : p) {
                    if (c != int.class && !c.isAssignableFrom(argsClass)
                            && !c.isAssignableFrom(listenerClass)) {
                        fits = false;
                        break;
                    }
                }
                if (fits) {
                    found = m;
                    break;
                }
            }
            if (found == null) {
                throw new NoSuchMethodException(
                        "no captureDisplay(CaptureArgs, listener) on " + wms.getClass().getName());
            }
            entry = found;
        }

        private void captureWithListener(Object listener) throws Exception {
            Object builder = newInstance(builderClass);
            tryCall(builder, "setCaptureSecureLayers", false);
            if (CAPTURE_SCALE < 0.999f) tryCall(builder, "setFrameScale", CAPTURE_SCALE);
            Object args = invoke(builder, "build");
            Object[] inv = entry.getParameterCount() == 3
                    ? new Object[]{0, args, listener}
                    : new Object[]{args, listener};
            invokeMethod(entry, wms, inv);
        }

        @Override
        HardwareBuffer capture() throws Exception {
            Object listener = invokeStatic(scClass, "createSyncCaptureListener");
            if (listener == null) {
                throw new IllegalStateException("createSyncCaptureListener returned null");
            }
            captureWithListener(listener);
            Object shot = invoke(listener, "getBuffer");
            if (shot == null) throw new IllegalStateException("capture returned no frame");
            lastShot = shot.getClass().getName();
            Object hb = invoke(shot, "getHardwareBuffer");
            if (hb instanceof HardwareBuffer) return (HardwareBuffer) hb;
            throw new IllegalStateException("getHardwareBuffer returned "
                    + (hb == null ? "null" : hb.getClass().getName()));
        }

        @Override
        String shotClass() {
            return lastShot;
        }
    }

    /** Route 2: static ScreenCapture.captureDisplay(DisplayCaptureArgs). */
    private static final class StaticCandidate extends Candidate {
        private final Class<?> scClass;
        private final Method entry;
        private final Constructor<?> builderCtor;
        private final Object displayToken;
        private String lastShot = "";

        StaticCandidate() throws Exception {
            super("ScreenCapture.captureDisplay(DisplayCaptureArgs)");
            scClass = Class.forName("android.window.ScreenCapture");
            Class<?> argsClass = Class.forName("android.window.ScreenCapture$DisplayCaptureArgs");
            entry = scClass.getMethod("captureDisplay", argsClass);

            // v45: this call is gone on Android 16, so the route may fail here. The report keeps
            // the message, and route 1 above stays the one that works.
            Object token = invokeStatic(Class.forName("android.view.SurfaceControl"),
                    "getInternalDisplayToken");
            if (token == null) throw new IllegalStateException("no internal display token");
            displayToken = token;

            Class<?> builderClass =
                    Class.forName("android.window.ScreenCapture$DisplayCaptureArgs$Builder");
            Constructor<?> ctor = null;
            for (Constructor<?> c : builderClass.getConstructors()) {
                if (c.getParameterCount() == 1 && c.getParameterTypes()[0].isInstance(token)) {
                    ctor = c;
                    break;
                }
            }
            if (ctor == null) {
                throw new NoSuchMethodException("no DisplayCaptureArgs.Builder(IBinder)");
            }
            builderCtor = ctor;
        }

        @Override
        HardwareBuffer capture() throws Exception {
            Object builder = builderCtor.newInstance(displayToken);
            tryCall(builder, "setCaptureSecureLayers", false);
            Object args = invoke(builder, "build");
            Object shot = invokeMethod(entry, null, args);
            if (shot == null) throw new IllegalStateException("capture returned no frame");
            lastShot = shot.getClass().getName();
            Object hb = invoke(shot, "getHardwareBuffer");
            if (hb instanceof HardwareBuffer) return (HardwareBuffer) hb;
            throw new IllegalStateException("getHardwareBuffer returned "
                    + (hb == null ? "null" : hb.getClass().getName()));
        }

        @Override
        String shotClass() {
            return lastShot;
        }
    }

    /** Picks the first capture route that gives a frame, and records why the others failed. */
    private static Candidate pickRoute(List<String> notes) {
        List<Candidate> candidates = new ArrayList<>();
        try {
            candidates.add(new WmsCandidate());
        } catch (Throwable t) {
            notes.add("WMS route: " + describe(t));
        }
        try {
            candidates.add(new StaticCandidate());
        } catch (Throwable t) {
            notes.add("ScreenCapture static route: " + describe(t));
        }
        for (Candidate c : candidates) {
            HardwareBuffer probe = null;
            try {
                probe = c.capture();
                return c;
            } catch (Throwable t) {
                notes.add(c.name + ": " + describe(t));
            } finally {
                closeQuietly(probe);
            }
        }
        return null;
    }

    // ------------------------------------------------------------------ quality (v46)

    /**
     * v46: takes three real captures A, B, C in a row. Each chain builds the middle frame from A and
     * C at t = 0.5, and the result is compared with B, the frame that really sat between them. A
     * plain cross-fade is the reference. The chain is timed at the real sizes: capture 360x800 in,
     * frame 720x1600 out.
     */
    public static String runQualityTest(int triples, int frames, String libPath) {
        StringBuilder out = new StringBuilder(2048);
        out.append("FrameGenProbe ").append(CODE_TAG).append(" — quality of the middle frame\n");
        out.append("Device: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
                .append(", Android ").append(Build.VERSION.RELEASE)
                .append(" (SDK ").append(Build.VERSION.SDK_INT).append(")\n");
        int uid = Process.myUid();
        out.append("Probe process uid: ").append(uid)
                .append(uid == 2000 ? " (shell)" : uid == 0 ? " (root)" : "").append('\n');

        List<String> notes = new ArrayList<>();
        Candidate route = pickRoute(notes);
        for (String n : notes) out.append("Route: ").append(n).append('\n');
        if (route == null) return out.append("No capture route worked.\n").toString();
        out.append("Route: ").append(route.name).append('\n');

        long ctx = 0;
        try {
            GpuBridge.ensureLoaded(libPath);
            ctx = GpuBridge.nativeQualityInit(720, 1600);
        } catch (Throwable t) {
            return out.append("Vulkan setup failed: ").append(describe(t)).append('\n').toString();
        }
        if (ctx == 0) {
            return out.append("Vulkan setup failed: ")
                    .append(GpuBridge.nativeQualityLastError()).append('\n').toString();
        }

        String[] labels = {
                "cross-fade only (no search)",
                "cheap pyramid (49 + 9 taps)",
                "coarse 1px + refine block (49 + 81 taps)",
                "one level 1/4 r1 (81 taps)",
                "full pyramid (441 + 81 taps)",
        };
        int n = Math.max(1, Math.min(30, triples));
        int[] cost = new int[20];
        // v47: the timed numbers come from the first group only. Later groups run no timing and
        // wrote zeros over the same array, which made every cost line read 0.00 ms.
        int[] firstCost = new int[20];
        float[] m = new float[7];
        double[] err = new double[5];
        double motion = 0, tSum = 0, tMin = 1, tMax = 0;
        int ok = 0, failed = 0, timed = 0;
        String lastError = "";
        try {
            out.append(GpuBridge.nativeQualityReport(ctx));
            for (int i = 0; i < n; i++) {
                HardwareBuffer a = null, b = null, c = null;
                try {
                    a = route.capture();
                    b = route.capture();
                    c = route.capture();
                    int rc = GpuBridge.nativeQualityRun(ctx, a, b, c,
                            i == 0 ? Math.max(1, frames) : 0, cost, m);
                    if (rc < 0) {
                        failed++;
                        lastError = "rc " + rc + ": " + GpuBridge.nativeQualityLastError();
                        continue;
                    }
                    if (i == 0) {
                        timed = rc;
                        System.arraycopy(cost, 0, firstCost, 0, 20);
                    }
                    motion += m[0];
                    tSum += m[6];
                    tMin = Math.min(tMin, m[6]);
                    tMax = Math.max(tMax, m[6]);
                    for (int k = 0; k < 5; k++) err[k] += m[k + 1];
                    ok++;
                } catch (Throwable t) {
                    failed++;
                    lastError = describe(t);
                } finally {
                    closeQuietly(a);
                    closeQuietly(b);
                    closeQuietly(c);
                }
            }
        } finally {
            try {
                GpuBridge.nativeQualityRelease(ctx);
            } catch (Throwable ignored) {
            }
        }

        out.append(String.format(Locale.US,
                "groups: %d done of %d tried, %d failed; capture in, 720x1600 out%n",
                ok, n, failed));
        if (!lastError.isEmpty()) out.append("last error: ").append(lastError).append('\n');
        if (ok == 0) return out.append("No group of three frames ran.\n").toString();

        motion /= ok;
        out.append(String.format(Locale.US, "scene motion (mean |C-A|): %.4f%n", motion));
        if (motion < 0.005) {
            out.append("  the scene hardly moved, so these errors say little. Run again with a\n" +
                    "  moving video on screen.\n");
        }
        out.append(String.format(Locale.US,
                "middle frame position t: mean %.2f (%.2f..%.2f), 0.50 is halfway%n",
                tSum / ok, tMin, tMax));
        out.append("mean |generated - real middle|, lower is better; + means more error:\n");
        int best = 1;
        for (int k = 0; k < 5; k++) {
            err[k] /= ok;
            // v48: the number is the error against the cross-fade, so a plus sign means worse.
            double vsFade = err[0] > 0 ? (err[k] / err[0] - 1.0) * 100.0 : 0;
            out.append(String.format(Locale.US, "  %-34s %.4f  (%+.0f%% vs cross-fade)%n",
                    labels[k], err[k], k == 0 ? 0.0 : vsFade));
            if (k > 0 && err[k] < err[best]) best = k;
        }
        if (timed > 0) {
            out.append(String.format(Locale.US, "cost of one chain, %d timed frames:%n", timed));
            for (int k = 0; k < 5; k++) {
                out.append(String.format(Locale.US, "  %-34s wall p50 %.2f p95 %.2f | gpu p50 %.2f p95 %.2f ms%n",
                        labels[k],
                        firstCost[k * 4] / 1000.0, firstCost[k * 4 + 1] / 1000.0,
                        firstCost[k * 4 + 2] / 1000.0, firstCost[k * 4 + 3] / 1000.0));
            }
        }

        out.append("VERDICT\n");
        if (err[best] < err[0] * 0.9) {
            out.append("  The search helps: ").append(labels[best])
                    .append(" beats the cross-fade by more than 10%.\n");
        } else if (err[best] < err[0]) {
            out.append("  The search helps only a little: best is ").append(labels[best]).append('\n');
        } else {
            out.append("  No chain beats the cross-fade on this scene.\n");
        }
        return out.toString();
    }

    // ------------------------------------------------------------------ the one test

    /**
     * Captures frames through Shizuku, imports each one into a VkImage through
     * VK_ANDROID_external_memory_android_hardware_buffer, samples four points on the GPU before and
     * after a CPU lock, and reads the same points on the CPU. A match means the GPU saw the capture.
     */
    public static String runAhbTest(int captures, String libPath) {
        StringBuilder out = new StringBuilder(2048);
        out.append("FrameGenProbe ").append(CODE_TAG).append(" — capture buffer into Vulkan\n");
        out.append("Device: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
                .append(", Android ").append(Build.VERSION.RELEASE)
                .append(" (SDK ").append(Build.VERSION.SDK_INT).append(")\n");
        int uid = Process.myUid();
        out.append("Probe process uid: ").append(uid)
                .append(uid == 2000 ? " (shell)" : uid == 0 ? " (root)" : "").append('\n');

        List<Candidate> candidates = new ArrayList<>();
        List<String> resolveErrors = new ArrayList<>();
        try {
            candidates.add(new WmsCandidate());
        } catch (Throwable t) {
            resolveErrors.add("WMS route: " + describe(t));
        }
        try {
            candidates.add(new StaticCandidate());
        } catch (Throwable t) {
            resolveErrors.add("ScreenCapture static route: " + describe(t));
        }

        Candidate route = null;
        for (Candidate c : candidates) {
            HardwareBuffer probe = null;
            try {
                probe = c.capture();
                route = c;
                break;
            } catch (Throwable t) {
                resolveErrors.add(c.name + ": " + describe(t));
            } finally {
                closeQuietly(probe);
            }
        }
        for (String e : resolveErrors) out.append("Route: ").append(e).append('\n');
        if (route == null) return out.append("No capture route worked.\n").toString();
        out.append("Route: ").append(route.name).append(" / ").append(route.shotClass())
                .append('\n');

        long ctx = 0;
        try {
            GpuBridge.ensureLoaded(libPath);
            ctx = GpuBridge.nativeAhbInit();
        } catch (Throwable t) {
            return out.append("Vulkan setup failed: ").append(describe(t)).append('\n').toString();
        }
        if (ctx == 0) {
            return out.append("Vulkan setup failed: cannot create the device\n").toString();
        }

        List<Long> importUs = new ArrayList<>();
        List<Long> sampleUs = new ArrayList<>();
        List<Long> lockUs = new ArrayList<>();
        int ok = 0, failed = 0, earlyFrames = 0, lateFrames = 0;
        String lastError = "";
        int[] vals = new int[16];
        float[] rgb = new float[64];
        try {
            out.append(GpuBridge.nativeAhbReport(ctx));
            int n = Math.max(1, Math.min(60, captures));
            for (int i = 0; i < n; i++) {
                HardwareBuffer hb = null;
                try {
                    hb = route.capture();
                    int rc = GpuBridge.nativeAhbImport(ctx, hb, vals, rgb);
                    if (rc != 0) {
                        failed++;
                        lastError = "VkResult " + rc + ": " + GpuBridge.nativeAhbLastError();
                        continue;
                    }
                    ok++;
                    importUs.add((long) vals[0]);
                    lockUs.add((long) vals[2]);
                    sampleUs.add((long) vals[3]);
                    int early = 0, late = 0;
                    for (int p = 0; p < 4; p++) {
                        if (samePixel(rgb, p, 0)) early++;
                        if (samePixel(rgb, p, 16)) late++;
                    }
                    if (early == 4) earlyFrames++;
                    if (late == 4) lateFrames++;
                    if (ok == 1) {
                        out.append(String.format(Locale.US,
                                "buffer: %d x %d, stride %d, layers %d, AHB format 0x%x, VkFormat %d, CPU lock %d%n",
                                vals[9], vals[10], vals[13], vals[11], vals[7], vals[12], vals[8]));
                        out.append("points, before the lock: ").append(points(rgb, 0)).append('\n');
                        out.append("points, after the lock:  ").append(points(rgb, 16)).append('\n');
                        out.append("points, read on the CPU (whole buffer, stride): ").append(points(rgb, 32)).append('\n');
                        out.append("points, read on the CPU (1x1 rect lock):     ").append(points(rgb, 48)).append('\n');
                        out.append("CPU lock rect: ").append(vals[14] == 1
                                ? "honoured (four different pointers)"
                                : vals[14] == 2 ? "ignored (all four locks gave the same pointer)"
                                : "unknown").append('\n');
                    }
                } catch (Throwable t) {
                    failed++;
                    lastError = describe(t);
                } finally {
                    closeQuietly(hb);
                }
            }
        } finally {
            try {
                GpuBridge.nativeAhbRelease(ctx);
            } catch (Throwable ignored) {
            }
        }

        out.append(String.format(Locale.US, "frames: %d tried, %d imported, %d failed%n",
                ok + failed, ok, failed));
        if (!lastError.isEmpty()) out.append("last error: ").append(lastError).append('\n');
        if (ok > 0) {
            out.append(String.format(Locale.US,
                    "import: p50 %.2f ms, p95 %.2f ms, min %.2f ms%n",
                    pct(importUs, 0.50) / 1000.0, pct(importUs, 0.95) / 1000.0,
                    pct(importUs, 0.0) / 1000.0));
            out.append(String.format(Locale.US,
                    "CPU lock wait: p50 %.2f ms, p95 %.2f ms%n",
                    pct(lockUs, 0.50) / 1000.0, pct(lockUs, 0.95) / 1000.0));
            out.append(String.format(Locale.US,
                    "sample and read back: p50 %.2f ms, p95 %.2f ms%n",
                    pct(sampleUs, 0.50) / 1000.0, pct(sampleUs, 0.95) / 1000.0));
            out.append(String.format(Locale.US,
                    "pixel check before the lock: %d of %d frames match on all 4 points%n",
                    earlyFrames, ok));
            out.append(String.format(Locale.US,
                    "pixel check after the lock:  %d of %d frames match on all 4 points%n",
                    lateFrames, ok));
            if (lateFrames == ok) {
                out.append(earlyFrames == ok
                        ? "AHB import: PASS (the GPU reads the buffer at once)\n"
                        : "AHB import: PASS (the GPU needs the CPU lock first)\n");
            } else {
                out.append("AHB import: FAIL\n");
            }
        }
        return out.toString();
    }

    /** True when GPU point p at rgb[offset + 4p] equals CPU point p at rgb[32 + 4p]. */
    private static boolean samePixel(float[] rgb, int p, int offset) {
        for (int c = 0; c < 3; c++) {
            if (Math.abs(rgb[offset + p * 4 + c] - rgb[32 + p * 4 + c]) >= 0.02f) return false;
        }
        return true;
    }

    /** Four points as one line: "(0.25,0.25) r g b" each. */
    private static String points(float[] rgb, int offset) {
        String[] where = {"(0.25,0.25)", "(0.75,0.25)", "(0.25,0.75)", "(0.75,0.75)"};
        StringBuilder b = new StringBuilder();
        for (int p = 0; p < 4; p++) {
            if (p > 0) b.append(", ");
            b.append(where[p]).append(' ').append(String.format(Locale.US, "%.3f %.3f %.3f",
                    rgb[offset + p * 4], rgb[offset + p * 4 + 1], rgb[offset + p * 4 + 2]));
        }
        return b.toString();
    }

    /** Runs the capture-driven overlay present loop in the Shizuku process. */
    public static String runOverlayPresentCapture(android.view.Surface surface, int seconds, String libPath) {
        StringBuilder out = new StringBuilder(256);
        try {
            GpuBridge.ensureLoaded(libPath);
        } catch (Throwable t) {
            return "Vulkan setup failed: " + describe(t);
        }
        try {
            return GpuBridge.nativeOverlayPresentCapture(surface, seconds);
        } catch (Throwable t) {
            return "Overlay present capture failed: " + describe(t);
        }
    }

    /**
     * v62: engine self-test through libafg_engine.so (Rust). mode 0 = AHB import
     * into Vulkan, mirror of runAhbTest: 4-point GPU sampling before and after the
     * CPU lock plus the stride CPU read. The report format follows runAhbTest so the
     * numbers compare directly with the C++ path.
     */
    public static String runEngineSelfTest(int mode, int count, String libPath) {
        StringBuilder out = new StringBuilder(2048);
        out.append("FrameGenProbe ").append(CODE_TAG).append(" — engine self-test mode ").append(mode).append('\n');
        out.append("Device: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
                .append(", Android ").append(Build.VERSION.RELEASE)
                .append(" (SDK ").append(Build.VERSION.SDK_INT).append(")\n");
        int uid = Process.myUid();
        out.append("Probe process uid: ").append(uid)
                .append(uid == 2000 ? " (shell)" : uid == 0 ? " (root)" : "").append('\n');

        if (mode != 0 && mode != 1) {
            return out.append("unknown mode (0 = AHB import, 1 = chain quality).\n").toString();
        }

        List<String> notes = new ArrayList<>();
        Candidate route = pickRoute(notes);
        for (String n : notes) out.append("Route: ").append(n).append('\n');
        if (route == null) return out.append("No capture route worked.\n").toString();
        out.append("Route: ").append(route.name).append(" / ").append(route.shotClass()).append('\n');

        String libDir = libPath == null ? null : libPath.substring(0, libPath.lastIndexOf('/'));
        try {
            GpuBridge.ensureEngineLoaded(libDir);
        } catch (Throwable t) {
            return out.append("engine library load failed: ").append(describe(t)).append('\n').toString();
        }

        if (mode == 1) {
            return runEngineChainSelfTest(out, count, route);
        }

        long ctx = GpuBridge.nativeEngineSelfTestInit();
        if (ctx == 0) {
            return out.append("engine self-test init failed: ")
                    .append(GpuBridge.nativeEngineLastError()).append('\n').toString();
        }

        List<Long> importUs = new ArrayList<>();
        int ok = 0, failed = 0, earlyFrames = 0, lateFrames = 0;
        String lastError = "";
        int[] vals = new int[16];
        float[] rgb = new float[64];
        try {
            int n = Math.max(1, Math.min(60, count));
            for (int i = 0; i < n; i++) {
                HardwareBuffer hb = null;
                try {
                    hb = route.capture();
                    int rc = GpuBridge.nativeEngineSelfTestImport(ctx, hb, vals, rgb);
                    if (rc != 0) {
                        failed++;
                        lastError = "rc " + rc + ": " + GpuBridge.nativeEngineLastError();
                        continue;
                    }
                    ok++;
                    importUs.add((long) vals[0]);
                    int early = 0, late = 0;
                    for (int p = 0; p < 4; p++) {
                        if (samePixel(rgb, p, 0)) early++;
                        if (samePixel(rgb, p, 16)) late++;
                    }
                    if (early == 4) earlyFrames++;
                    if (late == 4) lateFrames++;
                    if (ok == 1) {
                        out.append(String.format(Locale.US,
                                "buffer: %d x %d, stride %d, layers %d, AHB format 0x%x, VkFormat %d, CPU lock %d%n",
                                vals[9], vals[10], vals[13], vals[11], vals[7], vals[12], vals[8]));
                    }
                } catch (Throwable t) {
                    failed++;
                    lastError = describe(t);
                } finally {
                    closeQuietly(hb);
                }
            }
        } finally {
            GpuBridge.nativeEngineSelfTestRelease(ctx);
        }

        out.append(String.format(Locale.US, "frames: %d tried, %d imported, %d failed%n",
                ok + failed, ok, failed));
        if (!lastError.isEmpty()) out.append("last error: ").append(lastError).append('\n');
        if (ok > 0) {
            out.append(String.format(Locale.US,
                    "import: p50 %.2f ms, p95 %.2f ms, min %.2f ms%n",
                    pct(importUs, 0.50) / 1000.0, pct(importUs, 0.95) / 1000.0,
                    pct(importUs, 0.0) / 1000.0));
            out.append(String.format(Locale.US,
                    "pixel check before the lock: %d of %d frames match on all 4 points%n",
                    earlyFrames, ok));
            out.append(String.format(Locale.US,
                    "pixel check after the lock:  %d of %d frames match on all 4 points%n",
                    lateFrames, ok));
            if (lateFrames == ok) {
                out.append(earlyFrames == ok
                        ? "AHB import: PASS (the GPU reads the buffer at once)\n"
                        : "AHB import: PASS (the GPU needs the CPU lock first)\n");
            } else {
                out.append("AHB import: FAIL\n");
            }
        }
        return out.toString();
    }

    /**
     * v62: engine self-test mode 1 — paritas kualitas rantai one level r1
     * versus cross-fade lewat libafg_engine.so (cermin runQualityTest, satu
     * chain). count = jumlah triple; submit berwaktu tetap 120 (3 pertama
     * dibuang sebagai pemanasan, port qualRun).
     */
    private static String runEngineChainSelfTest(StringBuilder out, int count, Candidate route) {
        try {
            long ctx = GpuBridge.nativeEngineChainInit(720, 1600);
            if (ctx == 0) {
                return out.append("engine chain init failed: ")
                        .append(GpuBridge.nativeEngineLastError()).append('\n').toString();
            }
            int n = Math.max(1, Math.min(30, count));
            int timedFrames = 120;
            int timed = 0;
            int[] firstCost = new int[4];
            double motion = 0, tSum = 0, tMin = 1, tMax = 0, errChain = 0, errFade = 0;
            int ok = 0, failed = 0;
            String lastError = "";
            int[] cost = new int[4];
            float[] m = new float[4];
            try {
                for (int i = 0; i < n; i++) {
                    HardwareBuffer a = null, b = null, c = null;
                    try {
                        a = route.capture();
                        b = route.capture();
                        c = route.capture();
                        int rc = GpuBridge.nativeEngineChainRun(ctx, a, b, c,
                                i == 0 ? timedFrames : 0, cost, m);
                        if (rc < 0) {
                            failed++;
                            lastError = "rc " + rc + ": " + GpuBridge.nativeEngineLastError();
                            continue;
                        }
                        if (i == 0) {
                            timed = timedFrames;
                            System.arraycopy(cost, 0, firstCost, 0, 4);
                        }
                        motion += m[0];
                        errChain += m[1];
                        errFade += m[2];
                        tSum += m[3];
                        tMin = Math.min(tMin, m[3]);
                        tMax = Math.max(tMax, m[3]);
                        ok++;
                    } catch (Throwable t) {
                        failed++;
                        lastError = describe(t);
                    } finally {
                        closeQuietly(a);
                        closeQuietly(b);
                        closeQuietly(c);
                    }
                }
            } finally {
                GpuBridge.nativeEngineChainRelease(ctx);
            }

            out.append(String.format(Locale.US,
                    "groups: %d done of %d tried, %d failed; capture in, 720x1600 out%n",
                    ok, n, failed));
            if (!lastError.isEmpty()) out.append("last error: ").append(lastError).append('\n');
            if (ok == 0) return out.append("No group of three frames ran.\n").toString();

            motion /= ok;
            errChain /= ok;
            errFade /= ok;
            out.append(String.format(Locale.US, "scene motion (mean |C-A|): %.4f%n", motion));
            if (motion < 0.005) {
                out.append("  the scene hardly moved, so these errors say little. Run again with a\n" +
                        "  moving video on screen.\n");
            }
            out.append(String.format(Locale.US,
                    "middle frame position t: mean %.2f (%.2f..%.2f), 0.50 is halfway%n",
                    tSum / ok, tMin, tMax));
            out.append("mean |generated - real middle|, lower is better; + means more error:\n");
            double vsFade = errFade > 0 ? (errChain / errFade - 1.0) * 100.0 : 0;
            out.append(String.format(Locale.US, "  %-34s %.4f  (0%%)%n",
                    "cross-fade only (no search)", errFade));
            out.append(String.format(Locale.US, "  %-34s %.4f  (%+.0f%% vs cross-fade)%n",
                    "one level 1/4 r1 (81 taps)", errChain, vsFade));
            if (timed > 0) {
                out.append(String.format(Locale.US, "cost of one chain, %d timed frames:%n",
                        Math.max(0, timed - 3)));
                out.append(String.format(Locale.US, "  cross-fade:   wall p50 %.2f p95 %.2f ms%n",
                        firstCost[2] / 1000.0, firstCost[3] / 1000.0));
                out.append(String.format(Locale.US, "  one level r1: wall p50 %.2f p95 %.2f ms%n",
                        firstCost[0] / 1000.0, firstCost[1] / 1000.0));
            }
            out.append("VERDICT\n");
            if (errChain < errFade * 0.9) {
                out.append(String.format(Locale.US,
                        "  The search helps: one level r1 beats the cross-fade by more than 10%% (%.0f%%).%n",
                        -vsFade));
            } else if (errChain < errFade) {
                out.append("  The search helps only a little: one level r1 is below cross-fade.\n");
            } else {
                out.append("  The chain does not beat the cross-fade on this scene.\n");
            }
            return out.toString();
        } catch (Throwable t) {
            return out.append("engine chain self-test failed: ").append(describe(t)).append('\n').toString();
        }
    }

    private static void closeQuietly(HardwareBuffer hb) {
        if (hb == null) return;
        try {
            hb.close();
        } catch (Throwable ignored) {
        }
    }

    /** Percentile in the same unit as the list (p in 0..100). */
    private static double pct(List<Long> v, double p) {
        if (v.isEmpty()) return 0;
        long[] a = new long[v.size()];
        for (int i = 0; i < a.length; i++) a[i] = v.get(i);
        Arrays.sort(a);
        int idx = (int) Math.ceil(p / 100.0 * a.length) - 1;
        if (idx < 0) idx = 0;
        if (idx >= a.length) idx = a.length - 1;
        return a[idx];
    }

    // ------------------------------------------------------------------ reflection helpers

    private static Object invokeStatic(Class<?> cls, String name, Object... args) throws Exception {
        Method m = findMethod(cls, name, args);
        if (m == null) throw new NoSuchMethodException(cls.getName() + "." + name + "/" + args.length);
        return invokeMethod(m, null, args);
    }

    private static Object invoke(Object target, String name, Object... args) throws Exception {
        Method m = findMethod(target.getClass(), name, args);
        if (m == null) {
            throw new NoSuchMethodException(
                    target.getClass().getName() + "." + name + "/" + args.length);
        }
        return invokeMethod(m, target, args);
    }

    private static Object invokeMethod(Method m, Object target, Object... args) throws Exception {
        m.setAccessible(true);
        try {
            return m.invoke(target, args);
        } catch (InvocationTargetException e) {
            Throwable c = e.getCause();
            if (c instanceof Exception) throw (Exception) c;
            throw new RuntimeException(c == null ? e : c);
        }
    }

    private static void tryCall(Object target, String name, Object... args) {
        try {
            invoke(target, name, args);
        } catch (Throwable ignored) {
        }
    }

    private static Method findMethod(Class<?> cls, String name, Object[] args) {
        for (Method m : cls.getMethods()) {
            if (!m.getName().equals(name) || m.getParameterCount() != args.length) continue;
            Class<?>[] p = m.getParameterTypes();
            boolean fits = true;
            for (int i = 0; i < p.length; i++) {
                Object a = args[i];
                if (a == null) {
                    if (p[i].isPrimitive()) {
                        fits = false;
                        break;
                    }
                    continue;
                }
                if (!box(p[i]).isInstance(a)) {
                    fits = false;
                    break;
                }
            }
            if (fits) return m;
        }
        return null;
    }

    private static Class<?> box(Class<?> c) {
        if (!c.isPrimitive()) return c;
        if (c == int.class) return Integer.class;
        if (c == boolean.class) return Boolean.class;
        if (c == float.class) return Float.class;
        if (c == long.class) return Long.class;
        if (c == double.class) return Double.class;
        return c;
    }

    private static Object newInstance(Class<?> cls) throws Exception {
        Constructor<?> c = cls.getDeclaredConstructor();
        c.setAccessible(true);
        return c.newInstance();
    }

    public static String describe(Throwable t) {
        Throwable e = t;
        int guard = 0;
        while (e.getCause() != null && e.getCause() != e && guard < 6) {
            e = e.getCause();
            guard++;
        }
        String msg = e.getMessage();
        return e.getClass().getSimpleName() + (msg == null || msg.isEmpty() ? "" : ": " + msg);
    }
}
