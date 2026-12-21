package dev.framegen.probe;

import android.app.Activity;
import android.content.ComponentName;
import android.content.ContentValues;
import android.content.Intent;
import android.content.ServiceConnection;
import android.content.pm.PackageManager;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.IBinder;
import android.provider.MediaStore;
import android.view.Display;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.OutputStream;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.LinkedHashMap;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

import rikka.shizuku.Shizuku;

/**
 * v44: one screen, one button. Every test runs in order and the whole run becomes one ZIP file, so a
 * report needs no copying of text and no screenshots. The ZIP holds the device facts, the Vulkan
 * driver report, the compute bench, and the capture buffer import test.
 */
public class MainActivity extends Activity implements Shizuku.OnRequestPermissionResultListener {

    private static final int REQUEST_CODE = 4242;
    /** Frames per shape in the compute bench. 200 keeps p95 and p99 steady. */
    private static final int BENCH_FRAMES = 200;
    /** Capture buffers to try in the import test. */
    private static final int AHB_FRAMES = 20;
    /** v46: groups of three frames in the quality test. */
    private static final int QUALITY_TRIPLES = 10;
    /** v46: timed submits for the first group. */
    private static final int QUALITY_FRAMES = 120;

    private TextView statusView;
    private TextView reportView;
    private Button runButton;
    private Button overlayButton;
    private PatternView patternView;
    private OverlayManager overlayManager;

    private volatile IProbeService service;
    private volatile CountDownLatch connectLatch;

    private final ServiceConnection connection = new ServiceConnection() {
        @Override
        public void onServiceConnected(ComponentName name, IBinder binder) {
            service = IProbeService.Stub.asInterface(binder);
            CountDownLatch l = connectLatch;
            if (l != null) l.countDown();
        }

        @Override
        public void onServiceDisconnected(ComponentName name) {
            service = null;
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(12);
        root.setPadding(pad, pad, pad, pad);

        // v47: the capture sees this window, so the moving pattern gives the quality test real motion.
        patternView = new PatternView(this);
        root.addView(patternView, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(160)));

        statusView = new TextView(this);
        statusView.setTextSize(13);
        root.addView(statusView);

        runButton = new Button(this);
        runButton.setText("Run all tests");
        runButton.setOnClickListener(v -> runAllTests());
        root.addView(runButton);

        overlayButton = new Button(this);
        overlayButton.setText("Show overlay");
        overlayButton.setOnClickListener(v -> toggleOverlay());
        root.addView(overlayButton);

        Button presentButton = new Button(this);
        presentButton.setText("Present test");
        presentButton.setOnClickListener(v -> runPresentTest());
        root.addView(presentButton);

        Button selfTestButton = new Button(this);
        selfTestButton.setText("Engine self-test");
        selfTestButton.setOnClickListener(v -> runEngineSelfTest());
        root.addView(selfTestButton);

        Button engineButton = new Button(this);
        engineButton.setText("Run engine");
        engineButton.setOnClickListener(v -> runEngine());
        root.addView(engineButton);

        reportView = new TextView(this);
        reportView.setTextSize(11);
        reportView.setTypeface(Typeface.MONOSPACE);
        reportView.setTextIsSelectable(true);
        reportView.setText("Tap Run all tests. The run makes one ZIP with every report.");
        ScrollView scroll = new ScrollView(this);
        scroll.addView(reportView);
        root.addView(scroll, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        setContentView(root);
        overlayManager = new OverlayManager(this, new OverlayManager.Callback() {
            @Override
            public void onStatus(String text) {
                runOnUiThread(() -> {
                    statusView.setText(text);
                    if (text != null && text.contains("hidden")) {
                        overlayButton.setText("Show overlay");
                    } else if (text != null && text.contains("shown")) {
                        overlayButton.setText("Hide overlay");
                    }
                });
            }

            @Override
            public void onStopRequested() {
                stopEngineQuietly();
            }
        });
    }

    @Override
    protected void onResume() {
        super.onResume();
        try {
            Shizuku.addRequestPermissionResultListener(this);
        } catch (Throwable ignored) {
        }
        refreshStatus();
    }

    @Override
    protected void onDestroy() {
        try {
            Shizuku.removeRequestPermissionResultListener(this);
        } catch (Throwable ignored) {
        }
        if (overlayManager != null) overlayManager.hide();
        unbind();
        super.onDestroy();
    }

    @Override
    public void onRequestPermissionResult(int requestCode, int grantResult) {
        refreshStatus();
    }

    // ------------------------------------------------------------------ one run

    private void runAllTests() {
        runButton.setEnabled(false);
        reportView.setText("Running all tests. It takes about 40 seconds. Keep this screen on.\n");
        final String libPath = getApplicationInfo().nativeLibraryDir + "/libvkbench.so";
        final String stamp = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new Date());

        new Thread(() -> {
            LinkedHashMap<String, String> files = new LinkedHashMap<>();
            StringBuilder log = new StringBuilder();
            files.put("01-device.txt", deviceInfo());

            // 1. The Vulkan driver of this device. Needs no Shizuku.
            String vulkan;
            try {
                GpuBridge.ensureLoaded();
                vulkan = GpuBridge.nativeVulkanReport();
            } catch (Throwable t) {
                vulkan = "Vulkan report failed: " + ProbeRunner.describe(t);
            }
            files.put("02-vulkan.txt", header("Vulkan driver") + vulkan);
            log.append("1. Vulkan driver: done\n");
            show(log);

            // 2. The frame generation shapes, offscreen, at the three quality tiers' output sizes.
            StringBuilder bench = new StringBuilder();
            int[][] benchRes = {{360, 800}, {720, 1600}, {1080, 2400}};
            for (int[] r : benchRes) {
                bench.append("===== ").append(r[0]).append(" x ").append(r[1]).append(" =====\n");
                try {
                    bench.append(GpuBridge.nativeComputeBench(r[0], r[1], BENCH_FRAMES));
                } catch (Throwable t) {
                    bench.append("Compute bench failed: ").append(ProbeRunner.describe(t)).append('\n');
                }
                bench.append('\n');
            }
            files.put("03-compute-bench.txt", bench.toString());
            log.append("2. Compute bench: done\n");
            show(log);

            // 3. The capture buffer imported into Vulkan. Needs Shizuku.
            String ahb;
            try {
                IProbeService svc = bindService(30000);
                ahb = svc.runAhbTest(AHB_FRAMES, libPath);
            } catch (Throwable t) {
                ahb = "AHB test failed: " + ProbeRunner.describe(t);
            }
            files.put("04-ahb.txt", ahb);
            log.append("3. AHB import: done\n");
            show(log);

            // 4. Quality: three real captures, the middle one rebuilt by each chain, and its cost.
            String quality;
            try {
                IProbeService svc = bindService(30000);
                quality = svc.runQualityTest(QUALITY_TRIPLES, QUALITY_FRAMES, libPath);
            } catch (Throwable t) {
                quality = "Quality test failed: " + ProbeRunner.describe(t);
            }
            files.put("05-quality.txt", quality);
            log.append("4. Quality: done\n");
            show(log);

            // One ZIP for the whole run.
            String zipName = "framegen-probe-" + ProbeRunner.CODE_TAG + "-" + stamp + ".zip";
            Uri uri = null;
            String where;
            byte[] data;
            try {
                data = zipBytes(files);
                uri = saveZip(zipName, data);
                where = "saved to Download/FrameGenProbe/" + zipName;
            } catch (Throwable t) {
                String fallback = writeToAppDir(zipName, files);
                where = fallback != null ? fallback
                        : "ZIP failed: " + ProbeRunner.describe(t);
            }
            log.append("5. ZIP: ").append(where).append('\n');
            final Uri shareUri = uri;

            StringBuilder summary = new StringBuilder(log);
            summary.append("\nThe ZIP holds:\n");
            for (String name : files.keySet()) summary.append("  ").append(name).append('\n');
            summary.append("\nEach file starts with its own title and the code tag ")
                    .append(ProbeRunner.CODE_TAG).append(".\n");
            if (shareUri != null) summary.append("Use the share sheet to send the ZIP.\n");
            final String text = summary.toString();

            runOnUiThread(() -> {
                reportView.setText(text);
                runButton.setEnabled(true);
                refreshStatus();
                if (shareUri != null) share(shareUri);
            });
        }, "all-tests").start();
    }

    private void toggleOverlay() {
        if (overlayManager == null) return;
        if (!overlayManager.hasPermission()) {
            overlayManager.requestPermission(this);
            statusView.setText("Grant overlay permission, then tap Show overlay again.");
            return;
        }
        if (overlayManager.isShown()) {
            overlayManager.hide();
            overlayButton.setText("Show overlay");
        } else {
            overlayManager.show();
            overlayButton.setText("Hide overlay");
        }
    }

    private void runPresentTest() {
        if (overlayManager == null) return;
        if (!overlayManager.hasPermission()) {
            overlayManager.requestPermission(this);
            statusView.setText("Grant overlay permission first.");
            return;
        }
        if (!overlayManager.isShown()) overlayManager.show();
        overlayManager.stopDrawing();
        runOnUiThread(() -> statusView.setText("Presenting for 5 seconds..."));
        new Thread(() -> {
            try {
                Thread.sleep(300);
            } catch (InterruptedException ignored) {
            }
            android.view.Surface s = overlayManager.getSurface();
            if (s == null) {
                runOnUiThread(() -> statusView.setText("No surface yet."));
                return;
            }
            String res;
            final String libPath = getApplicationInfo().nativeLibraryDir + "/libvkbench.so";
            try {
                IProbeService svc = bindService(30000);
                res = svc.runOverlayPresentCapture(s, 5, libPath);
            } catch (Throwable t) {
                try {
                    GpuBridge.ensureLoaded();
                    res = GpuBridge.nativeOverlayPresentLoop(s, 5);
                } catch (Throwable t2) {
                    res = "Present failed: " + ProbeRunner.describe(t2);
                }
            }
            final String r = res;
            runOnUiThread(() -> statusView.setText(r));
        }, "present-test").start();
    }

    /** v62: engine self-test mode 0 (AHB import through libafg_engine.so). */
    private void runEngineSelfTest() {
        runOnUiThread(() -> statusView.setText("Engine self-test running..."));
        new Thread(() -> {
            String res;
            final String libPath = getApplicationInfo().nativeLibraryDir + "/libvkbench.so";
            try {
                IProbeService svc = bindService(30000);
                res = svc.runEngineSelfTest(0, AHB_FRAMES, libPath);
                res += "\n" + svc.runEngineSelfTest(1, QUALITY_TRIPLES, libPath);
            } catch (Throwable t) {
                res = "Engine self-test failed: " + ProbeRunner.describe(t);
            }
            final String r = res;
            runOnUiThread(() -> {
                statusView.setText("Engine self-test done.");
                reportView.setText(r);
            });
        }, "engine-self-test").start();
    }

    /** v62: engine run penuh — overlay + startEngine + polling laporan. */
    private void runEngine() {
        if (overlayManager == null) return;
        if (!overlayManager.hasPermission()) {
            overlayManager.requestPermission(this);
            statusView.setText("Grant overlay permission first.");
            return;
        }
        if (!overlayManager.isShown()) overlayManager.show();
        overlayManager.stopDrawing();
        runOnUiThread(() -> statusView.setText("Engine running... (stop with the overlay button)"));
        new Thread(() -> {
            try {
                Thread.sleep(300);
            } catch (InterruptedException ignored) {
            }
            android.view.Surface s = overlayManager.getSurface();
            if (s == null) {
                runOnUiThread(() -> statusView.setText("No surface yet."));
                return;
            }
            String res;
            final String libPath = getApplicationInfo().nativeLibraryDir + "/libvkbench.so";
            try {
                IProbeService svc = bindService(30000);
                svc.startEngine(s, 30, libPath);
                // Polling tiap detik sampai done/failed (30 dtk + margin drain).
                StringBuilder last = new StringBuilder();
                for (int i = 0; i < 90; i++) {
                    Thread.sleep(1000);
                    String r = svc.engineReport();
                    if (r == null) r = "failed: report null";
                    last.setLength(0);
                    last.append(r);
                    // Header Java di depan; baris fase engine ada setelahnya.
                    if (r.contains("\ndone:") || r.contains("\nfailed:") || r.startsWith("failed:")) break;
                }
                res = last.length() == 0 ? "failed: no report" : last.toString();
            } catch (Throwable t) {
                res = "Engine run failed: " + ProbeRunner.describe(t);
            }
            final String r = res;
            runOnUiThread(() -> {
                statusView.setText("Engine run finished.");
                reportView.setText(r);
            });
        }, "engine-run").start();
    }

    /** Tombol stop overlay: hentikan mesin (async; surface-lost tetap bersih). */
    private void stopEngineQuietly() {
        new Thread(() -> {
            try {
                IProbeService svc = bindService(10000);
                svc.stopEngine();
            } catch (Throwable ignored) {
                // Mesin mungkin sudah tidak ada; laporan yang menjelaskan.
            }
        }, "engine-stop").start();
    }

    private void show(StringBuilder log) {
        final String text = log.toString();
        runOnUiThread(() -> reportView.setText(text));
    }

    private static String header(String what) {
        return "FrameGenProbe " + ProbeRunner.CODE_TAG + " — " + what + "\n";
    }

    private String deviceInfo() {
        StringBuilder b = new StringBuilder(header("device"));
        b.append("manufacturer: ").append(Build.MANUFACTURER).append('\n');
        b.append("model: ").append(Build.MODEL).append('\n');
        b.append("android: ").append(Build.VERSION.RELEASE).append(" (SDK ")
                .append(Build.VERSION.SDK_INT).append(")\n");
        b.append("abi: ").append(Build.SUPPORTED_ABIS.length > 0 ? Build.SUPPORTED_ABIS[0] : "?")
                .append('\n');
        b.append("probe uid: ").append(android.os.Process.myUid()).append('\n');
        try {
            Display d = getDisplay();
            if (d != null) {
                b.append("display: ").append(d.getMode().getPhysicalWidth()).append(" x ")
                        .append(d.getMode().getPhysicalHeight()).append(", ")
                        .append(String.format(Locale.US, "%.2f Hz", d.getRefreshRate()))
                        .append('\n');
            }
        } catch (Throwable ignored) {
        }
        b.append("code tag: ").append(ProbeRunner.CODE_TAG).append('\n');
        b.append("bench frames per shape: ").append(BENCH_FRAMES).append('\n');
        b.append("capture buffers tried: ").append(AHB_FRAMES).append('\n');
        b.append("quality groups: ").append(QUALITY_TRIPLES).append(", timed frames per chain: ")
                .append(QUALITY_FRAMES).append('\n');
        b.append("time: ").append(new SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.US)
                .format(new Date())).append('\n');
        return b.toString();
    }

    /** Packs every report into one ZIP in memory. */
    private static byte[] zipBytes(Map<String, String> files) throws Exception {
        ByteArrayOutputStream bos = new ByteArrayOutputStream(64 * 1024);
        try (ZipOutputStream z = new ZipOutputStream(bos)) {
            for (Map.Entry<String, String> e : files.entrySet()) {
                z.putNextEntry(new ZipEntry(e.getKey()));
                z.write(e.getValue().getBytes("UTF-8"));
                z.closeEntry();
            }
        }
        return bos.toByteArray();
    }

    /** Puts the ZIP in Download/FrameGenProbe, where any file manager can find it. */
    private Uri saveZip(String name, byte[] data) throws Exception {
        ContentValues v = new ContentValues();
        v.put(MediaStore.MediaColumns.DISPLAY_NAME, name);
        v.put(MediaStore.MediaColumns.MIME_TYPE, "application/zip");
        v.put(MediaStore.MediaColumns.RELATIVE_PATH,
                Environment.DIRECTORY_DOWNLOADS + "/FrameGenProbe");
        Uri uri = getContentResolver().insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, v);
        if (uri == null) throw new IllegalStateException("MediaStore insert returned null");
        try (OutputStream os = getContentResolver().openOutputStream(uri)) {
            if (os == null) throw new IllegalStateException("MediaStore gave no stream");
            os.write(data);
        }
        return uri;
    }

    /** Fallback when MediaStore refuses: the app's own folder, no permission needed. */
    private String writeToAppDir(String name, Map<String, String> files) {
        try {
            File dir = getExternalFilesDir("reports");
            if (dir == null) return null;
            File out = new File(dir, name);
            try (FileOutputStream os = new FileOutputStream(out)) {
                os.write(zipBytes(files));
            }
            return "saved to " + out.getAbsolutePath();
        } catch (Throwable t) {
            return null;
        }
    }

    private void share(Uri uri) {
        try {
            Intent send = new Intent(Intent.ACTION_SEND);
            send.setType("application/zip");
            send.putExtra(Intent.EXTRA_STREAM, uri);
            send.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
            startActivity(Intent.createChooser(send, "Send the report ZIP"));
        } catch (Throwable t) {
            reportView.append("\nShare sheet failed: " + ProbeRunner.describe(t) + "\n");
        }
    }

    // ------------------------------------------------------------------ Shizuku

    private void requestShizuku() {
        try {
            Shizuku.requestPermission(REQUEST_CODE);
        } catch (Throwable t) {
            statusView.setText("requestPermission failed: " + ProbeRunner.describe(t));
        }
    }

    private boolean shizukuRunning() {
        try {
            return Shizuku.pingBinder();
        } catch (Throwable t) {
            return false;
        }
    }

    private boolean shizukuGranted() {
        try {
            return !Shizuku.isPreV11() && Shizuku.checkSelfPermission() == PackageManager.PERMISSION_GRANTED;
        } catch (Throwable t) {
            return false;
        }
    }

    private void refreshStatus() {
        boolean running = shizukuRunning();
        boolean granted = running && shizukuGranted();
        String s;
        if (!running) {
            s = "Shizuku is not running. The Vulkan and bench tests still work; the capture import "
                    + "needs Shizuku.";
        } else if (!granted) {
            s = "Shizuku is running. Tap Run all tests to allow access.";
        } else {
            s = "Shizuku is ready. All tests will run.";
        }
        statusView.setText(s);
        if (running && !granted) requestShizuku();
    }

    private Shizuku.UserServiceArgs userServiceArgs() {
        return new Shizuku.UserServiceArgs(
                new ComponentName(getPackageName(), ProbeService.class.getName()))
                .daemon(true)
                .processNameSuffix("probe")
                .debuggable(false)
                .version(63);
    }

    private IProbeService bindService(long timeoutMs) throws Exception {
        IProbeService s = service;
        if (s != null && ProbeRunner.CODE_TAG.equals(serviceTag(s))) return s;
        if (s != null) stopService(s);
        s = bindOnce(timeoutMs);
        String tag = serviceTag(s);
        if (!ProbeRunner.CODE_TAG.equals(tag)) {
            stopService(s);
            s = bindOnce(timeoutMs);
            tag = serviceTag(s);
            if (!ProbeRunner.CODE_TAG.equals(tag)) {
                service = null;
                throw new IllegalStateException("the Shizuku service runs code " + tag
                        + " but this app is " + ProbeRunner.CODE_TAG
                        + ". Restart Shizuku, then run again.");
            }
        }
        return s;
    }

    private IProbeService bindOnce(long timeoutMs) throws Exception {
        if (!shizukuRunning()) throw new IllegalStateException("Shizuku is not running");
        if (!shizukuGranted()) throw new IllegalStateException("Shizuku permission is not granted");
        CountDownLatch latch = new CountDownLatch(1);
        connectLatch = latch;
        Shizuku.bindUserService(userServiceArgs(), connection);
        latch.await(timeoutMs, TimeUnit.MILLISECONDS);
        connectLatch = null;
        IProbeService s = service;
        if (s == null) {
            // Diagnosa (v63): peek membedakan dua kegagalan yang dari klien
            // tampak sama — server tidak pernah menjalankan proses service,
            // atau proses berjalan tetapi bindernya tidak sampai lewat
            // relay manager. Bila peek kebetulan mengantarkan binder, pakai.
            String peek;
            try {
                int v = Shizuku.peekUserService(userServiceArgs(), connection);
                if (service != null && ProbeRunner.CODE_TAG.equals(serviceTag(service))) {
                    return service;
                }
                peek = v == -1
                        ? "diagnosis: service process NOT running - the Shizuku server never started it (or it died); check the Shizuku app Logs"
                        : "diagnosis: service process IS running (version " + v
                                + ") but its binder never reached the app - the manager relay failed";
            } catch (Throwable t) {
                peek = "diagnosis: peek failed: " + t;
            }
            throw new IllegalStateException(
                    "Shizuku user service did not connect within " + timeoutMs + " ms; " + peek);
        }
        return s;
    }

    /** Code tag of the service process; "old" when the process has no codeTag method. */
    private static String serviceTag(IProbeService s) {
        try {
            String tag = s.codeTag();
            return tag == null ? "unknown" : tag;
        } catch (Throwable t) {
            return "old";
        }
    }

    private void unbind() {
        try {
            Shizuku.unbindUserService(userServiceArgs(), connection, true);
        } catch (Throwable ignored) {
        }
    }

    /** Stops the old service process so the next bind loads the code of the installed APK. */
    private void stopService(IProbeService s) {
        try {
            s.destroy();
        } catch (Throwable ignored) {
        }
        unbind();
        service = null;
        try {
            Thread.sleep(300L);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }
}
