package com.dudleylane.quickfix.test;

import com.dudleylane.quickfix.*;
import java.io.OutputStream;
import java.net.ConnectException;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.time.Instant;
import java.time.ZoneOffset;
import java.time.format.DateTimeFormatter;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * The child JVMs of AppGcTests (#204). Each drives poll()-based acceptors -- not start(), so Transports does not
 * root them -- logs a raw silent peer onto each, then drops them while logged on and presses the GC, so that the
 * acceptor's ~SocketAcceptor runs onLogout on the application from the acceptor's own finalizer. The application
 * must still be reachable there. On master the application's native director was freed first by its own finalizer
 * (Java does not order a cycle's finalizers), and onLogout read a freed director -- a heap-use-after-free that
 * SIGSEGVs the JVM. The fix orders the native deletes with a use count, so this collects cleanly. A crash is a
 * non-zero exit, which AppGcTests reads as a failure.
 */
public final class AppGcChild {
    // 80 acceptors makes the finalize order go wrong on the plain build in every run observed; under the
    // sanitizer a bad order reports the use-after-free on the first bad access rather than needing a crash.
    static final int DROP = 80;

    static final AtomicInteger logons = new AtomicInteger();
    static final AtomicInteger logouts = new AtomicInteger();

    static final class App extends Application {
        Object transport; // an application that refers to its transport (the cycle), when a mode sets it
        long ptr() { return getCPtr(this); } // 0 once the native director has been deleted
        @Override public void onCreate(SessionID id) {}
        @Override public void onLogon(SessionID id) { logons.incrementAndGet(); }
        @Override public void onLogout(SessionID id) { logouts.incrementAndGet(); }
        @Override public void toAdmin(Message message, SessionID id) {}
        @Override public void toApp(Message message, SessionID id) {}
        @Override public void fromAdmin(Message message, SessionID id) {}
        @Override public void fromApp(Message message, SessionID id) {}
    }

    // #223: the derived proxies, with their native pointer readable (0 once deleted).
    static final class Sync extends SynchronizedApplication {
        Sync(Application app) { super(app); }
        long ptr() { return getCPtr(this); }
    }

    static final class Null extends NullApplication {
        long ptr() { return getCPtr(this); }
    }

    static final class QuietLog extends Log {
        @Override public void clear() {}
        @Override public void backup() {}
        @Override public void onIncoming(String m) {}
        @Override public void onOutgoing(String m) {}
        @Override public void onEvent(String t) {}
    }

    static final class QuietLogFactory extends LogFactory {
        @Override public Log create() { return new QuietLog(); }
        @Override public Log create(SessionID id) { return new QuietLog(); }
        @Override public void destroy(Log log) {}
    }

    static int freePort() throws Exception {
        try (ServerSocket s = new ServerSocket(0, 1, InetAddress.getByName("127.0.0.1"))) {
            return s.getLocalPort();
        }
    }

    static SessionSettings acceptorSettings(int port, int i) {
        SessionSettings s = new SessionSettings();
        s.setFromString("[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\n"
            + "ConnectionType=acceptor\nSocketAcceptPort=" + port + "\n"
            + "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=GC" + i + "\nTargetCompID=TV" + i + "\n");
        return s;
    }

    static SessionSettings initiatorSettings(int port, int i) {
        SessionSettings s = new SessionSettings();
        s.setFromString("[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\nReconnectInterval=1\n"
            + "ConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=" + port + "\n"
            + "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=GC" + i + "\nTargetCompID=TV" + i + "\n");
        return s;
    }

    static byte[] logonWire(int i, int seq) {
        Message m = new Message();
        Header h = m.getHeader();
        h.setField(new StringField(8, "FIX.4.2"));
        h.setField(new StringField(35, "A"));
        h.setField(new StringField(49, "TV" + i));
        h.setField(new StringField(56, "GC" + i));
        h.setField(new IntField(34, seq));
        h.setField(new StringField(52,
            DateTimeFormatter.ofPattern("yyyyMMdd-HH:mm:ss").withZone(ZoneOffset.UTC).format(Instant.now())));
        m.setField(new IntField(98, 0));
        m.setField(new IntField(108, 30));
        return m.toString().getBytes(StandardCharsets.ISO_8859_1);
    }

    // Binds the acceptor with poll(), connects a raw silent peer, logs it on. The returned socket is kept so the
    // peer stays logged on; it does not root the acceptor.
    static Socket logonPeer(SocketAcceptor acc, int port, int i) throws Exception {
        acc.poll();
        Socket s = null;
        for (int t = 0; t < 40 && s == null; t++) {
            try { s = new Socket("127.0.0.1", port); }
            catch (ConnectException e) { acc.poll(); Thread.sleep(50); }
        }
        if (s == null) throw new RuntimeException("no listener on " + port);
        OutputStream os = s.getOutputStream();
        os.write(logonWire(i, 1)); os.flush();
        int before = logons.get();
        long deadline = System.currentTimeMillis() + 10000;
        while (logons.get() == before && System.currentTimeMillis() < deadline) { acc.poll(); Thread.sleep(5); }
        if (logons.get() == before) throw new RuntimeException("session " + i + " never logged on");
        return s;
    }

    // logonPeer for an application that counts nothing: waits for the acceptor to report the session logged on.
    static Socket logonPeerQuiet(SocketAcceptor acc, int port, int i) throws Exception {
        acc.poll();
        Socket s = null;
        for (int t = 0; t < 40 && s == null; t++) {
            try { s = new Socket("127.0.0.1", port); }
            catch (ConnectException e) { acc.poll(); Thread.sleep(50); }
        }
        if (s == null) throw new RuntimeException("no listener on " + port);
        OutputStream os = s.getOutputStream();
        os.write(logonWire(i, 1)); os.flush();
        long deadline = System.currentTimeMillis() + 10000;
        while (!acc.isLoggedOn() && System.currentTimeMillis() < deadline) { acc.poll(); Thread.sleep(5); }
        if (!acc.isLoggedOn()) throw new RuntimeException("session " + i + " never logged on");
        return s;
    }

    static SocketAcceptor acceptor(Application app, int port, int i) {
        return new SocketAcceptor(app, new MemoryStoreFactory(), acceptorSettings(port, i), new QuietLogFactory());
    }

    // Builds acceptor i and logs a peer onto it. acc and app are locals, so they are unreferenced once this
    // returns (the socket does not root the acceptor); with cycle the application refers back to the acceptor,
    // which an acceptor's final field makes true anyway.
    static Socket acceptorLoggedOn(int i, boolean cycle) throws Exception {
        int port = freePort();
        App app = new App();
        SocketAcceptor acc = new SocketAcceptor(app, new MemoryStoreFactory(), acceptorSettings(port, i), new QuietLogFactory());
        if (cycle) {
            app.transport = acc;
        }
        return logonPeer(acc, port, i);
    }

    static int registeredAcceptors(int n) {
        int reg = 0;
        for (int i = 0; i < n; i++) {
            if (Session.lookupSession(new SessionID("FIX.4.2", "GC" + i, "TV" + i)) != null) reg++;
        }
        return reg;
    }

    static void collect() throws Exception {
        for (int r = 0; r < 50; r++) {
            System.gc();
            byte[][] garbage = new byte[256][];
            for (int g = 0; g < garbage.length; g++) garbage[g] = new byte[4096];
            Thread.sleep(20);
        }
    }

    public static void main(String[] a) throws Exception {
        String mode = a[0];
        System.out.println("mode=" + mode);
        switch (mode) {
            case "drop", "drop_nocycle" -> {
                boolean cycle = mode.equals("drop");
                List<Socket> socks = new ArrayList<>();
                for (int i = 0; i < DROP; i++) socks.add(acceptorLoggedOn(i, cycle));
                System.out.println("acceptors=" + DROP);
                System.out.println("logon=" + logons.get());
                collect();
                System.out.println("logout=" + logouts.get());
                System.out.println("registered=" + registeredAcceptors(DROP));
                for (Socket s : socks) { try { s.close(); } catch (Exception e) {} }
            }
            case "shared_app" -> {
                // Two logged-on acceptors share one application, so the use count reaches 2. No GC: this
                // exercises the count's arithmetic, the deferred delete and the double-release guard
                // deterministically, not the finalize race. The native pointer shows when the director is freed.
                App app = new App();
                int p0 = freePort();
                int p1 = freePort();
                SocketAcceptor acc1 = new SocketAcceptor(app, new MemoryStoreFactory(), acceptorSettings(p0, 0), new QuietLogFactory());
                SocketAcceptor acc2 = new SocketAcceptor(app, new MemoryStoreFactory(), acceptorSettings(p1, 1), new QuietLogFactory());
                Socket s0 = logonPeer(acc1, p0, 0);
                Socket s1 = logonPeer(acc2, p1, 1);
                System.out.println("logon=" + logons.get());
                // delete() on the shared application while two transports hold it: deferred, the director stays.
                app.delete();
                System.out.println("after_app_delete_ptr_set=" + (app.ptr() != 0));
                // close one, then delete it again: onLogout fires once on the live director, the guard stops a
                // second release, and the other transport still holds the director.
                acc1.close();
                acc1.delete();
                System.out.println("after_close1_logout=" + logouts.get());
                System.out.println("after_close1_ptr_set=" + (app.ptr() != 0));
                // close the last: onLogout again, the count reaches zero, the deferred delete runs, director freed.
                acc2.close();
                System.out.println("after_close2_logout=" + logouts.get());
                System.out.println("after_close2_ptr_set=" + (app.ptr() != 0));
                s0.close();
                s1.close();
            }
            case "drop_initiator" -> {
                // An initiator whose Logon a silent raw server never answers: it never logs on, and
                // ~SocketInitiator calls no onLogout, so it is not the #204 shape. It retains the application
                // uniformly all the same, so drop + GC must free it with no crash and no leak.
                List<ServerSocket> servers = new ArrayList<>();
                int n = 20;
                for (int i = 0; i < n; i++) {
                    ServerSocket server = new ServerSocket(0, 1, InetAddress.getByName("127.0.0.1"));
                    servers.add(server);
                    App app = new App();
                    SocketInitiator ini = new SocketInitiator(app, new MemoryStoreFactory(),
                                                              initiatorSettings(server.getLocalPort(), i), new QuietLogFactory());
                    app.transport = ini;
                    for (int t = 0; t < 10; t++) { ini.poll(); Thread.sleep(10); }
                    ini = null;
                    app = null;
                }
                System.out.println("acceptors=" + n);
                System.out.println("logon=" + logons.get());
                collect();
                System.out.println("logout=" + logouts.get());
                System.out.println("registered=" + registeredAcceptors(n));
                for (ServerSocket server : servers) { try { server.close(); } catch (Exception e) {} }
            }
            case "half_constructed" -> {
                // A transport whose construction fails retains nothing (the retain is after super()). Its
                // application, dropped, frees normally. No crash.
                App app = new App();
                boolean threw = false;
                try {
                    SessionSettings bad = new SessionSettings();
                    bad.setFromString("[DEFAULT]\nConnectionType=acceptor\n[SESSION]\nBeginString=FIX.4.2\n");
                    new SocketAcceptor(app, new MemoryStoreFactory(), bad, new QuietLogFactory());
                } catch (ConfigError e) {
                    threw = true;
                }
                System.out.println("construction_failed=" + threw);
                app = null;
                collect();
            }
            // #223. SWIG's delete() for a derived proxy freed the native object before super.delete() reached #204's
            // count, so a transport's use deferred nothing for a SynchronizedApplication or a NullApplication; and a
            // wrapper used the application it wraps without counting. Each case deletes in an order a finalizer might,
            // with no GC, and reads the native pointers: set while a delete waits, 0 once it has run.
            case "sync_wrapper_first" -> {
                // The wrapper's delete() before its logged-on acceptor's: it waits for the acceptor, whose close()
                // logs out through it. The application it wraps is let go, not deleted, until asked.
                App app = new App();
                Sync sync = new Sync(app);
                int port = freePort();
                SocketAcceptor acc = acceptor(sync, port, 0);
                Socket s = logonPeer(acc, port, 0);
                sync.delete();
                System.out.println("after_sync_delete_ptr_set=" + (sync.ptr() != 0));
                acc.close();
                System.out.println("after_close_logout=" + logouts.get());
                System.out.println("after_close_sync_ptr_set=" + (sync.ptr() != 0));
                System.out.println("after_close_app_ptr_set=" + (app.ptr() != 0));
                app.delete();
                System.out.println("after_app_delete_ptr_set=" + (app.ptr() != 0));
                s.close();
            }
            case "inner_first" -> {
                // The wrapped application's delete() first: it waits for the wrapper, which waits for nothing here
                // but is used by the acceptor; the acceptor's close() logs out through both, and the wrapper's
                // delete then runs the application's.
                App app = new App();
                Sync sync = new Sync(app);
                int port = freePort();
                SocketAcceptor acc = acceptor(sync, port, 0);
                Socket s = logonPeer(acc, port, 0);
                app.delete();
                System.out.println("after_app_delete_ptr_set=" + (app.ptr() != 0));
                acc.close();
                System.out.println("after_close_logout=" + logouts.get());
                System.out.println("after_close_app_ptr_set=" + (app.ptr() != 0));
                sync.delete();
                System.out.println("after_sync_delete_app_ptr_set=" + (app.ptr() != 0));
                s.close();
            }
            case "null_first" -> {
                Null nullApp = new Null();
                int port = freePort();
                SocketAcceptor acc = acceptor(nullApp, port, 0);
                Socket s = logonPeerQuiet(acc, port, 0);
                nullApp.delete();
                System.out.println("after_null_delete_ptr_set=" + (nullApp.ptr() != 0));
                acc.close();
                System.out.println("after_close_null_ptr_set=" + (nullApp.ptr() != 0));
                s.close();
            }
            case "nested_first" -> {
                // Every delete() before the acceptor's, outermost first: each waits, and the acceptor's close() runs
                // them in turn, innermost last.
                App app = new App();
                Sync inner = new Sync(app);
                Sync outer = new Sync(inner);
                int port = freePort();
                SocketAcceptor acc = acceptor(outer, port, 0);
                Socket s = logonPeer(acc, port, 0);
                outer.delete();
                inner.delete();
                app.delete();
                System.out.println("after_deletes_ptrs_set="
                    + (outer.ptr() != 0) + "," + (inner.ptr() != 0) + "," + (app.ptr() != 0));
                acc.close();
                System.out.println("after_close_logout=" + logouts.get());
                System.out.println("after_close_ptrs_set="
                    + (outer.ptr() != 0) + "," + (inner.ptr() != 0) + "," + (app.ptr() != 0));
                s.close();
            }
            case "sync_shared" -> {
                // One wrapper for two acceptors, its delete() asked first: it waits for both.
                App app = new App();
                Sync sync = new Sync(app);
                int p0 = freePort();
                int p1 = freePort();
                SocketAcceptor acc1 = acceptor(sync, p0, 0);
                SocketAcceptor acc2 = acceptor(sync, p1, 1);
                Socket s0 = logonPeer(acc1, p0, 0);
                Socket s1 = logonPeer(acc2, p1, 1);
                System.out.println("logon=" + logons.get());
                sync.delete();
                acc1.close();
                System.out.println("after_close1_logout=" + logouts.get());
                System.out.println("after_close1_sync_ptr_set=" + (sync.ptr() != 0));
                acc2.close();
                System.out.println("after_close2_logout=" + logouts.get());
                System.out.println("after_close2_sync_ptr_set=" + (sync.ptr() != 0));
                s0.close();
                s1.close();
            }
            case "drop_sync", "drop_null" -> {
                // The collection: logged-on acceptors made with a SynchronizedApplication around an App, or with a
                // NullApplication, dropped together with them, the finalizers left to run in any order.
                boolean sync = mode.equals("drop_sync");
                List<Socket> socks = new ArrayList<>();
                int loggedOn = 0;
                for (int i = 0; i < DROP; i++) {
                    int port = freePort();
                    SocketAcceptor acc = acceptor(sync ? new SynchronizedApplication(new App()) : new NullApplication(), port, i);
                    socks.add(sync ? logonPeer(acc, port, i) : logonPeerQuiet(acc, port, i));
                    loggedOn += acc.isLoggedOn() ? 1 : 0;
                }
                System.out.println("acceptors=" + DROP);
                System.out.println("logged_on=" + loggedOn);
                collect();
                System.out.println("logout=" + logouts.get());
                System.out.println("registered=" + registeredAcceptors(DROP));
                for (Socket s : socks) { try { s.close(); } catch (Exception e) {} }
            }
            default -> throw new IllegalArgumentException("unknown mode " + mode);
        }
        System.out.println("end=true");
    }
}
