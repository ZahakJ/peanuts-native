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
 * PEANUTS(plus): &lt;app files&gt;/ctl/frames.json, the game's honest frame figures for another app's monitor (Tandem's bottom screen), once a second while a
 * game runs: {"schema":1, "written":epoch ms, "game_fps", "display_fps", "target_fps", "judder_ms", "off_cadence", "one_low_fps", "bottleneck"}; a figure not
 * known is left out. Written whole to a temporary file renamed over the old one. It reads the rings and figures the replay keeps anyway (Bridge.frameTimes,
 * shownTimes, paceStats) on a background thread of its own at low priority: no GPU work, nothing on the game's threads
 */
public final class FramesFile {
    private static final int WINDOW = 240;
    private static HandlerThread thread;
    private static Handler handler;
    private static int writes;
    private static final float[] frames = new float[WINDOW], shown = new float[WINDOW], pace = new float[8], jud = new float[3];

    private FramesFile() {}

    public static synchronized void start(Context c) {
        if (thread != null) return;
        final Context app = c.getApplicationContext();
        thread = new HandlerThread("frames-json", Process.THREAD_PRIORITY_BACKGROUND);
        thread.start();
        handler = new Handler(thread.getLooper());
        handler.post(new Runnable() {
            @Override public void run() {
                try { write(app); } catch (Throwable e) { /* nothing to show now */ }   // never let one bad tick end the loop
                finally {
                    Handler h = handler;
                    if (h != null) h.postDelayed(this, 1000);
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

    private static void write(Context c) {
        File ext = c.getExternalFilesDir(null);
        if (ext == null) return;
        int n = Math.min(Bridge.frameTimes(frames), WINDOW), sn = Math.min(Bridge.shownTimes(shown), WINDOW), pn = Bridge.paceStats(pace);
        int thermal = -1; float headroom = Float.NaN;
        PowerManager pm = (PowerManager) c.getSystemService(Context.POWER_SERVICE);
        if (pm != null) thermal = pm.getCurrentThermalStatus();
        String json = json(System.currentTimeMillis(), frames, n, shown, sn, pace, pn, GameStats.throttle(thermal, headroom, Float.NaN));
        if (++writes % 30 == 0) Bridge.frameLog(json);   // the game's log too, every 30 s (checked against the pace lines)
        File dir = new File(ext, "ctl"), f = new File(dir, "frames.json"), tmp = new File(dir, "frames.json.tmp");
        try {
            dir.mkdirs();
            try (FileOutputStream o = new FileOutputStream(tmp)) { o.write(json.getBytes(StandardCharsets.UTF_8)); }
            if (!tmp.renameTo(f)) tmp.delete();
        } catch (IOException e) { tmp.delete(); }
    }

    /** The file's text from the rings and figures (GameStats.framesJson has the format and its JVM test) */
    static String json(long now, float[] frames, int n, float[] shownMs, int sn, float[] pace, int pn, int thermal) {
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
        return GameStats.framesJson(now, game, pn > 1 ? pace[1] : Float.NaN, target, j ? jud[0] : Float.NaN, j ? jud[2] : Float.NaN, low, cause);
    }
}
