package dev.peanuts.ui;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.List;
import java.util.function.ToDoubleFunction;

/**
 * The pop-ups' queue ({@link Popups} shows them): up to four on screen (Settings › App › Pop-ups at once can make it two or one), the newest nearest the
 * screen's edge, up to 32 waiting, a 33rd left out. One comes in or one goes at a time, and only while nothing moves, so every move plays out (MOVE_MS).
 * Each stays its time plus the time of its two moves. A pop-up with a key takes the place of the one with the same key, on screen or waiting: its text,
 * and its time starts again. Plain Java, no Android: peanuts/tests/test_popups.py runs PopupQueueJvmTest on it.
 */
public final class PopupQueue {
    public static final int MOVE_MS = 330, ON_SCREEN = 4, WAITING = 32;

    public enum Kind { INFO, SUCCESS, WARNING }

    public static final class Item {
        public Kind kind;
        public String text;
        public final String key;
        long ms, until;   // its time on screen; when it is up, once it came in
        boolean leaving;
        Item(Kind kind, String text, String key, long ms) { this.kind = kind; this.text = text; this.key = key; this.ms = ms; }
        public boolean leaving() { return leaving; }
    }

    /** A move: a pop-up comes in (in) or goes */
    public static final class Step {
        public final Item item;
        public final boolean in;
        Step(Item item, boolean in) { this.item = item; this.in = in; }
    }

    private final List<Item> shown = new ArrayList<>();   // oldest first
    private final ArrayDeque<Item> waiting = new ArrayDeque<>();
    private boolean moving;

    /**
     * A new pop-up for ms on screen. Returns the pop-up on screen whose text it took (same key: the caller shows the new text, its time starts again);
     * null when it waits, took a waiting one's place, or was left out (32 waiting)
     */
    public Item push(Kind kind, String text, String key, long ms, long now) {
        if (key != null) {
            for (Item i : shown) if (!i.leaving && key.equals(i.key)) { i.kind = kind; i.text = text; i.ms = ms; i.until = now + ms + 2L * MOVE_MS; return i; }
            for (Item i : waiting) if (key.equals(i.key)) { i.kind = kind; i.text = text; i.ms = ms; return null; }
        }
        if (waiting.size() < WAITING) waiting.add(new Item(kind, text, key, ms));
        return null;
    }

    /**
     * The next move, null for none: while nothing moves, a waiting one comes in when there is room for it (max on screen), else the first one whose time
     * is up goes. Then nothing else moves until {@link #still}
     */
    public Step next(long now, int max) {
        if (moving) return null;
        if (!waiting.isEmpty() && shown.size() < max) {
            Item i = waiting.poll();
            i.until = now + i.ms + 2L * MOVE_MS;
            shown.add(i);
            moving = true;
            return new Step(i, true);
        }
        for (Item i : shown) if (!i.leaving && now >= i.until) { i.leaving = true; moving = true; return new Step(i, false); }
        return null;
    }

    /** A pop-up that went is off the screen: the others close up */
    public void gone(Item i) { shown.remove(i); }

    /** The moves ended */
    public void still() { moving = false; }

    public boolean moving() { return moving; }

    /** When the next one's time is up, Long.MAX_VALUE when none is on screen */
    public long wake() {
        long w = Long.MAX_VALUE;
        for (Item i : shown) if (!i.leaving) w = Math.min(w, i.until);
        return w;
    }

    /** The pop-ups on screen, oldest first (one going among them) */
    public List<Item> shown() { return new ArrayList<>(shown); }

    public int waiting() { return waiting.size(); }

    public boolean idle() { return shown.isEmpty() && waiting.isEmpty(); }

    /**
     * How far a pop-up on screen sits from the first place at the edge: the heights of the newer ones (height: a pop-up's height) and gap between each.
     * One going keeps its place, and the others do not count it
     */
    public float offset(Item it, ToDoubleFunction<Item> height, float gap) {
        float y = 0;
        for (int k = shown.size() - 1; k >= 0; k--) {
            Item i = shown.get(k);
            if (i == it) return y;
            if (!i.leaving) y += (float) height.applyAsDouble(i) + gap;
        }
        return y;
    }

    /**
     * The text on two lines when it is wider than room (width: a text's width): it breaks at the last space that leaves the first line at most three
     * quarters of the text's width, so the second line is never a stub. Text with no space stays as it is (the view breaks it)
     */
    public static String wrap(String text, float room, ToDoubleFunction<String> width) {
        double all = width.applyAsDouble(text);
        if (all <= room) return text;
        double most = Math.min(room, all * 0.75);
        int at = -1;
        for (int s = text.indexOf(' '); s > 0; s = text.indexOf(' ', s + 1)) {
            if (at >= 0 && width.applyAsDouble(text.substring(0, s)) > most) break;
            at = s;
        }
        return at < 0 ? text : text.substring(0, at) + "\n" + text.substring(at + 1);
    }
}
