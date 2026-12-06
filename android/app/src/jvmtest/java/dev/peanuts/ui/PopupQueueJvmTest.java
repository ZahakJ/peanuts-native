// PEANUTS: PopupQueue on the JVM (peanuts/tests/test_popups.py); prints "ok" or throws
package dev.peanuts.ui;

import dev.peanuts.ui.PopupQueue.Item;
import dev.peanuts.ui.PopupQueue.Kind;
import dev.peanuts.ui.PopupQueue.Step;

public final class PopupQueueJvmTest {
    private static void eq(Object want, Object got) {
        if (!String.valueOf(want).equals(String.valueOf(got))) throw new AssertionError("\nwant: " + want + "\n got: " + got);
    }

    private static void yes(boolean b, String what) { if (!b) throw new AssertionError(what); }

    private static final int M = PopupQueue.MOVE_MS;

    public static void main(String[] a) {
        // one pop-up: it comes in, nothing else moves until the move ended, and it goes after its time and its two moves
        PopupQueue q = new PopupQueue();
        eq(null, q.push(Kind.INFO, "Second screen hidden", "screen", 3000, 0));
        Step s = q.next(0, 4);
        yes(s != null && s.in && s.item.text.equals("Second screen hidden"), "it comes in");
        eq(null, q.next(0, 4));
        q.still();
        eq(3000 + 2 * M, q.wake());
        eq(null, q.next(3000 + 2 * M - 1, 4));
        s = q.next(3000 + 2 * M, 4);
        yes(s != null && !s.in && s.item.leaving(), "its time is up: it goes");
        eq(Long.MAX_VALUE, q.wake());
        eq(1, q.shown().size());   // still on screen while it goes
        q.gone(s.item);
        q.still();
        yes(q.idle(), "nothing left");

        // the same key on screen takes its place: new text, its time starts again, nothing more comes in
        q = new PopupQueue();
        q.push(Kind.INFO, "Second screen hidden", "screen", 3000, 0);
        q.next(0, 4);
        q.still();
        Item same = q.push(Kind.INFO, "Second screen back", "screen", 3000, 2000);
        yes(same != null && same.text.equals("Second screen back"), "the one on screen shows the new text");
        eq(2000 + 3000 + 2 * M, q.wake());
        eq(0, q.waiting());
        eq(null, q.next(4000, 4));
        // a key waiting takes the waiting one's place
        q.push(Kind.INFO, "amiibo set: Mario", "amiibo", 3000, 4000);
        eq(null, q.push(Kind.SUCCESS, "amiibo set: Link", "amiibo", 3000, 4000));
        eq(1, q.waiting());
        s = q.next(4000, 4);
        eq("amiibo set: Link", s.item.text);
        eq(Kind.SUCCESS, s.item.kind);
        q.still();
        // no key: each its own
        q.push(Kind.INFO, "Mia joined", null, 3000, 4000);
        q.push(Kind.INFO, "Mia joined", null, 3000, 4000);
        eq(2, q.waiting());

        // up to four on screen, one at a time; a fifth waits until one went
        q = new PopupQueue();
        for (int i = 1; i <= 5; i++) q.push(Kind.INFO, "n" + i, null, 3000, 0);
        long t = 0;
        for (int i = 1; i <= 4; i++) {
            s = q.next(t, PopupQueue.ON_SCREEN);
            eq("n" + i, s.item.text);
            t += M;
            q.still();
        }
        eq(null, q.next(t, PopupQueue.ON_SCREEN));
        eq(1, q.waiting());
        s = q.next(3000 + 2 * M, PopupQueue.ON_SCREEN);
        eq("n1", s.item.text);   // the oldest goes first
        yes(!s.in, "it goes");
        eq(null, q.next(3000 + 2 * M, PopupQueue.ON_SCREEN));   // while it goes, nothing comes in
        q.gone(s.item);
        q.still();
        s = q.next(3000 + 3 * M, PopupQueue.ON_SCREEN);
        yes(s.in && s.item.text.equals("n5"), "then the fifth comes in");
        q.still();

        // One at a time (the setting): the second waits for the first to go
        q = new PopupQueue();
        q.push(Kind.INFO, "a", null, 2000, 0);
        q.push(Kind.INFO, "b", null, 2000, 0);
        q.next(0, 1);
        q.still();
        eq(null, q.next(100, 1));
        s = q.next(2000 + 2 * M, 1);
        yes(!s.in && s.item.text.equals("a"), "a goes");
        q.gone(s.item);
        q.still();
        eq("b", q.next(2000 + 3 * M, 1).item.text);

        // 32 waiting, a 33rd is left out
        q = new PopupQueue();
        for (int i = 0; i < 40; i++) q.push(Kind.INFO, "x" + i, null, 3000, 0);
        eq(PopupQueue.WAITING, q.waiting());

        // places: the newest at the edge (0), each older one past the newer ones and a gap; one going keeps its place and the others close up after it
        q = new PopupQueue();
        q.push(Kind.INFO, "old", null, 1000, 0);
        q.push(Kind.INFO, "two lines\nof text", null, 5000, 0);
        q.push(Kind.INFO, "new", null, 5000, 0);
        for (int i = 0; i < 3; i++) { q.next(0, 4); q.still(); }
        java.util.List<Item> on = q.shown();
        java.util.function.ToDoubleFunction<Item> h = i -> i.text.contains("\n") ? 64 : 32;
        eq(0.0, q.offset(on.get(2), h, 1));
        eq(33.0, q.offset(on.get(1), h, 1));
        eq(98.0, q.offset(on.get(0), h, 1));
        s = q.next(1000 + 2 * M, 4);
        eq("old", s.item.text);
        eq(98.0, q.offset(on.get(0), h, 1));
        s = q.next(5000 + 2 * M, 4);
        eq(null, s);   // nothing goes while one goes
        q.gone(on.get(0));
        q.still();
        s = q.next(5000 + 2 * M, 4);
        eq("two lines\nof text", s.item.text);   // the next oldest
        eq(0.0, q.offset(on.get(2), h, 1));   // the newest keeps the edge
        eq(33.0, q.offset(on.get(1), h, 1));   // one going keeps its place

        // two lines only when the text is wider than the room, never a stub of a second line
        java.util.function.ToDoubleFunction<String> w = x -> x.length() * 10.0;
        eq("Second screen hidden", PopupQueue.wrap("Second screen hidden", 400, w));
        eq("Second screen hidden. Four-finger\ntap to show it.", PopupQueue.wrap("Second screen hidden. Four-finger tap to show it.", 400, w));
        String two = PopupQueue.wrap("Second screen hidden. Four-finger tap to show it.", 1000 * 10, w);
        eq("Second screen hidden. Four-finger tap to show it.", two);
        String nar = PopupQueue.wrap("aaaa bbbb cccc dddd eeee ffff gggg hhhh", 380, w);   // 390 wide: the first line at most three quarters
        yes(nar.indexOf('\n') * 10 <= 390 * 0.75 && nar.length() - nar.indexOf('\n') - 1 >= 39 / 4, nar);
        eq("Supercalifragilistic", PopupQueue.wrap("Supercalifragilistic", 100, w));   // no space: the view breaks it
        System.out.println("ok");
    }
}
