package com.dudleylane.quickfix.test;

import com.dudleylane.quickfix.*;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Transports' hold, which keeps a transport from the GC, and in the shutdown hook's reach, while engine threads may
 * use it. Read through reflection, as RestartCloseChild does. Released while a thread still ran on it, a transport
 * the program had dropped was finalized, and freed under that thread: the JVM died with SIGSEGV.
 */
public class HoldTests {
    static boolean held(Object transport) throws Exception {
        java.lang.reflect.Field running =
            Class.forName("com.dudleylane.quickfix.Transports").getDeclaredField("running");
        running.setAccessible(true);
        return ((java.util.Set<?>) running.get(null)).contains(transport);
    }

    static boolean isStopped(Object transport) {
        return transport instanceof Initiator initiator ? initiator.isStopped() : ((Acceptor) transport).isStopped();
    }

    static void block(Object transport) {
        if (transport instanceof Initiator initiator) {
            initiator.block();
        } else {
            ((Acceptor) transport).block();
        }
    }

    static boolean poll(Object transport) {
        return transport instanceof Initiator initiator ? initiator.poll() : ((Acceptor) transport).poll();
    }

    static void stop(Object transport, boolean force) {
        if (transport instanceof Initiator initiator) {
            initiator.stop(force);
        } else {
            ((Acceptor) transport).stop(force);
        }
    }

    static AutoCloseable make(String kind, boolean acceptor, Application application, int port) {
        boolean ssl = kind.contains("SSL");
        return acceptor ? Fixture.acceptor(kind, application, new MemoryStoreFactory(),
                                           Fixture.acceptorSettings(port, "HOLDS", "HOLDC", ssl), null)
                        : Fixture.initiator(kind, application, new MemoryStoreFactory(),
                                            Fixture.initiatorSettings(port, "HOLDS", "HOLDC", ssl), null);
    }

    /**
     * #234: a start() or block() refused because the transport is already running used to let go of it, leaving the
     * run the first call made unheld. (A running threaded acceptor, which nothing marks as processing, is refused as
     * started and not stopped, #252.)
     */
    public void testARefusedStartOrBlockLeavesARunningTransportHeld() throws Exception {
        for (String kind : Fixture.TRANSPORTS) {
            for (boolean acceptor : new boolean[] {true, false}) {
                for (boolean viaBlock : new boolean[] {false, true}) {
                    String what = kind + (acceptor ? "Acceptor" : "Initiator") + (viaBlock ? ", block()" : ", start()");
                    AutoCloseable transport = make(kind, acceptor, new Fixture.Recorder(), Fixture.freePort());
                    try {
                        Fixture.start(transport);
                        Check.isTrue(held(transport), what + ": held once started");
                        Check.raises(RuntimeException.class, () -> {
                            if (viaBlock) {
                                block(transport);
                            } else {
                                Fixture.start(transport);
                            }
                        });
                        Check.isTrue(!isStopped(transport), what + ": still running after the refusal");
                        Check.isTrue(held(transport), what + ": still held after the refusal");
                    } finally {
                        transport.close();
                    }
                    Check.isTrue(!held(transport), what + ": let go once closed");
                }
            }
        }
    }

    /**
     * #234: a threaded acceptor's block() returns as soon as its threads run, leaving it running, and block() let go of
     * it on the way out, as if it had stopped. Every transport run by block() is held while it runs, and let go by the
     * stop() that ends it.
     */
    public void testATransportRunByBlockIsHeldWhileItRuns() throws Exception {
        for (String kind : Fixture.TRANSPORTS) {
            for (boolean acceptor : new boolean[] {true, false}) {
                String what = kind + (acceptor ? "Acceptor" : "Initiator") + ", block()";
                AutoCloseable transport = make(kind, acceptor, new Fixture.Recorder(), Fixture.freePort());
                Thread blocker = new Thread(() -> block(transport), "blocker");
                blocker.setDaemon(true);
                try {
                    blocker.start();
                    Check.isTrue(Check.eventually(10, () -> !isStopped(transport)), what + ": running");
                    if (kind.startsWith("Threaded") && acceptor) {
                        blocker.join(10000);
                        Check.isTrue(!blocker.isAlive(), what + ": returned, the acceptor running");
                    }
                    Check.isTrue(held(transport), what + ": held while it runs");
                    stop(transport, false);
                    blocker.join(10000);
                    Check.isTrue(!blocker.isAlive(), what + ": returned once stopped");
                    Check.isTrue(!held(transport), what + ": let go once stopped");
                } finally {
                    transport.close();
                    blocker.join(10000);
                }
            }
        }
    }

    /**
     * #256: a threaded initiator's first poll() connects each session on a thread of its own, which runs until stop(),
     * and nothing held the initiator once poll() returned: dropped, it was finalized and freed under that thread. It is
     * held, as start() holds it, until a stop() that stops it; a poll() after that starts nothing, and holds nothing. A
     * reactor transport's poll() runs only in the call, and a threaded acceptor's binds its listeners and starts no
     * thread: neither is held between polls.
     */
    public void testAThreadedInitiatorThatPollStartedIsHeldUntilStopped() throws Exception {
        for (String kind : Fixture.TRANSPORTS) {
            for (boolean acceptor : new boolean[] {true, false}) {
                String what = kind + (acceptor ? "Acceptor" : "Initiator") + ", poll()";
                int port = Fixture.freePort();
                Fixture.Recorder app = new Fixture.Recorder();
                AutoCloseable transport = make(kind, acceptor, app, port);
                if (acceptor || !kind.startsWith("Threaded")) {
                    try {
                        poll(transport);
                        Check.isTrue(!isStopped(transport), what + ": running");
                        Check.isTrue(!held(transport), what + ": not held between polls");
                    } finally {
                        transport.close();
                    }
                    continue;
                }
                AutoCloseable peer =
                    make(kind.contains("SSL") ? "SSLSocket" : "Socket", true, new Fixture.Recorder(), port);
                try {
                    Fixture.start(peer);
                    Check.isTrue(!poll(transport), what + ": returns false, its connection thread running");
                    Check.isTrue(Check.eventually(20, () -> app.logons.get() > 0), what + ": logged on");
                    Check.isTrue(held(transport), what + ": held while its connection thread runs");
                    Check.isTrue(!poll(transport), what + ": a later poll() returns false");
                    Check.isTrue(held(transport), what + ": still held after a later poll()");
                    stop(transport, false);
                    Check.isTrue(isStopped(transport), what + ": stopped");
                    Check.isTrue(!held(transport), what + ": let go by the stop()");
                    Check.isTrue(!poll(transport), what + ": a poll() after the stop() starts nothing");
                    Check.isTrue(isStopped(transport) && !held(transport), what + ": still stopped, and not held");
                } finally {
                    transport.close();
                    peer.close();
                }
            }
        }
    }

    /**
     * Stops its transport from its first onLogout, on the transport's own thread, then waits to be released. Not from
     * onLogon: made there, with its session still logged on, the stop() waits for a Logout answer that its own thread
     * cannot read (#261, #260).
     */
    static final class SelfStopper extends Fixture.Recorder {
        volatile Object transport;
        final AtomicBoolean armed = new AtomicBoolean(true);
        final CountDownLatch stopped = new CountDownLatch(1);
        final CountDownLatch release = new CountDownLatch(1);
        volatile boolean heldAfterItsStop;

        @Override
        public void onLogout(SessionID id) {
            super.onLogout(id);
            if (!armed.getAndSet(false)) {
                return;
            }
            stop(transport, true);
            try {
                heldAfterItsStop = held(transport);
            } catch (Exception e) {
                throw new IllegalStateException(e);
            }
            stopped.countDown();
            try {
                release.await(10, TimeUnit.SECONDS);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
    }

    /**
     * #262: a stop() from a callback on the transport's own thread cannot join that thread, which goes on using the
     * transport -- in the callback, then in the engine -- so the transport stays held until a stop() made elsewhere,
     * which waits for that thread (#255). Run by start(), or by block() on a thread of its own: a threaded initiator's
     * block() returns once the connection thread's stop() has stopped it, while the callback still runs, and a
     * threaded acceptor's has returned long before. A reactor transport's callbacks run on block()'s own thread, and
     * a stop() there leaves nothing behind once block() returns, so block() lets it go.
     */
    void aCallbacksOwnStop(String kind, boolean acceptor, boolean viaBlock) throws Exception {
        String what = kind + (acceptor ? "Acceptor" : "Initiator") + (viaBlock ? ", block()" : ", start()");
        boolean threaded = kind.startsWith("Threaded");
        int port = Fixture.freePort();
        SelfStopper app = new SelfStopper();
        AutoCloseable transport = make(kind, acceptor, app, port);
        app.transport = transport;
        AutoCloseable peer =
            make(kind.contains("SSL") ? "SSLSocket" : "Socket", !acceptor, new Fixture.Recorder(), port);
        Thread blocker = null;
        Thread peerStop = null;
        try {
            if (!acceptor) {
                Fixture.start(peer);
            }
            if (viaBlock) {
                blocker = new Thread(() -> block(transport), "blocker");
                blocker.setDaemon(true);
                blocker.start();
            } else {
                Fixture.start(transport);
            }
            if (acceptor) {
                Fixture.start(peer);
            }
            Check.isTrue(Check.eventually(20, () -> app.logons.get() > 0), what + ": logged on");
            // The peer logs out, and the transport's onLogout stops it. On a thread of its own: its stop() returns
            // once the transport has answered the Logout, which comes before that callback.
            peerStop = new Thread(() -> stop(peer, false), "peer stop");
            peerStop.setDaemon(true);
            peerStop.start();
            Check.isTrue(app.stopped.await(20, TimeUnit.SECONDS), what + ": the callback stopped its transport");
            Check.isTrue(app.heldAfterItsStop, what + ": held when the callback's stop() returned");
            Check.isTrue(isStopped(transport), what + ": stopped");
            if (viaBlock && threaded) {
                blocker.join(10000);
                Check.isTrue(!blocker.isAlive(), what + ": block() returned, with the callback still running");
            }
            Check.isTrue(held(transport), what + ": held while the callback runs on");
            app.release.countDown();
            if (viaBlock && !threaded) {
                blocker.join(10000);
                Check.isTrue(!blocker.isAlive(), what + ": block() returned after the callback");
                Check.isTrue(!held(transport), what + ": let go as block() returned");
                return;
            }
            Check.isTrue(held(transport), what + ": still held after the callback, until a stop() elsewhere");
            stop(transport, false);
            Check.isTrue(!held(transport), what + ": let go by the stop() made elsewhere");
        } finally {
            app.release.countDown();
            if (peerStop != null) {
                peerStop.join(20000);
            }
            transport.close();
            peer.close();
            if (blocker != null) {
                blocker.join(10000);
            }
        }
    }

    public void testACallbacksOwnStopKeepsAStartedTransportHeld() throws Exception {
        for (String kind : Fixture.TRANSPORTS) {
            aCallbacksOwnStop(kind, true, false);
            aCallbacksOwnStop(kind, false, false);
        }
    }

    public void testACallbacksOwnStopKeepsABlockedTransportHeldUntilItsThreadIsDone() throws Exception {
        for (String kind : Fixture.TRANSPORTS) {
            aCallbacksOwnStop(kind, true, true);
            aCallbacksOwnStop(kind, false, true);
        }
    }

    /**
     * A callback's stop() made while a stop() from elsewhere runs -- here from the onLogout that stop() brings about --
     * leaves no thread behind: the stop() under way joins that thread, and lets the transport go as it returns.
     */
    public void testACallbacksStopDuringAStopMadeElsewhereLeavesItToThatStop() throws Exception {
        for (String kind : Fixture.TRANSPORTS) {
            for (boolean acceptor : new boolean[] {true, false}) {
                String what = kind + (acceptor ? "Acceptor" : "Initiator");
                int port = Fixture.freePort();
                AtomicReference<Object> self = new AtomicReference<>();
                AtomicBoolean stoppedInCallback = new AtomicBoolean();
                Fixture.Recorder app = new Fixture.Recorder() {
                    @Override
                    public void onLogout(SessionID id) {
                        super.onLogout(id);
                        stop(self.get(), true);
                        stoppedInCallback.set(true);
                    }
                };
                AutoCloseable transport = make(kind, acceptor, app, port);
                self.set(transport);
                AutoCloseable peer =
                    make(kind.contains("SSL") ? "SSLSocket" : "Socket", !acceptor, new Fixture.Recorder(), port);
                try {
                    Fixture.start(acceptor ? transport : peer);
                    Fixture.start(acceptor ? peer : transport);
                    Check.isTrue(Check.eventually(20, () -> app.logons.get() > 0), what + ": logged on");
                    stop(transport, false);
                    Check.isTrue(stoppedInCallback.get(), what + ": its onLogout stopped it during that stop()");
                    Check.isTrue(!held(transport), what + ": let go by the stop() made elsewhere");
                } finally {
                    transport.close();
                    peer.close();
                }
            }
        }
    }

    /**
     * #262: a stop() on one of the transport's own threads holds it before the engine stops, not once it returns. A
     * threaded initiator's block() returns as soon as it finds the initiator stopped, which such a stop() does well
     * before it returns -- here, while it joins another connection's thread, held up in a callback of its own. Held
     * only once that stop() had returned, the initiator was let go as block() returned, and was not held again.
     */
    public void testAnOwnThreadsStopHoldsTheTransportBeforeTheEngineStops() throws Exception {
        for (String kind : List.of("ThreadedSocket", "ThreadedSSLSocket")) {
            boolean ssl = kind.contains("SSL");
            int port = Fixture.freePort();
            CountDownLatch otherIn = new CountDownLatch(1);
            CountDownLatch releaseOther = new CountDownLatch(1);
            CountDownLatch stopped = new CountDownLatch(1);
            CountDownLatch releaseStopper = new CountDownLatch(1);
            AtomicReference<Object> self = new AtomicReference<>();
            Fixture.Recorder app = new Fixture.Recorder() {
                @Override
                public void onLogon(SessionID id) {
                    super.onLogon(id);
                    try {
                        if (id.getSenderCompID().getValue().equals("HOLDD")) {
                            otherIn.countDown();
                            releaseOther.await(20, TimeUnit.SECONDS);
                        } else if (otherIn.await(20, TimeUnit.SECONDS)) {
                            stop(self.get(), true);
                            stopped.countDown();
                            releaseStopper.await(20, TimeUnit.SECONDS);
                        }
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                    }
                }
            };
            SessionSettings peerSettings = Fixture.acceptorSettings(port, "HOLDS", "HOLDC", ssl);
            peerSettings.set(new SessionID("FIX.4.2", "HOLDS", "HOLDD"), new Dictionary());
            SessionSettings settings = Fixture.initiatorSettings(port, "HOLDS", "HOLDC", ssl);
            settings.set(new SessionID("FIX.4.2", "HOLDD", "HOLDS"), new Dictionary());
            AutoCloseable peer = Fixture.acceptor(ssl ? "SSLSocket" : "Socket", new Fixture.Recorder(),
                                                  new MemoryStoreFactory(), peerSettings, null);
            AutoCloseable transport = Fixture.initiator(kind, app, new MemoryStoreFactory(), settings, null);
            self.set(transport);
            Thread blocker = new Thread(() -> block(transport), "blocker");
            blocker.setDaemon(true);
            try {
                Fixture.start(peer);
                blocker.start();
                Check.isTrue(otherIn.await(20, TimeUnit.SECONDS), kind + ": one connection's callback holds it up");
                // The other connection's callback stops the initiator, and then waits to join this one's thread.
                blocker.join(20000);
                Check.isTrue(!blocker.isAlive(), kind + ": block() returned, the initiator stopped");
                Check.isTrue(stopped.getCount() == 1, kind + ": the callback's stop() still joining");
                Check.isTrue(held(transport), kind + ": held while that stop() runs");
                releaseOther.countDown();
                Check.isTrue(stopped.await(20, TimeUnit.SECONDS), kind + ": the callback's stop() returned");
                Check.isTrue(held(transport), kind + ": held while its thread runs on");
                releaseStopper.countDown();
                stop(transport, false);
                Check.isTrue(!held(transport), kind + ": let go by the stop() made elsewhere");
            } finally {
                releaseOther.countDown();
                releaseStopper.countDown();
                transport.close();
                peer.close();
                blocker.join(10000);
            }
        }
    }
}
