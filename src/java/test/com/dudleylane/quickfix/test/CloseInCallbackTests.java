package com.dudleylane.quickfix.test;

import java.util.Map;

/**
 * close() from inside an engine callback (#230). Java's close() refused nothing there. From a callback of a start()ed
 * transport, on its reactor or connection thread, or from a toApp that Session.sendToTarget runs on its caller's
 * thread, it freed the transport under the callback, and the engine read the freed Session when the callback
 * returned: a heap-use-after-free, the JVM's fatal error on a plain build. From one that block() or poll() delivers
 * it waited for ever (PollCloseTests). It now throws IllegalStateException and changes nothing, from inside any
 * callback, of any transport, as Ruby's and Python's close() refuse. Each case runs in CloseInCallbackChild, a JVM of
 * its own, so a crash is a failure here rather than the end of the suite.
 */
public class CloseInCallbackTests {
    static Map<String, String> run(String mode) throws Exception {
        return PollCloseTests.run(CloseInCallbackChild.class, mode, "the callback that closes ran");
    }

    static void refused(Map<String, String> lines, String key, String mode) {
        String value = lines.getOrDefault(key, "missing");
        Check.isTrue(value.startsWith("java.lang.IllegalStateException") && value.contains("inside an engine callback"),
                     mode + ": " + key + " was refused: " + value);
    }

    // A start()ed acceptor closed from a callback on its own thread as a raw peer logs on: refused, the callback
    // returns and the Logon goes on; once the peer has gone, a close() from the main thread frees the acceptor, and its
    // session constructs again.
    static void acceptorClosedOnItsOwnThread(String mode) throws Exception {
        Map<String, String> lines = run(mode);
        refused(lines, "callback_close", mode);
        Check.equal("true", lines.get("logged_on"), mode + ": the Logon went on");
        Check.equal("true", lines.get("logged_out"), mode + ": the peer's disconnect logged it out");
        Check.equal("returned", lines.get("main_close"), mode + ": close() from the main thread");
        Check.equal("true", lines.get("reconstructed"), mode + ": the session constructs again");
    }

    public void testCloseFromAReactorAcceptorsFromAdminThrows() throws Exception {
        acceptorClosedOnItsOwnThread("acc_reactor");
    }

    public void testCloseFromAThreadedAcceptorsFromAdminThrows() throws Exception {
        acceptorClosedOnItsOwnThread("acc_threaded");
    }

    // The same from a Log callback, onIncoming: the count covers the Log and LogFactory upcalls, not only the
    // Application's.
    public void testCloseFromALogCallbackThrows() throws Exception {
        acceptorClosedOnItsOwnThread("log_incoming");
    }

    // A start()ed initiator closed from toAdmin, on its own thread, as it sends its Logon: refused, it runs on, and a
    // close() from the main thread frees it.
    static void initiatorClosedOnItsOwnThread(String mode) throws Exception {
        Map<String, String> lines = run(mode);
        refused(lines, "callback_close", mode);
        Check.equal("true", lines.get("running"), mode + ": the initiator runs on");
        Check.equal("returned", lines.get("main_close"), mode + ": close() from the main thread");
        Check.equal("true", lines.get("reconstructed"), mode + ": the session constructs again");
    }

    public void testCloseFromAReactorInitiatorsToAdminThrows() throws Exception {
        initiatorClosedOnItsOwnThread("ini_reactor");
    }

    public void testCloseFromAThreadedInitiatorsToAdminThrows() throws Exception {
        initiatorClosedOnItsOwnThread("ini_threaded");
    }

    // onLogout, on the connection thread of a threaded acceptor that another thread is closing: refused at once.
    // Accepted, it waited for that thread's stop(), which was joining the connection thread: a deadlock.
    public void testCloseFromOnLogoutDuringACloseThrowsRatherThanDeadlocking() throws Exception {
        Map<String, String> lines = run("logout_close");
        Check.equal("true", lines.get("logged_on"), "logout_close: the peer logged on");
        refused(lines, "callback_close", "logout_close");
        Check.equal("returned", lines.get("main_close"), "logout_close: the other thread's close() returned");
    }

    // All eight transports, never started, closed from the toApp of a Session.sendToTarget made on the main thread,
    // where no transport's thread is: each refuses, and again from a toApp that then throws DoNotSend. The close()
    // after it, on the same thread, frees the transport -- so neither callback left the thread counted -- and its
    // session constructs again.
    public void testCloseFromASendToTargetsToAppThrowsOnEveryTransport() throws Exception {
        Map<String, String> lines = run("every_transport");
        for (String name : Fixture.TRANSPORTS) {
            for (String kind : new String[] {"Acceptor", "Initiator"}) {
                String key = name + kind;
                refused(lines, key + ".callback_close", "every_transport");
                refused(lines, key + ".donotsend_close", "every_transport");
                Check.equal("false", lines.get(key + ".donotsend_sent"), key + ": DoNotSend kept the message back");
                Check.equal("returned", lines.get(key + ".main_close"), key + ": close() after the callbacks");
                Check.equal("true", lines.get(key + ".reconstructed"), key + ": the session constructs again");
            }
        }
    }

    // A LogFactory's create, called on this thread by another transport's construction: refused too, and the
    // transport closes from here once the construction is done.
    public void testCloseFromALogFactorysCreateThrows() throws Exception {
        Map<String, String> lines = run("log_factory");
        refused(lines, "callback_close", "log_factory");
        Check.equal("returned", lines.get("main_close"), "log_factory: close() after the construction");
        Check.equal("returned", lines.get("second_close"), "log_factory: and of the transport constructed");
    }
}
