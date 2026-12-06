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
 * The child JVMs of CloseInCallbackTests (#230). A callback close()s a transport, which close() refuses: closing the
 * transport calling it freed it under the callback's own thread, and the engine read the freed Session when the
 * callback returned -- a heap-use-after-free, the JVM's fatal error on a plain build. A crash is a non-zero exit,
 * which CloseInCallbackTests reads as a failure. Each mode prints key=value lines.
 */
public final class CloseInCallbackChild {
    static volatile AutoCloseable transport;
    // The callback whose next run closes the transport; cleared as it does.
    static volatile String closeIn = "";
    static final CountDownLatch closed = new CountDownLatch(1);
    static final CountDownLatch loggedOn = new CountDownLatch(1);
    static final CountDownLatch loggedOut = new CountDownLatch(1);

    // From the callback closeIn names, once: close() the transport, and print what close() did.
    static void closeFrom(String callback) {
        if (!callback.equals(closeIn)) {
            return;
        }
        closeIn = "";
        System.out.println("callback_close=" + outcome(transport));
        closed.countDown();
    }

    static String outcome(AutoCloseable t) {
        try {
            t.close();
            return "returned";
        } catch (Exception e) {
            return e.toString();
        }
    }

    static final class App extends Application {
        @Override public void onCreate(SessionID id) {}
        @Override public void onLogon(SessionID id) { loggedOn.countDown(); }
        @Override public void onLogout(SessionID id) { loggedOut.countDown(); closeFrom("onLogout"); }
        @Override public void toAdmin(Message message, SessionID id) { closeFrom("toAdmin"); }
        @Override public void toApp(Message message, SessionID id) { closeFrom("toApp"); }
        @Override public void fromAdmin(Message message, SessionID id) { closeFrom("fromAdmin"); }
        @Override public void fromApp(Message message, SessionID id) {}
    }

    static final class CloseLog extends Log {
        @Override public void clear() {}
        @Override public void backup() {}
        @Override public void onIncoming(String message) { closeFrom("onIncoming"); }
        @Override public void onOutgoing(String message) {}
        @Override public void onEvent(String text) {}
    }

    static final class CloseLogFactory extends LogFactory {
        @Override public Log create() { return new CloseLog(); }
        @Override public Log create(SessionID id) { return new CloseLog(); }
        @Override public void destroy(Log log) {}
    }

    static Socket connect(int port) throws Exception {
        for (int t = 0; t < 100; t++) {
            try {
                return new Socket("127.0.0.1", port);
            } catch (ConnectException e) {
                Thread.sleep(50);
            }
        }
        throw new RuntimeException("no listener on " + port);
    }

    // A start()ed acceptor -- reactor, or threaded -- closed from a callback on its own thread as a raw peer logs on:
    // fromAdmin, or the Log's onIncoming. Refused, the callback returns and the Logon goes on.
    static void acceptor(boolean threaded, String callback) throws Exception {
        int port = AppGcChild.freePort();
        SessionSettings settings = AppGcChild.acceptorSettings(port, 0);
        LogFactory logs = callback.equals("onIncoming") ? new CloseLogFactory() : new AppGcChild.QuietLogFactory();
        Acceptor acceptor = threaded ? new ThreadedSocketAcceptor(new App(), new MemoryStoreFactory(), settings, logs)
                                     : new SocketAcceptor(new App(), new MemoryStoreFactory(), settings, logs);
        transport = (AutoCloseable) acceptor;
        closeIn = callback;
        acceptor.start();
        Socket peer = connect(port);
        OutputStream os = peer.getOutputStream();
        os.write(AppGcChild.logonWire(0, 1));
        os.flush();
        System.out.println("parked=" + closed.await(20, TimeUnit.SECONDS));
        System.out.println("logged_on=" + loggedOn.await(20, TimeUnit.SECONDS));
        peer.close();
        System.out.println("logged_out=" + loggedOut.await(20, TimeUnit.SECONDS));
        System.out.println("main_close=" + outcome(transport));
        AutoCloseable again = threaded
            ? new ThreadedSocketAcceptor(new App(), new MemoryStoreFactory(), settings, new AppGcChild.QuietLogFactory())
            : new SocketAcceptor(new App(), new MemoryStoreFactory(), settings, new AppGcChild.QuietLogFactory());
        again.close();
        System.out.println("reconstructed=true");
    }

    // A start()ed initiator -- reactor, or threaded -- closed from toAdmin, on its own thread, as it sends its Logon
    // to a silent server. Refused, the callback returns and the initiator runs on.
    static void initiator(boolean threaded) throws Exception {
        int port = AppGcChild.freePort();
        List<Socket> accepted = new CopyOnWriteArrayList<>();
        try (ServerSocket server = new ServerSocket(port, 5, InetAddress.getByName("127.0.0.1"))) {
            Thread accepter = new Thread(() -> {
                try {
                    while (true) {
                        accepted.add(server.accept());
                    }
                } catch (Exception e) {
                    // closed
                }
            }, "accepter");
            accepter.setDaemon(true);
            accepter.start();
            SessionSettings settings = AppGcChild.initiatorSettings(port, 0);
            Initiator initiator = threaded
                ? new ThreadedSocketInitiator(new App(), new MemoryStoreFactory(), settings, new AppGcChild.QuietLogFactory())
                : new SocketInitiator(new App(), new MemoryStoreFactory(), settings, new AppGcChild.QuietLogFactory());
            transport = (AutoCloseable) initiator;
            closeIn = "toAdmin";
            initiator.start();
            System.out.println("parked=" + closed.await(20, TimeUnit.SECONDS));
            Thread.sleep(200);
            System.out.println("running=" + !initiator.isStopped());
            System.out.println("main_close=" + outcome(transport));
            AutoCloseable again = threaded
                ? new ThreadedSocketInitiator(new App(), new MemoryStoreFactory(), settings, new AppGcChild.QuietLogFactory())
                : new SocketInitiator(new App(), new MemoryStoreFactory(), settings, new AppGcChild.QuietLogFactory());
            again.close();
            System.out.println("reconstructed=true");
        }
        for (Socket s : accepted) {
            s.close();
        }
    }

    // A logged-on threaded acceptor closed from another thread, while the peer disconnects: onLogout runs on the
    // connection thread, and its close() is refused at once. Accepted, it waited for the other thread's stop(), which
    // was joining that connection thread: a deadlock.
    static void logoutClose() throws Exception {
        int port = AppGcChild.freePort();
        SessionSettings settings = AppGcChild.acceptorSettings(port, 0);
        ThreadedSocketAcceptor acceptor = new ThreadedSocketAcceptor(new App(), new MemoryStoreFactory(), settings,
                                                                     new AppGcChild.QuietLogFactory());
        transport = acceptor;
        acceptor.start();
        Socket peer = connect(port);
        OutputStream os = peer.getOutputStream();
        os.write(AppGcChild.logonWire(0, 1));
        os.flush();
        System.out.println("logged_on=" + loggedOn.await(20, TimeUnit.SECONDS));
        closeIn = "onLogout";
        String[] mainClose = {"timed_out"};
        Thread closer = new Thread(() -> mainClose[0] = outcome(acceptor), "closer");
        closer.start();
        Thread.sleep(200);
        peer.close();
        System.out.println("parked=" + closed.await(20, TimeUnit.SECONDS));
        closer.join(30000);
        System.out.println("main_close=" + mainClose[0]);
    }

    // Each of the eight transports, never started, closed from the toApp of a Session.sendToTarget made on this, the
    // main thread: refused, sendToTarget returns. A second toApp is refused and then throws DoNotSend, which the
    // engine expects; the count it leaves is checked by the close() on this thread after it, which frees the
    // transport, whose session then constructs again.
    static void everyTransport() throws Exception {
        int i = 0;
        for (String name : Fixture.TRANSPORTS) {
            boolean ssl = name.contains("SSL");
            for (boolean isAcceptor : new boolean[] {true, false}) {
                String server = "CS" + i;
                String client = "CC" + i;
                ++i;
                SessionSettings settings = isAcceptor ? Fixture.acceptorSettings(Fixture.freePort(), server, client, ssl)
                                                      : Fixture.initiatorSettings(Fixture.freePort(), server, client, ssl);
                String sender = isAcceptor ? server : client;
                String target = isAcceptor ? client : server;
                SessionID id = new SessionID("FIX.4.2", sender, target);
                Fixture.Recorder app = new Fixture.Recorder();
                AutoCloseable t = isAcceptor ? Fixture.acceptor(name, app, new MemoryStoreFactory(), settings, null)
                                             : Fixture.initiator(name, app, new MemoryStoreFactory(), settings, null);
                String key = name + (isAcceptor ? "Acceptor" : "Initiator");
                String[] callback = {"no-callback"};
                app.onToApp = (m, sid) -> callback[0] = outcome(t);
                System.out.println(key + ".sent=" + Session.sendToTarget(order(sender, target), id));
                System.out.println(key + ".callback_close=" + callback[0]);
                callback[0] = "no-callback";
                app.onToApp = (m, sid) -> {
                    callback[0] = outcome(t);
                    throw new DoNotSend();
                };
                System.out.println(key + ".donotsend_sent=" + Session.sendToTarget(order(sender, target), id));
                System.out.println(key + ".donotsend_close=" + callback[0]);
                System.out.println(key + ".main_close=" + outcome(t));
                AutoCloseable again = isAcceptor ? Fixture.acceptor(name, new Fixture.Recorder(), new MemoryStoreFactory(), settings, null)
                                                 : Fixture.initiator(name, new Fixture.Recorder(), new MemoryStoreFactory(), settings, null);
                again.close();
                System.out.println(key + ".reconstructed=true");
            }
        }
        System.out.println("parked=true");
    }

    // A transport closed from a LogFactory's create, which another transport's construction calls on this thread:
    // refused too -- any transport, from inside any callback -- and closed from here once the construction is done.
    static void logFactory() throws Exception {
        AutoCloseable first = new SocketInitiator(new App(), new MemoryStoreFactory(),
                                                  AppGcChild.initiatorSettings(AppGcChild.freePort(), 1),
                                                  new AppGcChild.QuietLogFactory());
        String[] factoryClose = {"no-callback"};
        LogFactory closing = new LogFactory() {
            @Override public Log create() { return new AppGcChild.QuietLog(); }
            @Override public Log create(SessionID id) {
                factoryClose[0] = outcome(first);
                return new AppGcChild.QuietLog();
            }
            @Override public void destroy(Log log) {}
        };
        AutoCloseable second = new SocketAcceptor(new App(), new MemoryStoreFactory(),
                                                  AppGcChild.acceptorSettings(AppGcChild.freePort(), 2), closing);
        System.out.println("callback_close=" + factoryClose[0]);
        System.out.println("main_close=" + outcome(first));
        System.out.println("second_close=" + outcome(second));
        System.out.println("parked=true");
    }

    static Message order(String sender, String target) {
        Message m = new Message();
        m.getHeader().setField(new StringField(8, "FIX.4.2"));
        m.getHeader().setField(new StringField(35, "D"));
        m.getHeader().setField(new StringField(49, sender));
        m.getHeader().setField(new StringField(56, target));
        return m;
    }

    public static void main(String[] a) throws Exception {
        String mode = a[0];
        System.out.println("mode=" + mode);
        switch (mode) {
        case "acc_reactor" -> acceptor(false, "fromAdmin");
        case "acc_threaded" -> acceptor(true, "fromAdmin");
        case "log_incoming" -> acceptor(false, "onIncoming");
        case "ini_reactor" -> initiator(false);
        case "ini_threaded" -> initiator(true);
        case "logout_close" -> logoutClose();
        case "every_transport" -> everyTransport();
        case "log_factory" -> logFactory();
        default -> throw new IllegalArgumentException("unknown mode " + mode);
        }
        System.out.println("end=true");
        System.out.flush();
        // A refusal that went wrong could leave a thread inside the engine: exit without the shutdown hook's wait.
        Runtime.getRuntime().halt(0);
    }
}
