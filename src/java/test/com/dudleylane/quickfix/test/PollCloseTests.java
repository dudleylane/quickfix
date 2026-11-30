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
        CallbackErrorTests.Result result = CallbackErrorTests.child(PollCloseChild.class, mode);
        Check.equal(0, result.status(), mode + ": status (a crash is non-zero); output:\n" + result.output());
        Map<String, String> lines = new HashMap<>();
        for (String line : result.output().split("\n")) {
            int equals = line.indexOf('=');
            if (equals > 0) {
                lines.put(line.substring(0, equals), line.substring(equals + 1));
            }
        }
        Check.equal("true", lines.get("end"), mode + ": got to the end; output:\n" + result.output());
        Check.equal("true", lines.get("parked"), mode + ": a callback poll() delivered parked; output:\n" + result.output());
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

    // A callback must not close() its own transport. From a callback that poll() or block() delivers, close() waits
    // for that call -- its own caller -- for ever; before #225 it freed the transport under a poll()-delivered one.
    // The child ends itself once close() has waited three seconds.
    static void closeFromTheCallbackWaits(String mode) throws Exception {
        Map<String, String> lines = run(mode);
        Check.isTrue(!lines.containsKey("callback_threw"), mode + ": close() from the callback threw: " + lines.get("callback_threw"));
        Check.equal("true", lines.get("still_in_close"), mode + ": close() from the callback is still waiting");
        Check.isTrue(!lines.containsKey("closed_from_callback"), mode + ": close() from the callback did not return");
    }

    public void testCloseFromAPollDeliveredCallbackWaitsRatherThanFreeingTheTransport() throws Exception {
        closeFromTheCallbackWaits("self");
    }

    public void testCloseFromABlockDeliveredCallbackWaitsForTheBlock() throws Exception {
        closeFromTheCallbackWaits("self_block");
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
