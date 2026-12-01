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

    // #223: a SynchronizedApplication's delete() waits for the acceptor using it, and its native delete then lets
    // the application it wraps go; the application, never asked to delete, is deleted only when it is.
    public void testAWrapperDeletedBeforeItsAcceptorWaitsForIt() throws Exception {
        Map<String, String> lines = run("sync_wrapper_first");
        Check.equal("true", lines.get("after_sync_delete_ptr_set"), "sync_wrapper_first: the wrapper's delete waits");
        Check.equal("1", lines.get("after_close_logout"), "sync_wrapper_first: close() logs out through the wrapper");
        Check.equal("false", lines.get("after_close_sync_ptr_set"), "sync_wrapper_first: then the wrapper is deleted");
        Check.equal("true", lines.get("after_close_app_ptr_set"), "sync_wrapper_first: the application is not");
        Check.equal("false", lines.get("after_app_delete_ptr_set"), "sync_wrapper_first: until its delete");
    }

    // #223: the wrapper counts as a user of the application it wraps, so that application's delete() waits for the
    // wrapper's native delete.
    public void testAnApplicationDeletedBeforeItsWrapperWaitsForIt() throws Exception {
        Map<String, String> lines = run("inner_first");
        Check.equal("true", lines.get("after_app_delete_ptr_set"), "inner_first: the application's delete waits");
        Check.equal("1", lines.get("after_close_logout"), "inner_first: close() logs out through the wrapper");
        Check.equal("true", lines.get("after_close_app_ptr_set"), "inner_first: the wrapper still uses it");
        Check.equal("false", lines.get("after_sync_delete_app_ptr_set"), "inner_first: the wrapper's delete lets it go");
    }

    // #223: a NullApplication's delete() waits for the acceptor using it, as Application's does.
    public void testANullApplicationDeletedBeforeItsAcceptorWaitsForIt() throws Exception {
        Map<String, String> lines = run("null_first");
        Check.equal("true", lines.get("after_null_delete_ptr_set"), "null_first: the delete waits");
        Check.equal("false", lines.get("after_close_null_ptr_set"), "null_first: close() runs it");
    }

    // #223: a wrapper around a wrapper, every delete() asked before the acceptor's: all wait, and the acceptor's
    // close() runs them in turn.
    public void testNestedWrappersDeletedBeforeTheirAcceptorWaitForIt() throws Exception {
        Map<String, String> lines = run("nested_first");
        Check.equal("true,true,true", lines.get("after_deletes_ptrs_set"), "nested_first: every delete waits");
        Check.equal("1", lines.get("after_close_logout"), "nested_first: close() logs out through both wrappers");
        Check.equal("false,false,false", lines.get("after_close_ptrs_set"), "nested_first: then all are deleted");
    }

    // #223: one wrapper for two acceptors waits for both.
    public void testAWrapperTwoAcceptorsUseWaitsForBoth() throws Exception {
        Map<String, String> lines = run("sync_shared");
        Check.equal("2", lines.get("logon"), "sync_shared: both logged on");
        Check.equal("1", lines.get("after_close1_logout"), "sync_shared: one logout on the first close");
        Check.equal("true", lines.get("after_close1_sync_ptr_set"), "sync_shared: still used by the second");
        Check.equal("2", lines.get("after_close2_logout"), "sync_shared: both logged out");
        Check.equal("false", lines.get("after_close2_sync_ptr_set"), "sync_shared: the last close runs the delete");
    }

    // #223: logged-on acceptors dropped with their SynchronizedApplication or NullApplication collect cleanly.
    public void testAcceptorsDroppedWithAWrapperAreCollectedCleanly() throws Exception {
        Map<String, String> lines = run("drop_sync");
        String n = lines.get("acceptors");
        Check.equal(n, lines.get("logged_on"), "drop_sync: all logged on");
        Check.equal(n, lines.get("logout"), "drop_sync: all logged out from the destructor, through the wrappers");
        Check.equal("0", lines.get("registered"), "drop_sync: all sessions deregistered");
    }

    public void testAcceptorsDroppedWithANullApplicationAreCollectedCleanly() throws Exception {
        Map<String, String> lines = run("drop_null");
        Check.equal(lines.get("acceptors"), lines.get("logged_on"), "drop_null: all logged on");
        Check.equal("0", lines.get("registered"), "drop_null: all sessions deregistered");
    }

    // A transport whose construction fails retains nothing (the retain is after super()); its application frees
    // normally when dropped, with no crash.
    public void testAHalfConstructedTransportLeavesTheApplicationFreeable() throws Exception {
        Map<String, String> lines = run("half_constructed");
        Check.equal("true", lines.get("construction_failed"), "half_constructed: the constructor threw");
    }
}
