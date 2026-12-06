package com.dudleylane.quickfix.test;

import com.dudleylane.quickfix.*;
import java.util.HashMap;
import java.util.Map;

/**
 * close() racing a poll() on another thread (#225). The transports counted start(), block() and stop() among the
 * calls close() waits for, but not poll(), the generated method, so a close() on one thread freed the native
 * transport under another thread's poll() -- under a callback it was delivering -- and the poll thread read the
 * freed Session once the callback returned. poll() is counted now, so close() waits for it, and once close() has
 * begun poll() returns false without entering the engine. The races run in PollCloseChild, a JVM of its own, so a
 * crash is a failure here rather than the end of the suite.
 */
public class PollCloseTests {
    static Map<String, String> run(String mode) throws Exception {
        return run(PollCloseChild.class, mode, "a callback poll() delivered parked");
    }

    static Map<String, String> run(Class<?> child, String mode, String parkedMeans) throws Exception {
        CallbackErrorTests.Result result = CallbackErrorTests.child(child, mode);
        Check.equal(0, result.status(), mode + ": status (a crash is non-zero); output:\n" + result.output());
        Map<String, String> lines = new HashMap<>();
        for (String line : result.output().split("\n")) {
            int equals = line.indexOf('=');
            if (equals > 0) {
                lines.put(line.substring(0, equals), line.substring(equals + 1));
            }
        }
        Check.equal("true", lines.get("end"), mode + ": got to the end; output:\n" + result.output());
        Check.equal("true", lines.get("parked"), mode + ": " + parkedMeans + "; output:\n" + result.output());
        return lines;
    }

    // close() on another thread waits for the parked poll() and the callback it is delivering; the poll loop then
    // ends on a false poll() rather than an exception, and close() returns.
    static void closeWaitsForThePoll(String mode) throws Exception {
        Map<String, String> lines = run(mode);
        Check.equal("false", lines.get("closed_while_parked"), mode + ": close() waited for the parked poll()");
        Check.equal("true", lines.get("poller_ended"), mode + ": the poll loop ended");
        Check.equal("none", lines.get("poll_threw"), mode + ": poll() did not throw");
        Check.equal("true", lines.get("closed"), mode + ": close() returned once the poll() had");
    }

    public void testCloseWaitsForAnAcceptorsPollAndTheCallbackItDelivers() throws Exception {
        closeWaitsForThePoll("acceptor");
    }

    public void testCloseWaitsForAnInitiatorsPollAndTheCallbackItDelivers() throws Exception {
        closeWaitsForThePoll("initiator");
    }

    // A callback's close() of its own transport. From a callback that poll() or block() delivers, close() waited for
    // that call -- its own caller -- for ever; before #225 it freed the transport under a poll()-delivered one. It
    // throws IllegalStateException at once now and changes nothing (#230): the callback returns, the poll or block
    // loop runs on, and a close() from another thread ends it.
    static void closeFromTheCallbackThrows(String mode) throws Exception {
        Map<String, String> lines = run(mode);
        String threw = lines.getOrDefault("callback_threw", "nothing");
        Check.isTrue(threw.startsWith("java.lang.IllegalStateException") && threw.contains("inside an engine callback"),
                     mode + ": close() from the callback was refused: " + threw);
        Check.isTrue(!lines.containsKey("closed_from_callback"), mode + ": close() from the callback did not return");
        Check.equal("true", lines.get("callback_returned"), mode + ": the callback returned");
        Check.equal("true", lines.get("still_running"), mode + ": the loop ran on");
        Check.equal("true", lines.get("closed"), mode + ": close() from another thread returned");
        Check.equal("true", lines.get("poller_ended"), mode + ": and ended the loop");
        Check.equal("none", lines.get("poll_threw"), mode + ": which did not throw");
    }

    public void testCloseFromAPollDeliveredCallbackThrows() throws Exception {
        closeFromTheCallbackThrows("self");
    }

    public void testCloseFromABlockDeliveredCallbackThrows() throws Exception {
        closeFromTheCallbackThrows("self_block");
    }

    // close() on another thread while start() or block() finishes a poll()-path stop (#222), parked in the toAdmin of
    // its Logout: close()'s stop() lands while the transport is still stopped and cancels the restart, which returns
    // with the transport stopped, and close() frees it. That stop() used to be lost: close() freed the transport start()
    // went on to run (the JVM's fatal error), or waited for ever for the block() running it.
    static void closeCancelsTheRestart(String mode) throws Exception {
        Map<String, String> lines = run(RestartCloseChild.class, mode, "the restart's drain parked");
        Check.equal("true", lines.get("logged_on"), mode + ": the peer logged on through poll()");
        Check.equal("true", lines.get("restart_returned"), mode + ": the cancelled restart returned");
        Check.equal("none", lines.get("restart_threw"), mode + ": the cancelled restart did not throw");
        Check.equal("true", lines.get("closed"), mode + ": close() returned");
    }

    public void testCloseDuringStartsRestartDrainCancelsTheStart() throws Exception {
        closeCancelsTheRestart("start");
    }

    public void testCloseDuringBlocksRestartDrainCancelsTheBlock() throws Exception {
        closeCancelsTheRestart("block");
    }

    // A stop() from a callback that the restart's drain delivers on the start() or block() thread (#222) belongs to
    // the stop being finished: the engine ignores it, and the restart runs the transport. Transports must go on
    // holding it, as it holds any running transport, and an ordinary stop() afterwards lets it go.
    static Map<String, String> aStopFromTheDrainLeavesTheRestartHeld(String mode) throws Exception {
        Map<String, String> lines = run(RestartCloseChild.class, mode, "the restart's drain delivered the callback");
        Check.equal("true", lines.get("logged_on"), mode + ": the peer logged on through poll()");
        Check.equal("true", lines.get("running_after_restart"), mode + ": the restart ran the transport");
        Check.equal("true", lines.get("held_while_running"), mode + ": Transports held the running transport");
        Check.equal("true", lines.get("stopped"), mode + ": stop() stopped it");
        Check.equal("false", lines.get("held_after_stop"), mode + ": and Transports let it go");
        return lines;
    }

    public void testAStopFromStartsRestartDrainLeavesTheTransportHeld() throws Exception {
        aStopFromTheDrainLeavesTheRestartHeld("start_callback_stop");
    }

    public void testAStopFromBlocksRestartDrainLeavesTheTransportHeld() throws Exception {
        Map<String, String> lines = aStopFromTheDrainLeavesTheRestartHeld("block_callback_stop");
        Check.equal("true", lines.get("block_returned"), "block_callback_stop: block() returned after the stop()");
    }

    // The same four for an initiator (#221), whose poll()-path stop() leaves the same drain: its Logout goes out from
    // the restart's start() or block().
    public void testCloseDuringAnInitiatorsStartRestartDrainCancelsTheStart() throws Exception {
        closeCancelsTheRestart("ini_start");
    }

    public void testCloseDuringAnInitiatorsBlockRestartDrainCancelsTheBlock() throws Exception {
        closeCancelsTheRestart("ini_block");
    }

    public void testAStopFromAnInitiatorsStartRestartDrainLeavesItHeld() throws Exception {
        aStopFromTheDrainLeavesTheRestartHeld("ini_start_callback_stop");
    }

    public void testAStopFromAnInitiatorsBlockRestartDrainLeavesItHeld() throws Exception {
        Map<String, String> lines = aStopFromTheDrainLeavesTheRestartHeld("ini_block_callback_stop");
        Check.equal("true", lines.get("block_returned"), "ini_block_callback_stop: block() returned after the stop()");
    }

    // Once close() has begun, poll() returns false without entering the engine, on all eight transports; before
    // #225 it reached the freed transport (a NullPointerException once delete() had cleared the pointer).
    public void testPollAfterCloseReturnsFalseOnEveryTransport() throws Exception {
        for (String name : Fixture.TRANSPORTS) {
            boolean ssl = name.contains("SSL");
            AutoCloseable acceptor = Fixture.acceptor(name, new Fixture.Recorder(), new MemoryStoreFactory(),
                                                      Fixture.acceptorSettings(Fixture.freePort(), "PCS", "PCC", ssl), null);
            acceptor.close();
            Check.isTrue(!((Acceptor) acceptor).poll(), name + "Acceptor: poll() after close()");
            AutoCloseable initiator = Fixture.initiator(name, new Fixture.Recorder(), new MemoryStoreFactory(),
                                                        Fixture.initiatorSettings(Fixture.freePort(), "PCS", "PCC", ssl), null);
            initiator.close();
            Check.isTrue(!((Initiator) initiator).poll(), name + "Initiator: poll() after close()");
        }
    }
}
