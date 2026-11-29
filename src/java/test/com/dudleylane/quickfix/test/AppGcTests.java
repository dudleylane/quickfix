package com.dudleylane.quickfix.test;

import java.util.HashMap;
import java.util.Map;

/**
 * A logged-on poll()-driven acceptor dropped while a peer is still logged on, then collected, so that its
 * ~SocketAcceptor runs onLogout on the application from the acceptor's own finalizer (#204). On master the
 * application's native director was freed first by its own finalizer -- Java does not order a cycle's
 * finalizers -- and onLogout read a freed director (a heap-use-after-free in FIX::Session::disconnect that
 * SIGSEGVs the JVM). The fix is a use count on the Application proxy that defers its native delete until no
 * transport made with it still has a native peer, so the collection is clean and leak-free. Each case runs
 * AppGcChild in a JVM of its own, so a crash is a failure here rather than the end of the suite.
 */
public class AppGcTests {
    static Map<String, String> run(String mode) throws Exception {
        CallbackErrorTests.Result result = CallbackErrorTests.child(AppGcChild.class, mode);
        Check.equal(0, result.status(), mode + ": status (a crash is non-zero); output:\n" + result.output());
        Map<String, String> lines = new HashMap<>();
        for (String line : result.output().split("\n")) {
            int equals = line.indexOf('=');
            if (equals > 0) {
                lines.put(line.substring(0, equals), line.substring(equals + 1));
            }
        }
        Check.equal("true", lines.get("end"), mode + ": got to the end; output:\n" + result.output());
        return lines;
    }

    // A dropped logged-on acceptor collects cleanly: every session logs out from the destructor on a live
    // application and deregisters, with no leak.
    static void collectedCleanly(String mode) throws Exception {
        Map<String, String> lines = run(mode);
        String n = lines.get("acceptors");
        Check.equal(n, lines.get("logon"), mode + ": all logged on");
        Check.equal(n, lines.get("logout"), mode + ": all logged out from the destructor");
        Check.equal("0", lines.get("registered"), mode + ": all sessions deregistered");
    }

    // The #204 case: an application that refers to its transport, dropped while logged on.
    public void testAnAcceptorThatRefersToItsApplicationIsCollectedCleanly() throws Exception {
        collectedCleanly("drop");
    }

    // The acceptor's final field makes acc->app hold with or without an app->acc back-reference, so dropping a
    // logged-on acceptor collects the application in the same pass either way -- it is not cycle-specific.
    public void testADroppedLoggedOnAcceptorIsCollectedCleanlyWithoutACycle() throws Exception {
        collectedCleanly("drop_nocycle");
    }

    // Two logged-on acceptors sharing one application, torn down deterministically with no GC. delete() on the
    // shared application defers while a transport holds it (the native pointer stays set); closing one logs its
    // session out on the live director and a second delete() of it releases nothing (the per-transport guard);
    // closing the last brings the count to zero and runs the deferred delete, so the director is freed -- the
    // "no leak" the drop cases cannot assert directly.
    public void testASharedApplicationIsDeletedOnlyAfterItsLastTransport() throws Exception {
        Map<String, String> lines = run("shared_app");
        Check.equal("2", lines.get("logon"), "shared_app: both logged on");
        Check.equal("true", lines.get("after_app_delete_ptr_set"), "shared_app: delete() deferred while held");
        Check.equal("1", lines.get("after_close1_logout"), "shared_app: one logout on the first close");
        Check.equal("true", lines.get("after_close1_ptr_set"), "shared_app: still held by the second transport");
        Check.equal("2", lines.get("after_close2_logout"), "shared_app: both logged out");
        Check.equal("false", lines.get("after_close2_ptr_set"), "shared_app: the deferred delete ran, no leak");
    }

    // An initiator retains the application uniformly, but its Logon goes unanswered so it never logs on and
    // ~SocketInitiator calls no onLogout; it must still collect with no crash and no leak.
    public void testADroppedInitiatorIsCollectedWithNoLeak() throws Exception {
        Map<String, String> lines = run("drop_initiator");
        Check.equal("0", lines.get("logout"), "drop_initiator: no destructor logout for an initiator");
        Check.equal("0", lines.get("registered"), "drop_initiator: the session deregistered");
    }

    // A transport whose construction fails retains nothing (the retain is after super()); its application frees
    // normally when dropped, with no crash.
    public void testAHalfConstructedTransportLeavesTheApplicationFreeable() throws Exception {
        Map<String, String> lines = run("half_constructed");
        Check.equal("true", lines.get("construction_failed"), "half_constructed: the constructor threw");
    }
}
