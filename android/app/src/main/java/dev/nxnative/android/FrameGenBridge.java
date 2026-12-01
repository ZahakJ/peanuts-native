package dev.nxnative.android;

/**
 * PEANUTS(plus): frame generation's share of what the screen shows, for ctl/frames.json (dev.peanuts.overlay.FramesFile): the host counts the game's own frames and the
 * generated ones apart (vka_fps.c nxhost_fps: game frames a second, presented frames a second, frame generation state). Generated frames are not game frames, so a monitor
 * must never add them to the game's frame rate.
 */
public final class FrameGenBridge {
    private FrameGenBridge() {}

    /** Generated frames a second over the last second while frame generation is generating; 0 while it is on and not generating; NaN when it is off, unavailable or unknown */
    public static float generatedFps() {
        float[] v = new float[5];
        try { if (!Native.fps(v)) return Float.NaN; } catch (UnsatisfiedLinkError e) { return Float.NaN; }
        int state = (int) v[3];
        if (state == 2) return 0f;
        if (state != 1) return Float.NaN;
        return Math.max(0f, v[1] - v[0]);
    }
}
