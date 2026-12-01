package com.dudleylane.quickfix.test;

import com.dudleylane.quickfix.*;
import java.io.OutputStream;
import java.net.Socket;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * The child JVMs of PollCloseTests' restart cases (#222). A poll()-driven acceptor with a raw peer logged on is
 * stopped on the poll() path and restarted with start() or block() on a thread of its own, which first finishes that
 * stop -- its Logout goes out through toAdmin, parked here -- and close() on another thread lands while the transport
 * is still stopped. That stop() used to be lost: start() went on to start the transport, which close() then freed
 * under its reactor thread (the JVM's fatal error), and block() ran it on while close() waited for it for ever. The
 * stop() now cancels the start: start() or block() returns with the transport stopped, and close() frees it. The
 * *_callback_stop modes stop() from that callback instead, on the start() or block() thread: the engine ignores that
 * stop(), which belongs to the stop being finished, and the restart runs the transport, which Transports must still
 * hold. A crash is a non-zero exit, which PollCloseTests reads as a failure. Each mode prints key=value lines.
 */
public final class RestartCloseChild {
    static final CountDownLatch logged = new CountDownLatch(1);
    static final CountDownLatch parked = new CountDownLatch(1);
    static final CountDownLatch release = new CountDownLatch(1);
    static volatile boolean armed;
    static volatile boolean stopInCallback; // the *_callback_stop modes: the armed toAdmin stops rather than parks
    static volatile SocketAcceptor acceptor;

    static final class App extends Application {
        @Override public void onCreate(SessionID id) {}
        @Override public void onLogon(SessionID id) { logged.countDown(); }
        @Override public void onLogout(SessionID id) {}
        // Parks the restart's drain on the Logout it sends, once armed.
        @Override public void toAdmin(Message message, SessionID id) {
            if (!armed) {
                return;
            }
            armed = false;
            if (stopInCallback) {
                acceptor.stop(); // on the start() or block() thread, from the restart's drain
                parked.countDown();
                return;
            }
            parked.countDown();
            try {
                release.await(60, TimeUnit.SECONDS);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
        @Override public void toApp(Message message, SessionID id) {}
        @Override public void fromAdmin(Message message, SessionID id) {}
        @Override public void fromApp(Message message, SessionID id) {}
    }

    public static void main(String[] a) throws Exception {
        String mode = a[0];
        System.out.println("mode=" + mode);
        int port = AppGcChild.freePort();
        SocketAcceptor acc = new SocketAcceptor(new App(), new MemoryStoreFactory(), AppGcChild.acceptorSettings(port, 0),
                                                new AppGcChild.QuietLogFactory());
        acceptor = acc;
        acc.poll(); // binds the listener
        Socket peer = new Socket("127.0.0.1", port);
        OutputStream os = peer.getOutputStream();
        os.write(AppGcChild.logonWire(0, 1));
        os.flush();
        long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(10);
        while (logged.getCount() > 0 && System.nanoTime() < deadline) {
            acc.poll();
            Thread.sleep(10);
        }
        System.out.println("logged_on=" + (logged.getCount() == 0));
        acc.stop(); // the drain is left to poll(), which is not called again
        if (mode.endsWith("_callback_stop")) {
            callbackStop(acc, mode.startsWith("block"));
            acc.close();
            peer.close();
            System.out.println("end=true");
            System.out.flush();
            return;
        }
        armed = true;
        String[] restartThrew = {"none"};
        Thread restarter = new Thread(() -> {
            try {
                if (mode.equals("block")) {
                    acc.block();
                } else {
                    acc.start();
                }
            } catch (Throwable e) {
                restartThrew[0] = e.getClass().getSimpleName();
            }
        }, "restarter");
        restarter.start();
        System.out.println("parked=" + parked.await(20, TimeUnit.SECONDS));
        boolean[] closed = {false};
        Thread closer = new Thread(() -> {
            try {
                acc.close();
                closed[0] = true;
            } catch (Exception e) {
                System.out.println("close_threw=" + e);
            }
        }, "closer");
        closer.start();
        Thread.sleep(500); // close()'s stop() has landed on the still-stopped transport
        release.countDown();
        restarter.join(15000);
        closer.join(15000);
        System.out.println("restart_returned=" + !restarter.isAlive());
        System.out.println("restart_threw=" + restartThrew[0]);
        System.out.println("closed=" + (closed[0] && !closer.isAlive()));
        Thread.sleep(2000); // a reactor thread left running on a freed transport fails here, if not before
        peer.close();
        System.out.println("end=true");
        System.out.flush();
        if (restarter.isAlive() || closer.isAlive()) {
            Runtime.getRuntime().halt(0); // a block() left running, and a close() waiting for it, would hold the JVM
        }
    }

    // Restarts with start() on this thread, or block() on one of its own, and has the drain's callback stop() the
    // transport; prints whether the restart ran it, whether Transports held it while it ran, and whether an ordinary
    // stop() from here then stopped it and let it go.
    static void callbackStop(SocketAcceptor acc, boolean block) throws Exception {
        stopInCallback = true;
        armed = true;
        Thread blocker = null;
        if (block) {
            blocker = new Thread(acc::block, "blocker");
            blocker.start();
        } else {
            acc.start();
        }
        System.out.println("parked=" + parked.await(20, TimeUnit.SECONDS));
        long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(15);
        while (acc.isStopped() && System.nanoTime() < deadline) {
            Thread.sleep(10); // block() finishes the drain, then runs the transport
        }
        System.out.println("running_after_restart=" + !acc.isStopped());
        System.out.println("held_while_running=" + held(acc));
        acc.stop();
        if (blocker != null) {
            blocker.join(15000);
            System.out.println("block_returned=" + !blocker.isAlive());
        }
        System.out.println("stopped=" + acc.isStopped());
        System.out.println("held_after_stop=" + held(acc));
    }

    // Whether Transports holds the transport, read from its private set.
    static boolean held(Object transport) throws Exception {
        java.lang.reflect.Field running = Class.forName("com.dudleylane.quickfix.Transports").getDeclaredField("running");
        running.setAccessible(true);
        return ((java.util.Set<?>) running.get(null)).contains(transport);
    }
}
