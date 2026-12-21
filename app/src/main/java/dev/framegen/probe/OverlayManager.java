package dev.framegen.probe;

import android.content.Context;
import android.content.Intent;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.PixelFormat;
import android.net.Uri;
import android.os.Build;
import android.provider.Settings;
import android.view.Gravity;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;

/**
 * M4 first step: a system overlay with a SurfaceView that presents a generated frame.
 * Only the overlay window and a moving test pattern live here. The Vulkan present path
 * will replace the Canvas draw later.
 */
public class OverlayManager {

    public interface Callback {
        void onStatus(String text);

        /** Tombol stop ditekan: hentikan mesin sebelum overlay disembunyikan. */
        default void onStopRequested() {}
    }

    private final Context appContext;
    private final Callback callback;

    private WindowManager wm;
    private View overlayView;
    private SurfaceView surfaceView;
    private View stopView;
    private DrawThread thread;

    public OverlayManager(Context context, Callback callback) {
        this.appContext = context.getApplicationContext();
        this.callback = callback;
    }

    public boolean hasPermission() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
            return Settings.canDrawOverlays(appContext);
        }
        return true;
    }

    public void requestPermission(android.app.Activity activity) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M && !hasPermission()) {
            Intent i = new Intent(Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                    Uri.parse("package:" + appContext.getPackageName()));
            activity.startActivity(i);
        }
    }

    public synchronized void show() {
        if (overlayView != null) return;
        if (!hasPermission()) {
            status("Overlay permission missing.");
            return;
        }
        wm = (WindowManager) appContext.getSystemService(Context.WINDOW_SERVICE);
        surfaceView = new SurfaceView(appContext);
        surfaceView.setZOrderOnTop(true);
        surfaceView.getHolder().setFormat(PixelFormat.TRANSLUCENT);

        WindowManager.LayoutParams lp = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.MATCH_PARENT,
                Build.VERSION.SDK_INT >= Build.VERSION_CODES.O
                        ? WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY
                        : WindowManager.LayoutParams.TYPE_PHONE,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN,
                PixelFormat.TRANSLUCENT);
        lp.gravity = Gravity.TOP | Gravity.START;

        overlayView = surfaceView;
        wm.addView(overlayView, lp);

        thread = new DrawThread(surfaceView.getHolder());
        thread.start();

        // A small, touchable stop button on top of the overlay.
        android.widget.FrameLayout stopRoot = new android.widget.FrameLayout(appContext);
        android.widget.Button stopBtn = new android.widget.Button(appContext);
        stopBtn.setText("Stop overlay");
        stopBtn.setOnClickListener(v -> {
            // Engine berhenti cleaner lewat flag; kalau surface sudah hilang
            // lebih dulu, mesin berhenti lewat jalur "surface lost" (tetap bersih).
            if (callback != null) callback.onStopRequested();
            hide();
        });
        stopRoot.addView(stopBtn);
        WindowManager.LayoutParams stopLp = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.WRAP_CONTENT,
                WindowManager.LayoutParams.WRAP_CONTENT,
                Build.VERSION.SDK_INT >= Build.VERSION_CODES.O
                        ? WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY
                        : WindowManager.LayoutParams.TYPE_PHONE,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE,
                PixelFormat.TRANSLUCENT);
        stopLp.gravity = Gravity.TOP | Gravity.END;
        stopLp.x = 16;
        stopLp.y = 16;
        stopView = stopRoot;
        wm.addView(stopView, stopLp);

        status("Overlay shown.");
    }

    public synchronized void hide() {
        if (thread != null) {
            thread.stopDrawing();
            thread = null;
        }
        if (stopView != null && wm != null) {
            try {
                wm.removeView(stopView);
            } catch (Throwable ignored) {
            }
            stopView = null;
        }
        if (overlayView != null && wm != null) {
            try {
                wm.removeView(overlayView);
            } catch (Throwable ignored) {
            }
            overlayView = null;
            surfaceView = null;
        }
        status("Overlay hidden.");
    }

    public boolean isShown() {
        return overlayView != null;
    }

    /** Stops the Canvas draw thread so the Surface can be used by Vulkan. */
    public void stopDrawing() {
        if (thread != null) {
            thread.stopDrawing();
            thread = null;
        }
    }

    public android.view.Surface getSurface() {
        if (surfaceView == null) return null;
        return surfaceView.getHolder().getSurface();
    }

    private void status(String text) {
        if (callback != null) callback.onStatus(text);
    }

    private static class DrawThread extends Thread {
        private final SurfaceHolder holder;
        private volatile boolean running = true;
        private int frame = 0;

        DrawThread(SurfaceHolder holder) {
            this.holder = holder;
            setDaemon(true);
        }

        void stopDrawing() {
            running = false;
            try {
                join(500);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
        }

        @Override
        public void run() {
            Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
            while (running) {
                Canvas c = null;
                try {
                    c = holder.lockCanvas();
                    if (c != null) {
                        int w = c.getWidth();
                        int h = c.getHeight();
                        c.drawColor(Color.BLACK);
                        int shift = (frame * 6) % w;
                        p.setColor(Color.rgb(80, 160, 255));
                        c.drawRect(shift, h / 3, shift + w / 4, 2 * h / 3, p);
                        p.setColor(Color.WHITE);
                        p.setTextSize(40f);
                        c.drawText("FrameGen overlay frame " + frame, 40, 80, p);
                        frame++;
                    }
                } catch (Throwable t) {
                    // keep drawing
                } finally {
                    if (c != null) {
                        try {
                            holder.unlockCanvasAndPost(c);
                        } catch (Throwable ignored) {
                        }
                    }
                }
                try {
                    Thread.sleep(16);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    break;
                }
            }
        }
    }
}
