package dev.framegen.probe;

import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.os.IBinder;
import android.os.ParcelFileDescriptor;
import android.os.RemoteException;
import android.util.Log;

/**
 * Shizuku user-service. Hosts ProbeRunner in the shell/root process and answers AIDL calls.
 */
public class ProbeService extends Service {

    private static final String TAG = "FrameGenProbe";

    private final IProbeService.Stub binder = new IProbeService.Stub() {
        @Override
        public String codeTag() {
            return ProbeRunner.CODE_TAG;
        }

        @Override
        public String runAhbTest(int captures, String libPath) {
            return ProbeRunner.runAhbTest(captures, libPath);
        }

        @Override
        public String runQualityTest(int triples, int frames, String libPath) {
            return ProbeRunner.runQualityTest(triples, frames, libPath);
        }

        @Override
        public String runOverlayPresentCapture(android.view.Surface surface, int seconds, String libPath) {
            return ProbeRunner.runOverlayPresentCapture(surface, seconds, libPath);
        }

        @Override
        public String runEngineSelfTest(int mode, int count, String libPath) {
            return ProbeRunner.runEngineSelfTest(mode, count, libPath);
        }

        @Override
        public void startEngine(android.view.Surface surface, int seconds, String libPath) {
            ProbeRunner.startEngine(ProbeService.this, surface, seconds, libPath);
        }

        @Override
        public void stopEngine() {
            ProbeRunner.stopEngine();
        }

        @Override
        public String engineReport() {
            return ProbeRunner.engineReport();
        }

        @Override
        public void destroy() {
            stopSelf();
        }
    };

    @Override
    public IBinder onBind(Intent intent) {
        return binder;
    }

    @Override
    public void onCreate() {
        super.onCreate();
        Log.i(TAG, "ProbeService created, codeTag=" + ProbeRunner.CODE_TAG);
    }
}
