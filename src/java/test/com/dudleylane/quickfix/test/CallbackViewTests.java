package com.dudleylane.quickfix.test;

import com.dudleylane.quickfix.*;
import com.dudleylane.quickfix.fix44.NewOrderSingle;
import com.dudleylane.quickfix.fix44.group.NoPartyIDs;
import com.dudleylane.quickfix.fix44.group.NoPartySubIDs;
import java.util.List;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

/**
 * A callback's Message is a non-owning proxy of the engine's own object -- inbound, the thread_local message
 * Session::next reuses on its next parse and frees when its thread exits; outbound, the script's own message (or an
 * engine temporary) -- and the views a callback takes of it (its header, a group, a view of a group, a generated
 * class's view()) point into it. The binding ends the proxy and those views when the callback returns, so a call
 * through one then throws NullPointerException instead of reaching reused or freed memory (#199). The proxy is tied
 * by its object, not by its address, so a view of the script's own message that an outbound toApp aliases is left
 * alone. Ruby shipped this as 4bcacf3a, Python as c5d4cf84.
 *
 * Each check reads a view's pointer (ended == 0) before calling through it, so against a binding without the fix it
 * fails by assertion, not by performing the use-after-free. Inbound ending is observed on the engine thread in the
 * next callback -- by then the first has returned and its finally has run -- since callbacks for one session are
 * serialised; outbound toApp runs on the calling thread inside sendToTarget, so there the checks are synchronous.
 */
public class CallbackViewTests {
    private static final AtomicInteger IDS = new AtomicInteger();

    private static boolean ended(FieldMap view) {
        return EndedViewTests.cPtr(view) == 0;
    }

    /** The views a callback stashes, to inspect once it has returned. */
    static final class Stash {
        volatile Message proxy;
        volatile Header header;
        volatile NewOrderSingle typed;
        volatile FieldMap group;
        volatile FieldMap sub;
        volatile boolean aliasesOwn;
    }

    private static SessionSettings acceptorSettings(int port) {
        return Fixture.settings("[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=" + port
                                + "\nStartTime=00:00:00\nEndTime=00:00:00\nUseDataDictionary=N\nPersistMessages=N\n"
                                + "BeginString=FIX.4.4\n[SESSION]\nSenderCompID=SERVER\nTargetCompID=CLIENT\n");
    }

    private static SessionSettings initiatorSettings(int port) {
        return Fixture.settings("[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort="
                                + port + "\nHeartBtInt=30\nReconnectInterval=1\nStartTime=00:00:00\nEndTime=00:00:00\n"
                                + "UseDataDictionary=N\nPersistMessages=N\nBeginString=FIX.4.4\n"
                                + "[SESSION]\nSenderCompID=CLIENT\nTargetCompID=SERVER\n");
    }

    static final SessionID CLIENT = new SessionID("FIX.4.4", "CLIENT", "SERVER"); // send client -> server
    static final SessionID SERVER = new SessionID("FIX.4.4", "SERVER", "CLIENT"); // send server -> client

    interface Body {
        void run() throws Exception;
    }

    /** A logged-on pair over transport (no dictionary: an app message reaches fromApp unvalidated), then body. */
    private static void session(String transport, Fixture.Recorder server, Fixture.Recorder client, Body body)
        throws Exception {
        int port = Fixture.freePort();
        MemoryStoreFactory factory = new MemoryStoreFactory();
        try (AutoCloseable acceptor = Fixture.acceptor(transport, server, factory, acceptorSettings(port), null);
             AutoCloseable initiator = Fixture.initiator(transport, client, factory, initiatorSettings(port), null)) {
            Fixture.start(acceptor);
            Fixture.start(initiator);
            Check.isTrue(Fixture.loggedOn(CLIENT), transport + ": logged on");
            body.run();
        }
    }

    /** A minimal order, no repeating group: enough for a header view and a NewOrderSingle.view(). */
    private static Message order() {
        NewOrderSingle order = new NewOrderSingle();
        order.setField(11, "ID" + IDS.incrementAndGet());
        order.setField(55, "LNUX");
        order.setField(54, "1");
        order.setField(60, "20261129-10:00:00.000");
        order.setField(40, "1");
        return order;
    }

    /** An order carrying NoPartyIDs -> NoPartySubIDs, for a group view and a view of a group. */
    private static Message orderWithParties() {
        NewOrderSingle order = (NewOrderSingle) order();
        NoPartyIDs party = NewOrderSingle.newNoPartyIDs();
        party.setField(448, "PARTY");
        party.setField(447, "D");
        party.setField(452, "3");
        NoPartySubIDs sub = NoPartyIDs.newNoPartySubIDs();
        sub.setField(523, "SUB");
        sub.setField(803, "1");
        party.addGroup(sub);
        order.addGroup(party);
        return order;
    }

    /**
     * Outbound: every view a toApp takes of its message proxy is ended when it returns, while the script's own
     * message, which the proxy aliases, and a view the script took of it are left alone (the proxy is tied by its
     * object, not its address). Covers a group, a view of a group, a typed view and a header. Synchronous: toApp
     * runs on this thread inside sendToTarget.
     */
    public void testOutboundProxyViewsEndAndTheOwnMessageSurvives() throws Exception {
        Fixture.Recorder server = new Fixture.Recorder();
        Fixture.Recorder client = new Fixture.Recorder();
        Stash stash = new Stash();
        AtomicReference<Message> own = new AtomicReference<>();
        client.onToApp = (msg, id) -> {
            stash.aliasesOwn = own.get() != null && EndedViewTests.cPtr(msg) == EndedViewTests.cPtr(own.get());
            stash.proxy = msg;
            stash.header = msg.getHeader();
            stash.typed = NewOrderSingle.view(msg);
            stash.group = msg.getGroupRef(1, 453);
            stash.sub = stash.group.getGroupRef(1, 802);
        };
        session("Socket", server, client, () -> {
            Message mine = orderWithParties();
            own.set(mine);
            FieldMap ownGroup = mine.getGroupRef(1, 453); // the script's own view: registered, of a message it owns
            Check.isTrue(EndedViewTests.registered(ownGroup), "the script's own group view is registered");
            Check.isTrue(Session.sendToTarget(mine, CLIENT), "sent"); // toApp runs here, synchronously
            Check.isTrue(stash.aliasesOwn, "the outbound proxy aliases the script's own message");
            Check.isTrue(ended(stash.proxy), "the callback proxy is ended");
            Check.isTrue(ended(stash.header), "the proxy's header is ended");
            Check.isTrue(ended(stash.typed), "the proxy's typed view is ended");
            Check.isTrue(ended(stash.group), "the proxy's group is ended");
            Check.isTrue(ended(stash.sub), "the proxy's view of a group is ended");
            EndedViewTests.checkEnded(stash.header, "the proxy's header");
            EndedViewTests.checkEnded(stash.group, "the proxy's group");
            Check.isTrue(!ended(mine), "the script's own message is not ended");
            Check.isTrue(!ended(ownGroup), "the script's own group view is not ended");
            Check.isTrue(EndedViewTests.registered(ownGroup), "the script's own group view is still registered");
            Check.equal("PARTY", ownGroup.getField(448), "the script's own group view still reads its field");
        });
    }

    /**
     * Inbound: a view a fromApp keeps of its message -- header, typed view, or the proxy -- is ended when it
     * returns, so it does not read the thread_local message the next parse reuses. The next callback, on the same
     * thread, reads the first's pointers once the first has returned.
     */
    public void testInboundViewsEndOnReturn() throws Exception {
        for (String transport : List.of("Socket", "ThreadedSocket")) {
            Fixture.Recorder server = new Fixture.Recorder();
            Fixture.Recorder client = new Fixture.Recorder();
            Stash first = new Stash();
            AtomicInteger calls = new AtomicInteger();
            AtomicReference<String> result = new AtomicReference<>();
            server.onFromApp = (msg, id) -> {
                if (calls.incrementAndGet() == 1) {
                    first.proxy = msg;
                    first.header = msg.getHeader();
                    first.typed = NewOrderSingle.view(msg);
                } else if (result.get() == null) {
                    StringBuilder bad = new StringBuilder();
                    if (!ended(first.proxy)) {
                        bad.append(" proxy");
                    }
                    if (!ended(first.header)) {
                        bad.append(" header");
                    }
                    if (!ended(first.typed)) {
                        bad.append(" typed");
                    }
                    if (bad.length() == 0) {
                        EndedViewTests.checkEnded(first.header, transport + " inbound header");
                        EndedViewTests.checkEnded(first.typed, transport + " inbound typed");
                        result.set("ended");
                    } else {
                        result.set("not ended:" + bad);
                    }
                }
            };
            session(transport, server, client, () -> {
                Check.isTrue(Session.sendToTarget(order(), CLIENT), transport + ": sent first");
                Check.isTrue(Session.sendToTarget(order(), CLIENT), transport + ": sent second");
                Check.isTrue(Check.eventually(20, () -> result.get() != null), transport + ": the second fromApp ran");
                Check.equal("ended", result.get(), transport + ": the first callback's views");
            });
        }
    }

    /**
     * A callback nested in another has its own holder: a nested toApp, run from inside a fromApp, ends only the
     * views taken through its own proxy, and leaves the outer callback's views live until the outer returns.
     */
    public void testNestedCallbackHoldersAreIndependent() throws Exception {
        Fixture.Recorder server = new Fixture.Recorder();
        Fixture.Recorder client = new Fixture.Recorder();
        AtomicReference<Header> inner = new AtomicReference<>();
        AtomicReference<String> result = new AtomicReference<>();
        server.onToApp = (msg, id) -> inner.set(msg.getHeader()); // the nested reply's view
        server.onFromApp = (msg, id) -> {
            if (result.get() != null) {
                return;
            }
            Header outer = msg.getHeader();
            Session.sendToTarget(order(), SERVER); // nested: fires server.onToApp on this thread, then ends its views
            StringBuilder bad = new StringBuilder();
            if (inner.get() == null) {
                bad.append(" inner-missing");
            } else if (!ended(inner.get())) {
                bad.append(" inner-not-ended");
            }
            if (ended(outer)) {
                bad.append(" outer-ended");
            }
            result.set(bad.length() == 0 ? "ok" : "bad:" + bad);
        };
        session("Socket", server, client, () -> {
            Check.isTrue(Session.sendToTarget(order(), CLIENT), "sent");
            Check.isTrue(Check.eventually(20, () -> result.get() != null), "fromApp ran");
            Check.equal("ok", result.get(), "the nested toApp ended its own view and left the outer one live");
        });
    }

    /**
     * A callback that throws a FIX exception the engine expects still ends its views: the finally runs as the
     * exception leaves the glue, before the engine answers it.
     */
    public void testARaisingCallbackStillEndsItsViews() throws Exception {
        Fixture.Recorder server = new Fixture.Recorder();
        Fixture.Recorder client = new Fixture.Recorder();
        AtomicReference<Header> view = new AtomicReference<>();
        client.onToApp = (msg, id) -> {
            view.set(msg.getHeader());
            throw new DoNotSend();
        };
        session("Socket", server, client, () -> {
            try {
                Session.sendToTarget(order(), CLIENT); // toApp throws DoNotSend; the engine drops the message
            } catch (RuntimeException dropped) {
                // DoNotSend need not surface to the caller; either way toApp's finally has run
            }
            Check.isTrue(view.get() != null, "toApp ran");
            Check.isTrue(ended(view.get()), "the kept view is ended though toApp threw");
            EndedViewTests.checkEnded(view.get(), "the raised toApp's view");
        });
    }
}
