package dev.framegen.probe;

/**
 * Runs inside the Shizuku user-service process (shell uid 2000 when Shizuku was started over
 * ADB / wireless debugging, uid 0 when started as root).
 *
 * v45 keeps one test only: the capture buffer import into Vulkan. runProbe and runPresent are gone
 * with the probe and presentation pipeline.
 */
interface IProbeService {
    /** Shizuku calls this transaction code to stop the user service. */
    void destroy() = 16777114;

    /** v12: code tag of the running service (for example "v45"). The app compares it with its own
     *  tag. A mismatch, or an error from an older service that has no such method, makes the app
     *  stop the service and start a new one. */
    String codeTag() = 4;

    /**
     * v41: captures frames and imports each one into Vulkan as a VkImage, without a copy, then
     * checks the pixels. captures: how many frames to try. libPath: the native library.
     */
    String runAhbTest(int captures, String libPath) = 5;

    /**
     * v46: captures three frames in a row, builds the middle one from the first and the third with
     * each chain, compares it with the real middle frame, and times the chain. triples: how many
     * groups of three. frames: timed submits for the first group.
     */
    String runQualityTest(int triples, int frames, String libPath) = 6;

    /**
     * Presents captured frames to the given Surface for the given number of seconds.
     */
    String runOverlayPresentCapture(in Surface surface, int seconds, String libPath) = 7;

    /**
     * v62: engine self-test through libafg_engine.so. mode 0 = AHB import check
     * (mirror of runAhbTest). captures: how many frames to try. libPath: the native
     * library path (libvkbench.so); libafg_engine.so is loaded from the same directory.
     */
    String runEngineSelfTest(int mode, int count, String libPath) = 8;

    /**
     * v62: start the frame generation engine (Task 6-7). surface = the overlay's
     * surface; seconds = run duration; libPath = libvkbench.so path (libafg_engine.so
     * loads from the same directory). Non-blocking: poll engineReport until the line
     * starts with done/failed.
     */
    void startEngine(in Surface surface, int seconds, String libPath) = 9;

    /** v62: stop the engine (capture thread first, then engine drain). */
    void stopEngine() = 10;

    /** v62: engine report; first line starts with running/done/failed. */
    String engineReport() = 11;
}
