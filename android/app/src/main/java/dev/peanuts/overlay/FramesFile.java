package dev.peanuts.overlay;

import android.content.Context;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.PowerManager;
import android.os.Process;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;

import dev.peanuts.Bridge;
import dev.peanuts.ui.GameStats;

/**
 * PEANUTS(plus): &lt;app files&gt;/ctl/frames.json, the game's honest frame figures for another app's monitor (Tandem's bottom screen), while a game runs. Schema 2
 * (GameStats.framesJson2): schema 1's figures {"written":epoch ms, "game_fps", "display_fps", "target_fps", "judder_ms", "off_cadence", "one_low_fps",
 * "bottleneck"}, worked out once a second (a figure not known is left out), and the newest RING game frame times with a frame counter and CLOCK_MONOTONIC stamps
 * ("seq", "last_ns", "now_ns", "frame_us"), so the monitor's graph can scroll in real time. Written every TICK_MS while new frames come, once a second while
 * none do; whole, to a temporary file renamed over the old one. It reads the rings and figures the replay keeps anyway (Bridge.frameTimes, shownTimes, paceStats)
 * on a background thread of its own at low priority: no GPU work, nothing on the game's threads, no number formatting but the once-a-second figures
 */
public final class FramesFile {
    private static final int WINDOW = 240, RING = 120, TICK_MS = 200, FIGURES_EVERY = 1000 / TICK_MS;
    private static HandlerThread thread;
    private static Handler handler;
    private static int ticks, lastN;
    private static long seq, lastNs, lastWriteNs;
    private static String figures = "";
    private static final float[] frames = new float[WINDOW], last = new float[WINDOW], shown = new float[WINDOW], pace = new float[9], jud = new float[3];

    private FramesFile() {}

    public static synchronized void start(Context c) {
        if (thread != null) return;
        final Context app = c.getApplicationContext();
        ticks = 0; lastN = 0; seq = 0; lastNs = 0; lastWriteNs = 0; figures = "";
        thread = new HandlerThread("frames-json", Process.THREAD_PRIORITY_BACKGROUND);
        thread.start();
        handler = new Handler(thread.getLooper());
        handler.post(new Runnable() {
            @Override public void run() {
                try { tick(app); } catch (Throwable e) { /* nothing to show now */ }   // never let one bad tick end the loop
                finally {
                    Handler h = handler;
                    if (h != null) h.postDelayed(this, TICK_MS);
                }
            }
        });
    }

    public static synchronized void stop() {
        if (thread == null) return;
        handler.removeCallbacksAndMessages(null);
        thread.quitSafely();
        thread = null; handler = null;
    }

    private static void tick(Context c) {
        File ext = c.getExternalFilesDir(null);
        if (ext == null) return;
        long now = System.nanoTime();
        int n = Math.min(Bridge.frameTimes(frames), WINDOW);
        int k = GameStats.newFrames(last, lastN, frames, n);
        if (k > 0) { seq += k; lastNs = now; }
        System.arraycopy(frames, 0, last, 0, n);
        lastN = n;
        boolean second = ticks++ % FIGURES_EVERY == 0;
        if (second) {
            int sn = Math.min(Bridge.shownTimes(shown), WINDOW), pn = Bridge.paceStats(pace);
            int thermal = -1; float headroom = Float.NaN;
            PowerManager pm = (PowerManager) c.getSystemService(Context.POWER_SERVICE);
            if (pm != null) thermal = pm.getCurrentThermalStatus();
            figures = figures(frames, n, shown, sn, pace, pn, GameStats.throttle(thermal, headroom, Float.NaN));
            figures += capFps(pn > 8 ? pace[8] : -1f);   // PEANUTS(plus): the game's real target (nvn_game_fps), for Tandem's Monitor
            figures += generated(dev.nxnative.android.FrameGenBridge.generatedFps());   // PEANUTS(plus): frame generation's frames, never part of game_fps
            figures += paceMs(pn > 2 ? pace[2] : -1f, pn > 3 ? pace[3] : -1f);   // PEANUTS(plus): GPU and replay CPU ms a frame, for a monitor that can't read the GPU itself
            if (ticks % (30 * FIGURES_EVERY) == 1) Bridge.frameLog("{\"schema\":1,\"written\":" + System.currentTimeMillis() + figures + "}");   // the game's log too, every 30 s (checked against the pace lines)
        }
        // No new frame: once a second is enough to say the writer is still there (now_ns moves on, seq doesn't)
        if (k == 0 && !second && now - lastWriteNs < 900_000_000L) return;
        lastWriteNs = now;
        String json = GameStats.framesJson2(System.currentTimeMillis(), figures, seq, lastNs, now, frames, n, RING);
        TandemFeed.push(json);   // PEANUTS(plus): the same text to Tandem itself (its Monitor then needs no Shizuku to read the file)
        File dir = new File(ext, "ctl"), f = new File(dir, "frames.json"), tmp = new File(dir, "frames.json.tmp");
        try {
            dir.mkdirs();
            try (FileOutputStream o = new FileOutputStream(tmp)) { o.write(json.getBytes(StandardCharsets.UTF_8)); }
            if (!tmp.renameTo(f)) tmp.delete();
        } catch (IOException e) { tmp.delete(); }
    }

    /** PEANUTS(plus): ",\"generated_fps\":x" while frame generation is on (0.0 while it waits), else nothing: generated frames are shown, not made by the game. game_fps stays the
     *  game's own frames; a monitor that shows the screen's rate should label this part as generated */
    static String generated(float fps) {
        if (Float.isNaN(fps) || fps < 0f || Float.isInfinite(fps)) return "";
        return ",\"generated_fps\":" + String.format(java.util.Locale.ROOT, "%.1f", fps);
    }

    /** PEANUTS(plus): ",\"gpu_ms\":x,\"cpu_ms\":y": the GPU's time a frame (p50) and the replay's CPU time a frame (Bridge.paceStats [2], [3]), each left out when not
     *  known. Tandem's Monitor shows the GPU's when it can't read the GPU's load (no Shizuku or root) */
    static String paceMs(float gpu, float cpu) {
        StringBuilder b = new StringBuilder(32);
        if (gpu > 0f && gpu < 1000f) b.append(",\"gpu_ms\":").append(String.format(java.util.Locale.ROOT, "%.1f", gpu));
        if (cpu > 0f && cpu < 1000f) b.append(",\"cpu_ms\":").append(String.format(java.util.Locale.ROOT, "%.1f", cpu));
        return b.toString();
    }

    /** PEANUTS(plus): ",\"cap_fps\":n", the frame rate the game really aims at (Bridge.paceStats [8], nvn_game_fps: 60 at interval 1, 30 at interval 2 or a cap of 30,
     *  the cap otherwise), else nothing. target_fps stays as it was (the hold or the frame times' guess) */
    static String capFps(float cap) {
        if (Float.isNaN(cap) || cap <= 0f || cap > 1000f) return "";
        return ",\"cap_fps\":" + Math.round(cap);
    }

    /** Schema 1's figures from the rings (GameStats.figures has the format, GameStats.framesJson its JVM test) */
    static String figures(float[] frames, int n, float[] shownMs, int sn, float[] pace, int pn, int thermal) {
        float game = GameStats.fps(frames, n);
        float med = n >= 10 ? FrameStats.median(frames, n) : Float.NaN;
        int hold = pn > 7 ? (int) pace[7] : 0;
        int target = hold > 0 ? Math.round(60f / hold) : GameStats.target(med);
        float refresh = pn > 6 && pace[6] > 0f ? pace[6] : 1000f / 60f;
        int k = Math.min(sn, 60);
        boolean j = k > 0 && GameStats.judder(Arrays.copyOfRange(shownMs, sn - k, sn), k, refresh, jud);
        float low = n >= 10 ? FrameStats.onePercentLowFps(frames, n) : Float.NaN;
        float share = target > 0 ? GameStats.onPace(frames, n, 60, 1000f / target) : Float.NaN;
        int cause = Float.isNaN(game) ? -1 : GameStats.cause(thermal, -1, Float.isNaN(share) ? 1f : share, 1000f / game, pn > 2 ? pace[2] : -1, pn > 3 ? pace[3] : -1, pn > 4 ? (int) pace[4] : -1, pn > 5 ? pace[5] : -1);
        return GameStats.figures(game, pn > 1 ? pace[1] : Float.NaN, target, j ? jud[0] : Float.NaN, j ? jud[2] : Float.NaN, low, cause);
    }
}
