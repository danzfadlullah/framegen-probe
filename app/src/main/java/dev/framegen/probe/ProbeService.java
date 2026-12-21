package dev.framegen.probe;

/**
 * Runs inside the Shizuku user-service process, not in the app process.
 * Shizuku instantiates this class by name, so keep the package, the name and the
 * no-argument constructor as they are.
 */
public class ProbeService extends IProbeService.Stub {

    @Override
    public String codeTag() {
        return ProbeRunner.CODE_TAG;
    }

    @Override
    public void destroy() {
        try {
            System.exit(0);
        } catch (Throwable ignored) {
        }
    }

    @Override
    public String runQualityTest(int triples, int frames, String libPath) {
        try {
            return ProbeRunner.runQualityTest(triples, frames, libPath);
        } catch (Throwable t) {
            return "Quality test crashed: " + ProbeRunner.describe(t);
        }
    }

    @Override
    public String runAhbTest(int captures, String libPath) {
        try {
            return ProbeRunner.runAhbTest(captures, libPath);
        } catch (Throwable t) {
            return "AHB test crashed: " + ProbeRunner.describe(t);
        }
    }

    @Override
    public String runOverlayPresentCapture(android.view.Surface surface, int seconds, String libPath) {
        try {
            return ProbeRunner.runOverlayPresentCapture(surface, seconds, libPath);
        } catch (Throwable t) {
            return "Overlay present capture crashed: " + ProbeRunner.describe(t);
        }
    }
}
