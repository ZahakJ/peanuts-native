package dev.peanuts.overlay;

import android.os.IBinder;
import android.os.Parcel;

/**
 * PEANUTS(plus): frames.json's text handed straight to Tandem, over the binder of the GameKeepAlive service the game already binds (GameActivity.tandemKeepBind), so
 * Tandem's Monitor reads the game's own frames without Shizuku or root (Android keeps one app out of another's files). Tandem's side is its monitor/GameFeed.kt.
 * Protocol 1: a one-way call FIRST_CALL_TRANSACTION with the interface token "io.github.zahakj.tandem.GameFeed", this side's version (int) and the text (string,
 * GameStats.framesJson2's schema 2; a later version may add fields, the reader ignores what it doesn't know). A Tandem without the feed (its binder a plain Binder)
 * answers nothing and changes nothing; a dead binder is dropped until the binding brings a new one. One-way: the game's writer thread never waits on Tandem
 */
public final class TandemFeed {
    private static final String DESCRIPTOR = "io.github.zahakj.tandem.GameFeed";
    private static final int TX_PUSH = IBinder.FIRST_CALL_TRANSACTION, VERSION = 1;
    private static volatile IBinder tandem;

    private TandemFeed() {}

    /** The GameKeepAlive binding connected ({@code b}) or went ({@code null}) */
    public static void attach(IBinder b) { tandem = b; }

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
}
