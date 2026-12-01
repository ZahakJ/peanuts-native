package dev.nxnative.android;

import android.content.Context;
import android.content.SharedPreferences;
import android.net.Uri;
import android.view.View;
import android.widget.CheckBox;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.TextView;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.List;

/**
 * Lossless Scaling frame generation (LSFG): the user's own Lossless.dll and the settings. The DLL is never part of the APK: the launcher looks for it in a few known places on
 * the phone's storage (it has All files access), takes the first it finds, and keeps a copy in the app's private files; the user can also pick it by hand. The host reads
 * the copy (DM_LSFG_DLL) and the settings (DM_LSFG*), and takes changes made while the game runs through Native.frameGenSet.
 */
final class Lsfg {
    private Lsfg() {}

    /** The places looked in, in order; then the app's own folders */
    static final String[] KNOWN = {"/storage/emulated/0/Documents/Emulation/bios/Lossless.dll", "/storage/emulated/0/Switch2/Lossless.dll", "/storage/emulated/0/Download/Lossless.dll"};
    static final int[] MULTS = {2, 3, 4}, TARGETS = {0, 60, 90, 120}, FLOWS = {25, 50, 75, 100};

    static File privateCopy(Context c) { return new File(c.getFilesDir(), "lsfg/Lossless.dll"); }

    private static SharedPreferences prefs(Context c) { return Prefs.of(c); }
    // PEANUTS(plus): a game's own choice (Game settings > Frame generation): GAME_SETTINGS (the default) follows Settings, 0 off, 2..4 on at that many frames per game
    // frame. The game's process sets game at its start, so on() and multiplier() there (the env, the in-game panel) are that game's; the launcher's own screen has none
    static final int GAME_SETTINGS = -1;
    static String game;
    // Without a choice of the game's own, its recommendation (game.tsv recommend framegen=off|2x|3x|4x, Recommend.FRAMEGEN), else Settings'
    static int gameMode(Context c, String titleId) { return titleId == null ? GAME_SETTINGS : prefs(c).getInt(Prefs.gameKey("lsfg_mode", titleId), recMode(c, titleId)); }
    static boolean ownMode(Context c, String titleId) { return titleId != null && prefs(c).contains(Prefs.gameKey("lsfg_mode", titleId)); }
    static int recMode(Context c, String titleId) {
        int i = Recommend.index(Recommend.FRAMEGEN_VALUES, Prefs.rec(c, titleId, Recommend.FRAMEGEN));
        return i < 0 ? GAME_SETTINGS : i == 0 ? 0 : i + 1;
    }
    /** The mode in a recommend row's words (Recommend.FRAMEGEN_VALUES): Settings' own when the game follows Settings */
    static String modeWord(Context c, String titleId) {
        int m = gameMode(c, titleId);
        if (m == GAME_SETTINGS) m = globalOn(c) ? globalMultiplier(c) : 0;
        return m <= 0 ? "off" : m + "x";
    }
    /** Frame generation is on by a choice the player made (the game's own, or Settings' switch the game follows), not by the recommendation alone */
    static boolean chosen(Context c, String titleId) { return ownMode(c, titleId) || gameMode(c, titleId) == GAME_SETTINGS && globalOn(c); }
    static void gameMode(Context c, String titleId, int mode) { prefs(c).edit().putInt(Prefs.gameKey("lsfg_mode", titleId), mode).commit(); }
    static boolean globalOn(Context c) { return prefs(c).getBoolean("lsfg", false); }
    static int globalMultiplier(Context c) { return prefs(c).getInt("lsfg_mult", 2); }
    static boolean on(Context c) { int m = gameMode(c, game); return m == GAME_SETTINGS ? globalOn(c) : m > 0; }
    static int multiplier(Context c) { int m = gameMode(c, game); return m >= 2 ? m : globalMultiplier(c); }
    /** The in-game panel's switch and multiplier: into the game's own choice when it has one, else into Settings */
    private static void setOn(Context c, boolean v) { if (gameMode(c, game) != GAME_SETTINGS) gameMode(c, game, v ? Math.max(2, globalMultiplier(c)) : 0); else prefs(c).edit().putBoolean("lsfg", v).commit(); }
    private static void setMultiplier(Context c, int v) { if (gameMode(c, game) >= 2) gameMode(c, game, v); else prefs(c).edit().putInt("lsfg_mult", v).commit(); }
    /** Game settings' value line for a game's choice */
    static String gameLabel(Context c, String titleId) {
        int m = gameMode(c, titleId);
        return m == GAME_SETTINGS ? "As in Settings (" + (globalOn(c) ? globalMultiplier(c) + "x" : "Off") + ")" : m == 0 ? "Off" : m + "x (generated frames)" + (present(c) ? "" : ": needs your Lossless.dll");
    }
    static int target(Context c) { return prefs(c).getInt("lsfg_target", 0); }
    /** Motion estimation resolution, % of the picture: 50 by default (at 1280x720 on an Adreno 740, 3x at the game's own 33 fps where 100 % was not worth one
     *  generated frame). The old Auto (0) was the full size: read as 100 */
    static int flow(Context c) { int v = prefs(c).getInt("lsfg_flow", 50); return v <= 0 ? 100 : v; }

    /** Where the DLL in use came from (for the main screen and the log) */
    static String note = "";

    private static boolean looksLikeDll(File f) {
        if (!f.isFile() || f.length() < 100_000) return false;
        try (InputStream in = new FileInputStream(f)) { return in.read() == 'M' && in.read() == 'Z'; } catch (IOException | SecurityException e) { return false; }
    }

    private static void copy(InputStream in, File to) throws IOException {
        File dir = to.getParentFile();
        if (dir != null && !dir.isDirectory() && !dir.mkdirs()) throw new IOException("cannot create " + dir);
        File tmp = new File(to.getPath() + ".part");
        try (OutputStream out = new FileOutputStream(tmp)) {
            byte[] b = new byte[1 << 16]; int n;
            while ((n = in.read(b)) > 0) out.write(b, 0, n);
        }
        if (!tmp.renameTo(to)) throw new IOException("cannot replace " + to);
    }

    /** PEANUTS(plus): whether a DLL is in a known place or was picked before (no copy made: for the labels) */
    static boolean present(Context c) {
        if (looksLikeDll(privateCopy(c))) return true;
        for (String p : KNOWN) if (looksLikeDll(new File(p))) return true;
        File ext = c.getExternalFilesDir(null);
        return ext != null && looksLikeDll(new File(ext, "Lossless.dll"));
    }

    /** The DLL to use: the first known place that has one (copied into private files when the copy differs from it), else an earlier copy. Null = none. */
    static File find(Context c) {
        File copy = privateCopy(c);
        File ext = c.getExternalFilesDir(null);
        String[] where = ext != null ? new String[KNOWN.length + 1] : KNOWN;
        if (ext != null) { System.arraycopy(KNOWN, 0, where, 0, KNOWN.length); where[KNOWN.length] = new File(ext, "Lossless.dll").getPath(); }
        for (String p : where) {
            File f = new File(p);
            if (!looksLikeDll(f)) continue;
            try {
                if (!copy.isFile() || copy.length() != f.length() || copy.lastModified() != f.lastModified()) {
                    try (InputStream in = new FileInputStream(f)) { copy(in, copy); }
                    copy.setLastModified(f.lastModified());
                }
                note = "Lossless.dll from " + p;
                return copy;
            } catch (IOException | SecurityException e) {
                note = "Lossless.dll at " + p + " could not be copied: " + e.getMessage();
            }
        }
        if (looksLikeDll(copy)) { note = "Lossless.dll: the copy picked earlier"; return copy; }
        if (note.isEmpty() || !note.contains("could not")) note = "Lossless.dll not found (looked in Documents/Emulation/bios, Switch2, Download and the app's files)";
        return null;
    }

    /** The manual pick (the fallback when it is in none of the known places): copied into private files. Null = done, else the error. */
    static String install(Context c, Uri uri) {
        try (InputStream in = c.getContentResolver().openInputStream(uri)) {
            if (in == null) return "cannot open " + uri;
            copy(in, privateCopy(c));
        } catch (IOException | SecurityException e) { return e.getMessage(); }
        if (!looksLikeDll(privateCopy(c))) { privateCopy(c).delete(); return "that file is not a Windows DLL"; }
        note = "Lossless.dll: picked by hand";
        return null;
    }

    /** The host's switches for a run (env.txt lines come after these and win) */
    static void env(Context c, List<String> env) {
        File dll = find(c);
        if (dll != null) env.add("DM_LSFG_DLL=" + dll.getPath());
        // PEANUTS(plus): a recommendation alone turns it on only with a Lossless.dll found: without one the player never asked for it, and the host would say it is missing
        env.add("DM_LSFG=" + (on(c) && (dll != null || chosen(c, game)) ? 1 : 0));
        env.add("DM_LSFG_MULT=" + multiplier(c));
        env.add("DM_LSFG_TARGET=" + target(c));
        env.add("DM_LSFG_FLOW=" + flow(c));
    }

    private static RadioGroup choice(Context c, int[] values, int current, String[] labels, java.util.function.IntConsumer pick) {
        RadioGroup g = new RadioGroup(c);
        g.setOrientation(LinearLayout.HORIZONTAL);
        for (int i = 0; i < values.length; i++) {
            RadioButton b = new RadioButton(c);
            b.setText(labels[i]);
            b.setId(1000 + i);
            g.addView(b);
            if (values[i] == current) b.setChecked(true);
        }
        g.setOnCheckedChangeListener((gr, id) -> pick.accept(values[id - 1000]));
        return g;
    }

    /** The settings rows (main screen dialog and the in-game panel); apply runs after each change (in game: Native.frameGenSet). Returns the status line (null without LSFG in this build) */
    static TextView rows(Context c, LinearLayout box, String status, Runnable apply) {
        TextView head = new TextView(c);
        head.setText("Frame generation (Lossless Scaling, your own Lossless.dll)");
        head.setPadding(0, 24, 0, 0);
        box.addView(head);
        if (!BuildConfig.NX_LSFG) { TextView t = new TextView(c); t.setText(dev.peanuts.smooth.DevView.panel(c, "Not in this build (built with -PnxLsfg=false)."));   /* PEANUTS: Developer view off: player words */ box.addView(t); return null; }
        // The options only where they apply: everything below the switch only with frame generation on; the frames per game frame only with a fixed rate (with a
        // target the multiplier follows the target)
        LinearLayout opts = new LinearLayout(c), fixed = new LinearLayout(c);
        opts.setOrientation(LinearLayout.VERTICAL); fixed.setOrientation(LinearLayout.VERTICAL);
        Runnable vis = () -> { opts.setVisibility(on(c) ? View.VISIBLE : View.GONE); fixed.setVisibility(target(c) == 0 ? View.VISIBLE : View.GONE); };
        CheckBox on = new CheckBox(c);
        on.setText("Frame generation (LSFG)");
        on.setChecked(on(c));
        on.setOnCheckedChangeListener((b, v) -> { setOn(c, v); vis.run(); apply.run(); });
        box.addView(on);
        TextView st = new TextView(c);
        st.setText(status);
        st.setTextSize(12);
        box.addView(st);
        TextView l2 = new TextView(c); l2.setText("Target frame rate"); opts.addView(l2);
        opts.addView(choice(c, TARGETS, target(c), new String[]{"Fixed", "60", "90", "120"}, v -> { prefs(c).edit().putInt("lsfg_target", v).commit(); vis.run(); apply.run(); }));
        TextView l1 = new TextView(c); l1.setText("Frames per game frame"); fixed.addView(l1);
        fixed.addView(choice(c, MULTS, multiplier(c), new String[]{"2x", "3x", "4x"}, v -> { setMultiplier(c, v); apply.run(); }));
        opts.addView(fixed);
        TextView l3 = new TextView(c); l3.setText("Motion estimation resolution (lower is faster)"); opts.addView(l3);
        opts.addView(choice(c, FLOWS, flow(c), new String[]{"25%", "50%", "75%", "100%"}, v -> { prefs(c).edit().putInt("lsfg_flow", v).commit(); apply.run(); }));
        TextView mode = new TextView(c);   // Eden ports only the performance shader set (lossless_dll.h PerformanceShader); the quality set would need its own chain
        mode.setText(dev.peanuts.smooth.DevView.panel(c, "Mode: performance (the only shader set Eden's LSFG uses)"));   // PEANUTS: Developer view off: player words
        mode.setTextSize(12);
        opts.addView(mode);
        box.addView(opts);
        vis.run();
        return st;
    }

    static void push(Context c) {
        boolean enabled = on(c);
        dev.peanuts.display.RunningDisplayMode.beforeFrameGeneration(c, enabled);   // PEANUTS: release the window request before enabling FG
        Native.frameGenSet(enabled, multiplier(c), target(c), flow(c));
    }
}
