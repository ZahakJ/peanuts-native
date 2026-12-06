// PEANUTS: a test of the fork's own classes (Peanuts Local: the room lines the host reports)
package dev.peanuts.local;

/** RoomState on the JVM (no argument; prints "ok" or throws) */
public final class RoomStateJvmTest {
    private static void eq(Object got, Object want, String what) {
        if (got == null ? want != null : !got.equals(want)) throw new AssertionError(what + ": got " + got + ", want " + want);
    }

    public static void main(String[] args) {
        // The host's open room with two players
        RoomState h = RoomState.parse("v=1\nrole=host\nphase=open\nport=47600\nmax=8\ncount=2\nself=0\n"
                + "node=0\t169.254.61.1\tLena\nnode=1\t169.254.61.2\tSam ü\n");
        eq(h.present, true, "host present");
        eq(h.host, true, "host role");
        eq(h.phase, RoomState.OPEN, "host phase");
        eq(h.inRoom(), true, "host in room");
        eq(h.port, 47600, "port");
        eq(h.max, 8, "max");
        eq(h.count, 2, "count");
        eq(h.self, 0, "self");
        eq(h.nodes.size(), 2, "nodes");
        eq(h.nodes.get(0).isHost(), true, "node 0 is the host");
        eq(h.node(1).name, "Sam ü", "UTF-8 name");
        eq(h.node(1).address, "169.254.61.2", "address");
        eq(h.reason, 0, "no reason while open");

        // A station that joined; nodes come back ordered by index whatever the line order
        RoomState s = RoomState.parse("v=1\nrole=station\nphase=joined\nport=47600\nmax=8\ncount=3\nself=2\n"
                + "node=2\t169.254.7.3\tKim\nnode=0\t169.254.7.1\tLena\nnode=1\t169.254.7.2\t\n");
        eq(s.host, false, "station role");
        eq(s.inRoom(), true, "station in room");
        eq(s.nodes.get(0).index, 0, "ordered 0");
        eq(s.nodes.get(2).index, 2, "ordered 2");
        eq(s.node(1).name, "", "empty name kept");

        // Left, with the module's reason
        RoomState l = RoomState.parse("v=1\nrole=station\nphase=left\nreason=5\nport=47600\nmax=0\ncount=0\nself=-1\n");
        eq(l.phase, RoomState.LEFT, "left");
        eq(l.reason, 5, "reason");
        eq(l.inRoom(), false, "not in a room after leaving");

        // No co-op node, or nothing readable
        eq(RoomState.parse("") == RoomState.NONE, true, "empty is NONE");
        eq(RoomState.parse(null) == RoomState.NONE, true, "null is NONE");
        eq(RoomState.parse("garbage\n=\nx") == RoomState.NONE, true, "garbage is NONE");

        // Lines that do not fit are skipped, unknown keys too; a number out of range is not bent into range
        RoomState w = RoomState.parse("v=1\nrole=host\nphase=sideways\nreason=9\nport=99999\nmax=12\ncount=-3\nself=40\nfuture=1\n"
                + "node=9\t1.2.3.4\tToo far\nnode=x\t1.2.3.4\tNo index\nnode=3\nnode=4\t169.254.1.5\tTab\tin name\n");
        eq(w.phase, RoomState.NONE_PHASE, "unknown phase");
        eq(w.reason, 0, "reason only with left");
        eq(w.port, 0, "port out of range skipped");
        eq(w.max, 0, "max out of range skipped");
        eq(w.count, 0, "count out of range skipped");
        eq(w.self, -1, "self out of range skipped");
        eq(w.nodes.size(), 1, "only the node line that fits");
        eq(w.node(4).name, "Tab\tin name", "the name is the rest of the line");
        System.out.println("ok");
    }
}
