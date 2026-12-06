package com.dudleylane.quickfix.test;

import com.dudleylane.quickfix.*;
import java.io.OutputStream;
import java.net.ConnectException;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.util.List;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * The child JVMs of PollCloseTests (#225). A poll()-driven transport is parked inside a callback its poll() is
 * delivering -- an acceptor in fromAdmin on a raw peer's Logon, an initiator in toAdmin on its own Logon -- and
 * closed. Before #225 poll() was not among the calls close() waits for, so close() freed the native transport
 * under the parked poll(), and the poll thread read the freed Session once the callback returned: a
 * heap-use-after-free, the JVM's fatal error on the plain build. A crash is a non-zero exit, which PollCloseTests
 * reads as a failure. Each mode prints key=value lines. The self modes close from the parked callback itself, which
 * close() refuses (#230).
 */
public final class PollCloseChild {
    static final CountDownLatch parked = new CountDownLatch(1);
    static final CountDownLatch release = new CountDownLatch(1);
    static volatile AutoCloseable transport;
    static volatile boolean closeFromCallback;
    // The parked callback has returned, having printed what it did.
    static final CountDownLatch returned = new CountDownLatch(1);

    static final class App extends Application {
        final String parkIn;

        App(String parkIn) {
            this.parkIn = parkIn;
        }

        // Parks the first time the named callback runs, on the poll (or block) thread. With closeFromCallback it
        // closes its own transport there instead, which close() refuses (#230): it would wait for the poll() or
        // block() it is inside, for ever.
        void park(String callback) {
            if (!callback.equals(parkIn) || parked.getCount() == 0) {
                return;
            }
            parked.countDown();
            try {
                if (closeFromCallback) {
                    transport.close();
                    System.out.println("closed_from_callback=true");
                } else {
                    release.await(60, TimeUnit.SECONDS);
                }
            } catch (Exception e) {
                System.out.println("callback_threw=" + e);
            } finally {
                returned.countDown();
            }
        }

        @Override public void onCreate(SessionID id) {}
        @Override public void onLogon(SessionID id) {}
        @Override public void onLogout(SessionID id) {}
        @Override public void toAdmin(Message message, SessionID id) { park("toAdmin"); }
        @Override public void toApp(Message message, SessionID id) {}
        @Override public void fromAdmin(Message message, SessionID id) { park("fromAdmin"); }
        @Override public void fromApp(Message message, SessionID id) {}
    }

    // Starts a thread polling the transport until poll() returns false, and records what, if anything, it threw.
    static Thread pollLoop(AutoCloseable t, String[] threw) {
        Thread poller = new Thread(() -> {
            try {
                while (t instanceof Acceptor a ? a.poll() : ((Initiator) t).poll()) {
                    Thread.sleep(2);
                }
            } catch (Throwable e) {
                threw[0] = e.getClass().getSimpleName();
            }
        }, "poller");
        poller.start();
        return poller;
    }

    // Starts a thread running block() on the acceptor, which delivers its callbacks on that thread.
    static Thread blockLoop(SocketAcceptor acc, String[] threw) {
        Thread blocker = new Thread(() -> {
            try {
                acc.block();
            } catch (Throwable e) {
                threw[0] = e.getClass().getSimpleName();
            }
        }, "blocker");
        blocker.start();
        return blocker;
    }

    public static void main(String[] a) throws Exception {
        String mode = a[0];
        System.out.println("mode=" + mode);
        int port = AppGcChild.freePort();
        String[] pollThrew = {"none"};
        Socket peer = null;
        ServerSocket server = null;
        List<Socket> accepted = new CopyOnWriteArrayList<>();
        Thread poller;
        closeFromCallback = mode.startsWith("self");
        if (mode.equals("acceptor") || mode.startsWith("self")) {
            SocketAcceptor acc = new SocketAcceptor(new App("fromAdmin"), new MemoryStoreFactory(),
                                                    AppGcChild.acceptorSettings(port, 0), new AppGcChild.QuietLogFactory());
            transport = acc;
            poller = mode.equals("self_block") ? blockLoop(acc, pollThrew) : pollLoop(acc, pollThrew);
            for (int t = 0; t < 40 && peer == null; t++) {
                try {
                    peer = new Socket("127.0.0.1", port);
                } catch (ConnectException e) {
                    Thread.sleep(50);
                }
            }
            if (peer == null) {
                throw new RuntimeException("no listener on " + port);
            }
            OutputStream os = peer.getOutputStream();
            os.write(AppGcChild.logonWire(0, 1));
            os.flush();
        } else if (mode.equals("initiator")) {
            // A silent raw server: the initiator connects and parks in toAdmin on its own Logon.
            ServerSocket srv = new ServerSocket(port, 1, InetAddress.getByName("127.0.0.1"));
            server = srv;
            Thread accepter = new Thread(() -> {
                try {
                    while (true) {
                        accepted.add(srv.accept());
                    }
                } catch (Exception e) {
                    // closed
                }
            }, "accepter");
            accepter.setDaemon(true);
            accepter.start();
            transport = new SocketInitiator(new App("toAdmin"), new MemoryStoreFactory(),
                                            AppGcChild.initiatorSettings(port, 0), new AppGcChild.QuietLogFactory());
            poller = pollLoop(transport, pollThrew);
        } else {
            throw new IllegalArgumentException("unknown mode " + mode);
        }
        System.out.println("parked=" + parked.await(20, TimeUnit.SECONDS));
        if (mode.startsWith("self")) {
            // The callback's own close() throws at once and changes nothing (#230); it waited for the poll() or block()
            // it is inside, for ever. The callback returns, the loop runs on, and a close() from this thread ends it.
            System.out.println("callback_returned=" + returned.await(20, TimeUnit.SECONDS));
            Thread.sleep(200);
            System.out.println("still_running=" + poller.isAlive());
            boolean[] closed = {false};
            Thread closer = new Thread(() -> {
                try {
                    transport.close();
                    closed[0] = true;
                } catch (Exception e) {
                    System.out.println("close_threw=" + e);
                }
            }, "closer");
            closer.start();
            closer.join(15000);
            System.out.println("closed=" + closed[0]);
            poller.join(15000);
            System.out.println("poller_ended=" + !poller.isAlive());
            System.out.println("poll_threw=" + pollThrew[0]);
            System.out.println("end=true");
            System.out.flush();
            // Before #230 the callback stayed in close(), and the poll or block thread with it, for ever: end the
            // process without the shutdown hook's wait for it.
            Runtime.getRuntime().halt(0);
        }
        // close() from another thread while the poll thread is parked inside the callback poll() delivers.
        boolean[] closed = {false};
        Thread closer = new Thread(() -> {
            try {
                transport.close();
                closed[0] = true;
            } catch (Exception e) {
                System.out.println("close_threw=" + e);
            }
        }, "closer");
        closer.start();
        closer.join(1000);
        System.out.println("closed_while_parked=" + !closer.isAlive());
        release.countDown();
        poller.join(15000);
        System.out.println("poller_ended=" + !poller.isAlive());
        System.out.println("poll_threw=" + pollThrew[0]);
        closer.join(15000);
        System.out.println("closed=" + closed[0]);
        if (peer != null) {
            peer.close();
        }
        if (server != null) {
            server.close();
        }
        for (Socket s : accepted) {
            s.close();
        }
        System.out.println("end=true");
    }
}
