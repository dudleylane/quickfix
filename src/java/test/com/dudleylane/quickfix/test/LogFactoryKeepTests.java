package com.dudleylane.quickfix.test;

import com.dudleylane.quickfix.*;
import java.lang.reflect.Field;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.util.List;
import java.util.Map;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * #210: a Java LogFactory that returns the SAME Log for several sessions -- its own create() and each
 * session's create(sid) -- must be handed that one object back on EVERY destroy, and the binding must drop
 * its keep only after the last one. The binding keeps each created Log against the GC keyed by its C++
 * address (quickfix.i); without a use count the shared Log has a single map entry, so the first destroy
 * removes it and every later destroy is handed a fresh new Log(cPtr,false) -- a different object, which a
 * factory matching by identity misses -- and, were the map the Log's only root, that first destroy would
 * also let the GC free a Log the engine still holds for the other sessions (the #205 shape).
 *
 * The engine pairs create and destroy one-to-one on a shared address: the Acceptor's own log is created in
 * its constructor and destroyed in ~Acceptor, and each session's log in the Session constructor and ~Session,
 * so two sessions give three creates and three destroys. The acceptor is never started (construction makes
 * the sessions and the global log; delete() destroys them), so these tests need no peer, no poll() and no GC.
 */
public class LogFactoryKeepTests {

    static final class QuietLog extends Log {
        @Override public void clear() {}
        @Override public void backup() {}
        @Override public void onIncoming(String message) {}
        @Override public void onOutgoing(String message) {}
        @Override public void onEvent(String text) {}
    }

    /** Returns one shared Log for every create and records what each destroy is handed. */
    static final class SharedLogFactory extends LogFactory {
        final Log shared = new QuietLog();
        final AtomicInteger creates = new AtomicInteger();
        final List<Log> destroyed = new CopyOnWriteArrayList<>();
        @Override public Log create() { creates.incrementAndGet(); return shared; }
        @Override public Log create(SessionID id) { creates.incrementAndGet(); return shared; }
        @Override public void destroy(Log log) { destroyed.add(log); }
    }

    /** Returns a new Log for every create (the common path) and records both sides. */
    static final class DistinctLogFactory extends LogFactory {
        final List<Log> created = new CopyOnWriteArrayList<>();
        final List<Log> destroyed = new CopyOnWriteArrayList<>();
        @Override public Log create() { Log log = new QuietLog(); created.add(log); return log; }
        @Override public Log create(SessionID id) { Log log = new QuietLog(); created.add(log); return log; }
        @Override public void destroy(Log log) { destroyed.add(log); }
    }

    static final class App extends Application {
        @Override public void onCreate(SessionID id) {}
        @Override public void onLogon(SessionID id) {}
        @Override public void onLogout(SessionID id) {}
        @Override public void toAdmin(Message message, SessionID id) {}
        @Override public void toApp(Message message, SessionID id) {}
        @Override public void fromAdmin(Message message, SessionID id) {}
        @Override public void fromApp(Message message, SessionID id) {}
    }

    static int freePort() throws Exception {
        try (ServerSocket socket = new ServerSocket(0, 1, InetAddress.getByName("127.0.0.1"))) {
            return socket.getLocalPort();
        }
    }

    // A never-started acceptor with two sessions, so the factory sees create() (global) and create(sid) twice.
    static SessionSettings twoSessions(int port, String a, String b) {
        SessionSettings settings = new SessionSettings();
        settings.setFromString("[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\n"
            + "ConnectionType=acceptor\nSocketAcceptPort=" + port + "\n"
            + "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" + a + "\nTargetCompID=T" + a + "\n"
            + "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=" + b + "\nTargetCompID=T" + b + "\n");
        return settings;
    }

    // The number of Logs the LogFactory's binding keep is holding against the GC (quickfix.i's swigLogs map).
    static int bindingHeld(LogFactory factory) throws Exception {
        Field field = LogFactory.class.getDeclaredField("swigLogs");
        field.setAccessible(true);
        return ((Map<?, ?>) field.get(factory)).size();
    }

    // #210: a shared Log is handed back by identity on every destroy, and the keep is dropped only after the
    // last. On master the first destroy removes the sole map entry, so destroys two and three are handed a
    // fresh new Log(cPtr,false) -- a different object -- and a factory matching by identity misses them. That
    // the identity holds on every destroy also proves the entry was present at every release (swigRelease
    // returns the kept Log only while it is held), i.e. the keep is not dropped early.
    public void testASharedLogIsHandedBackByIdentityOnEveryDestroy() throws Exception {
        SharedLogFactory logs = new SharedLogFactory();
        int port = freePort();
        SocketAcceptor acceptor = new SocketAcceptor(new App(), new MemoryStoreFactory(), twoSessions(port, "S210A", "S210B"), logs);
        try {
            Check.equal(3, logs.creates.get(), "the global create() and one create(sid) per session");
            Check.equal(1, bindingHeld(logs), "the shared Log is one entry while it is held");
        } finally {
            acceptor.delete(); // ~Acceptor destroys the global Log and both sessions' Logs
        }
        Check.equal(3, logs.destroyed.size(), "destroy is called once per create");
        long matched = logs.destroyed.stream().filter(log -> log == logs.shared).count();
        Check.equal(3L, matched, "destroys_matched: every destroy is handed the created object (master hands a fresh Log from the second on)");
        Check.equal(0, bindingHeld(logs), "the keep is dropped once, after the last destroy");
    }

    // The common path, a distinct Log per create, still works: each destroy is handed its own create object
    // and the binding holds one entry per Log, each dropped by its single destroy.
    public void testDistinctLogsAreEachHandedBackAndDropped() throws Exception {
        DistinctLogFactory logs = new DistinctLogFactory();
        int port = freePort();
        SocketAcceptor acceptor = new SocketAcceptor(new App(), new MemoryStoreFactory(), twoSessions(port, "S210C", "S210D"), logs);
        try {
            Check.equal(3, logs.created.size(), "three distinct Logs created");
            Check.equal(3, bindingHeld(logs), "each distinct Log is its own entry");
        } finally {
            acceptor.delete();
        }
        Check.equal(3, logs.destroyed.size(), "three destroys");
        Check.isTrue(logs.destroyed.containsAll(logs.created) && logs.created.containsAll(logs.destroyed),
                     "destroy got back exactly the created objects");
        Check.equal(0, bindingHeld(logs), "all keeps dropped");
    }
}
