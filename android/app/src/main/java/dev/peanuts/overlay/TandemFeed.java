package dev.peanuts.overlay;

import android.app.Activity;
import android.os.Binder;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.Parcel;

import java.lang.ref.WeakReference;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * PEANUTS(plus): the game's link with Tandem, over the binder of the GameKeepAlive service the game already binds (GameActivity.tandemKeepBind). Tandem's side is
 * its monitor/GameFeed.kt. Every call carries the interface token "io.github.zahakj.tandem.GameFeed" and the sender's version; either side may be older, and
 * a call the other side doesn't know does nothing.
 * <ul>
 * <li>TX_PUSH (one-way, to Tandem): frames.json's text (GameStats.framesJson2's schema 2), as often as the file is written, so Tandem's Monitor reads the
 *     game's own frames without Shizuku or root (Android keeps one app out of another's files).</li>
 * <li>TX_HELLO (one-way, to Tandem, version 2): this game's own binder ({@link Game}), on which Tandem asks for the second screen to be shown or put away
 *     (TX_SCREEN): the same as the four-finger tap (Companion.toggleScreen), so Tandem's bottom screen (its companion, an app opened there such as Discord)
 *     can be seen while the game runs, and the game's own bottom screen comes back when the player goes back to it.</li>
 * </ul>
 * One-way pushes: the game's writer thread never waits on Tandem. A dead binder is dropped until the binding brings a new one
 */
public final class TandemFeed {
    static final String DESCRIPTOR = "io.github.zahakj.tandem.GameFeed";
    private static final int TX_PUSH = IBinder.FIRST_CALL_TRANSACTION, TX_HELLO = IBinder.FIRST_CALL_TRANSACTION + 3, VERSION = 2;
    /** On {@link Game}: int want (-1 ask, 0 away, 1 shown); the reply's int: -1 no second screen to change now, 0 away, 1 shown */
    static final int TX_SCREEN = IBinder.FIRST_CALL_TRANSACTION;
    private static volatile IBinder tandem;
    private static volatile WeakReference<Activity> game = new WeakReference<>(null);
    private static final Game self = new Game();

    private TandemFeed() {}

    /** The GameKeepAlive binding connected ({@code b}, for the game screen {@code a}) or went ({@code null}) */
    public static void attach(IBinder b, Activity a) {
        tandem = b;
        if (a != null) game = new WeakReference<>(a);
        if (b == null) return;
        Parcel p = Parcel.obtain();
        try {
            p.writeInterfaceToken(DESCRIPTOR);
            p.writeInt(VERSION);
            p.writeStrongBinder(self);
            b.transact(TX_HELLO, p, null, IBinder.FLAG_ONEWAY);
        } catch (Exception ignored) {
        } finally {
            p.recycle();
        }
    }

    public static void attach(IBinder b) { attach(b, null); }

    /** One frames.json text to Tandem, when it is bound: on FramesFile's thread, as often as the file is written */
    static void push(String json) {
        IBinder b = tandem;
        if (b == null) return;
        Parcel p = Parcel.obtain();
        try {
            p.writeInterfaceToken(DESCRIPTOR);
            p.writeInt(VERSION);
            p.writeString(json);
            b.transact(TX_PUSH, p, null, IBinder.FLAG_ONEWAY);
        } catch (Exception e) {
            if (!b.isBinderAlive() && tandem == b) tandem = null;   // Tandem's process went: the binding reconnects with a new binder
        } finally {
            p.recycle();
        }
    }

    /** The game's side: Tandem asks for the second screen (only Tandem's own uid is answered) */
    private static final class Game extends Binder {
        private final Handler main = new Handler(Looper.getMainLooper());

        @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) {
            if (code != TX_SCREEN) return false;
            try { data.enforceInterface(DESCRIPTOR); } catch (SecurityException e) { return false; }
            String[] pk = null;
            try { Activity a = game.get(); if (a != null) pk = a.getPackageManager().getPackagesForUid(getCallingUid()); } catch (RuntimeException ignored) {}
            boolean tandemCalls = false;
            if (pk != null) for (String s : pk) if ("io.github.zahakj.tandem".equals(s)) tandemCalls = true;
            if (!tandemCalls) return false;
            data.readInt();   // Tandem's version
            final int want = data.readInt();
            final AtomicInteger state = new AtomicInteger(-1);
            final CountDownLatch done = new CountDownLatch(1);
            main.post(() -> {
                try {
                    Activity a = game.get();
                    if (a != null && !a.isFinishing()) {
                        Boolean shown = dev.peanuts.Companion.screenShown(a);
                        if (shown != null && want >= 0 && shown != (want == 1)) shown = dev.peanuts.Companion.toggleScreen(a);
                        state.set(shown == null ? -1 : shown ? 1 : 0);
                    }
                } catch (RuntimeException ignored) {
                } finally { done.countDown(); }
            });
            try { done.await(1500, TimeUnit.MILLISECONDS); } catch (InterruptedException ignored) {}
            if (reply != null) reply.writeInt(state.get());
            return true;
        }
    }
}
