package com.dudleylane.quickfix.test;

import com.dudleylane.quickfix.*;
import com.dudleylane.quickfix.field.BeginString;
import com.dudleylane.quickfix.field.MsgType;
import com.dudleylane.quickfix.field.SenderCompID;
import com.dudleylane.quickfix.field.TargetCompID;
import java.lang.ref.WeakReference;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.function.Function;
import java.util.function.Supplier;

/**
 * What a transport hands out of itself -- a Session from lookupSession, registerSession or getSession, a session's
 * store and log, and the transport's log -- points into the transport. Each such view holds its transport, so the GC
 * never finalizes one a view can reach; close() or delete() ends its views first; and a constructor that throws ends
 * those of the sessions it had made: a call through one then throws NullPointerException instead of reaching freed
 * memory (#197). What a transport was made with is returned as the very object, and getSessionSettings and a
 * session's getAllowedRemoteAddresses as copies. None of these transports is started, so none listens or connects.
 *
 * Another thread can close the transport of the session a lookup found before its view is kept. A Session it then
 * handed out outlived its transport, and a call through it read freed memory (GHSA-pj86-5g8j-376h). So did one that a
 * transport's constructor on one thread handed out of a session that another thread's was making, and freed when it
 * threw. Such a lookup returns null, as one of a session that is not there.
 */
public class TransportViewTests {
    interface Maker {
        Object make(Application application, MessageStoreFactory store, SessionSettings settings, LogFactory logs);
    }

    record Kind(String name, boolean acceptor, Maker maker) {
        Object make(Application application, MessageStoreFactory store, SessionSettings settings) {
            return maker.make(application, store, settings, null);
        }
    }

    static final List<Kind> KINDS = List.of(
        new Kind("SocketAcceptor", true,
                 (a, s, t, l) -> l == null ? new SocketAcceptor(a, s, t) : new SocketAcceptor(a, s, t, l)),
        new Kind("SocketInitiator", false,
                 (a, s, t, l) -> l == null ? new SocketInitiator(a, s, t) : new SocketInitiator(a, s, t, l)),
        new Kind("ThreadedSocketAcceptor", true,
                 (a, s, t, l) -> l == null ? new ThreadedSocketAcceptor(a, s, t) : new ThreadedSocketAcceptor(a, s, t, l)),
        new Kind("ThreadedSocketInitiator", false,
                 (a, s, t, l) -> l == null ? new ThreadedSocketInitiator(a, s, t) : new ThreadedSocketInitiator(a, s, t, l)),
        new Kind("SSLSocketAcceptor", true,
                 (a, s, t, l) -> l == null ? new SSLSocketAcceptor(a, s, t) : new SSLSocketAcceptor(a, s, t, l)),
        new Kind("SSLSocketInitiator", false,
                 (a, s, t, l) -> l == null ? new SSLSocketInitiator(a, s, t) : new SSLSocketInitiator(a, s, t, l)),
        new Kind("ThreadedSSLSocketAcceptor", true,
                 (a, s, t, l) -> l == null ? new ThreadedSSLSocketAcceptor(a, s, t)
                                           : new ThreadedSSLSocketAcceptor(a, s, t, l)),
        new Kind("ThreadedSSLSocketInitiator", false,
                 (a, s, t, l) -> l == null ? new ThreadedSSLSocketInitiator(a, s, t)
                                           : new ThreadedSSLSocketInitiator(a, s, t, l)));

    /**
     * With take, keeps a view of each session it is told of, from onCreate. With onCreated, calls it with each
     * session's ID from onCreate, and keeps what it returns in seen.
     */
    static class App extends Application {
        final boolean take;
        final List<Session> taken = new ArrayList<>();
        final Function<SessionID, Object> onCreated;
        final List<Object> seen = new ArrayList<>();

        App(boolean take, Function<SessionID, Object> onCreated) {
            this.take = take;
            this.onCreated = onCreated;
        }

        App(boolean take) {
            this(take, null);
        }

        App(Function<SessionID, Object> onCreated) {
            this(false, onCreated);
        }

        App() {
            this(false);
        }

        @Override public void onCreate(SessionID id) {
            if (take) {
                taken.add(Session.lookupSession(id));
            }
            if (onCreated != null) {
                seen.add(onCreated.apply(id));
            }
        }
        @Override public void onLogon(SessionID id) {}
        @Override public void onLogout(SessionID id) {}
        @Override public void toAdmin(Message message, SessionID id) {}
        @Override public void toApp(Message message, SessionID id) {}
        @Override public void fromAdmin(Message message, SessionID id) {}
        @Override public void fromApp(Message message, SessionID id) {}
    }

    static final class QuietLog extends Log {
        @Override public void clear() {}
        @Override public void backup() {}
        @Override public void onIncoming(String message) {}
        @Override public void onOutgoing(String message) {}
        @Override public void onEvent(String text) {}
    }

    /**
     * Runs probe from the first destroy, which a delete makes for its first session's log while its second session is
     * still there, and keeps what it returned, or threw, for the test to check once the delete is over.
     */
    static final class ProbingLogFactory extends LogFactory {
        Supplier<Object[]> probe;
        Object[] seen;
        Throwable thrown;

        @Override public Log create() {
            return new QuietLog();
        }

        @Override public Log create(SessionID id) {
            return new QuietLog();
        }

        @Override public void destroy(Log log) {
            Supplier<Object[]> run = probe;
            probe = null;
            if (run != null) {
                try {
                    seen = run.get();
                } catch (Throwable e) {
                    thrown = e;
                }
            }
        }
    }

    /** What call returns on a thread of its own. */
    static <T> T elsewhere(Supplier<T> call) {
        List<T> result = new ArrayList<>();
        List<Throwable> thrown = new ArrayList<>();
        Thread thread = new Thread(() -> {
            try {
                result.add(call.get());
            } catch (Throwable e) {
                thrown.add(e);
            }
        }, "elsewhere");
        thread.start();
        try {
            thread.join();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new AssertionError(e);
        }
        if (!thrown.isEmpty()) {
            throw new AssertionError("on another thread", thrown.get(0));
        }
        return result.get(0);
    }

    /** Settings for kind with a session from each sender to TV. */
    static SessionSettings settings(Kind kind, String... senders) {
        boolean ssl = kind.name().contains("SSL");
        StringBuilder text = new StringBuilder("[DEFAULT]\nStartTime=00:00:00\nEndTime=00:00:00\nUseDataDictionary=N\n");
        if (kind.acceptor()) {
            text.append("ConnectionType=acceptor\nSocketAcceptPort=1\n");
            if (ssl) {
                text.append("ServerCertificateFile=").append(Fixture.cert("127_0_0_1_server.crt"))
                    .append("\nServerCertificateKeyFile=").append(Fixture.cert("127_0_0_1_server.key")).append('\n');
            }
        } else {
            text.append("ConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=1\nHeartBtInt=30\n");
            if (ssl) {
                text.append("CertificationAuthoritiesFile=").append(Fixture.cert("certs/cacert.pem"))
                    .append("\nClientCertificateFile=").append(Fixture.cert("127_0_0_1_client.crt"))
                    .append("\nClientCertificateKeyFile=").append(Fixture.cert("127_0_0_1_client.key")).append('\n');
            }
        }
        for (String sender : senders) {
            text.append("[SESSION]\nBeginString=FIX.4.2\nSenderCompID=").append(sender).append("\nTargetCompID=TV\n");
        }
        return Fixture.settings(text.toString());
    }

    static SessionID id(String sender) {
        return new SessionID("FIX.4.2", sender, "TV");
    }

    /** A message's text from sender to TV, which lookupSession's string overload reads the session from. */
    static String header(String sender) {
        Message message = new Message();
        message.getHeader().setField(BeginString.FIELD, "FIX.4.2");
        message.getHeader().setField(SenderCompID.FIELD, sender);
        message.getHeader().setField(TargetCompID.FIELD, "TV");
        message.getHeader().setField(MsgType.FIELD, MsgType.Heartbeat);
        return message.toString();
    }

    static Session getSession(Object transport, SessionID id) {
        return transport instanceof Initiator initiator ? initiator.getSession(id) : ((Acceptor) transport).getSession(id);
    }

    static Log getLog(Object transport) {
        return transport instanceof Initiator initiator ? initiator.getLog() : ((Acceptor) transport).getLog();
    }

    static void close(Object transport) throws Exception {
        ((AutoCloseable) transport).close();
    }

    static Object owner(Object view) throws Exception {
        Field field = view.getClass().getDeclaredField("swigOwner");
        field.setAccessible(true);
        return field.get(view);
    }

    static void ended(Object view, String what) {
        try {
            Check.raises(NullPointerException.class, () -> {
                if (view instanceof Session session) {
                    session.getSessionID();
                } else if (view instanceof Log log) {
                    log.onEvent("ended");
                } else {
                    ((MessageStore) view).getNextSenderMsgSeqNum();
                }
            });
        } catch (AssertionError e) {
            throw new AssertionError(what + ": " + e.getMessage(), e);
        }
    }

    /** The address a view points at. */
    static long address(Object view) {
        try {
            Field field = view.getClass().getDeclaredField("swigCPtr");
            field.setAccessible(true);
            return field.getLong(view);
        } catch (ReflectiveOperationException e) {
            throw new AssertionError(e);
        }
    }

    /** A session's view, its store's, its log's and its transport's log's addresses. */
    static long[] addresses(Object transport, Session session) {
        return new long[] {address(session), address(session.getStore()), address(session.getLog()),
                           address(getLog(transport))};
    }

    private static boolean ask(String name, long address) {
        try {
            Method method = Class.forName("com.dudleylane.quickfix.Views").getDeclaredMethod(name, long.class);
            method.setAccessible(true);
            return (Boolean) method.invoke(null, address);
        } catch (ReflectiveOperationException e) {
            throw new AssertionError(e);
        }
    }

    /** Whether the binding counts address as made, and whether a delete under way has marked it. */
    static boolean isMade(long address) {
        return ask("isMade", address);
    }

    /**
     * Of addresses(...), the ones made themselves: the session's and the transport's log's. A session's store and log
     * follow their session.
     */
    static long[] madeOf(long[] addresses) {
        return new long[] {addresses[0], addresses[3]};
    }

    /** An owning-nothing proxy of type at address, as the binding's wrappers make one before handing it out. */
    static <T> T proxy(Class<T> type, long address) {
        try {
            Constructor<T> constructor = type.getDeclaredConstructor(long.class, boolean.class);
            constructor.setAccessible(true);
            return constructor.newInstance(address, false);
        } catch (ReflectiveOperationException e) {
            throw new AssertionError(e);
        }
    }

    /** What the binding's wrappers hand out of view, by reflection: Views.session or Views.log. */
    static Object handOut(Class<?> type, Object view, long address, Object owner) {
        try {
            Method method = Class.forName("com.dudleylane.quickfix.Views")
                                .getDeclaredMethod(type == Session.class ? "session" : "log", type, long.class,
                                                   Object.class);
            method.setAccessible(true);
            return method.invoke(null, view, address, owner);
        } catch (ReflectiveOperationException e) {
            throw new AssertionError(e);
        }
    }

    static boolean isMarked(long address) {
        return ask("isMarked", address);
    }

    static int transportViewCount() throws Exception {
        Method count = Class.forName("com.dudleylane.quickfix.Views").getDeclaredMethod("transportViewCount");
        count.setAccessible(true);
        return (Integer) count.invoke(null);
    }

    /** How many sessions onCreate has told the application of on this thread while its constructors run. */
    static int toldCount() {
        try {
            Method count = Class.forName("com.dudleylane.quickfix.Views").getDeclaredMethod("toldCount");
            count.setAccessible(true);
            return (Integer) count.invoke(null);
        } catch (ReflectiveOperationException e) {
            throw new AssertionError(e);
        }
    }

    /** The count once the views earlier tests dropped are collected: the same twice, a GC apart. */
    static int settledTransportViewCount() throws Exception {
        int last = -1;
        int count = transportViewCount();
        while (count != last) {
            last = count;
            System.gc();
            Thread.sleep(20);
            count = transportViewCount();
        }
        return count;
    }

    public void testViewsEndWithTheirTransport() throws Exception {
        for (Kind kind : KINDS) {
            String sender = "V" + kind.name();
            SessionID id = id(sender);
            Object made = kind.make(new App(), new MemoryStoreFactory(), settings(kind, sender));
            Map<String, Object> views = new LinkedHashMap<>();
            views.put("lookupSession", Session.lookupSession(id));
            views.put("lookupSession(string)", Session.lookupSession(header(sender), false));
            views.put("registerSession", Session.registerSession(id));
            Session session = getSession(made, id);
            views.put("getSession", session);
            for (Map.Entry<String, Object> view : views.entrySet()) {
                Session viewed = (Session) view.getValue();
                Check.equal(sender, viewed.getSessionID().getSenderCompID().getValue(), kind.name() + ": " + view.getKey());
            }
            MessageStore store = session.getStore();
            Log sessionLog = session.getLog();
            Log log = getLog(made);
            StringSet addresses = session.getAllowedRemoteAddresses();
            Check.equal(1L, store.getNextSenderMsgSeqNum(), kind.name() + ": getStore");
            sessionLog.onEvent("alive");
            log.onEvent("alive");
            views.put("Session.getStore", store);
            views.put("Session.getLog", sessionLog);
            views.put("getLog", log);
            close(made);
            for (Map.Entry<String, Object> view : views.entrySet()) {
                ended(view.getValue(), kind.name() + ": " + view.getKey());
            }
            Check.isTrue(addresses.isEmpty(), kind.name() + ": getAllowedRemoteAddresses is a copy");
        }
    }

    public void testViewsHoldTheirTransport() throws Exception {
        for (Kind kind : KINDS) {
            String sender = "VH" + kind.name();
            SessionID id = id(sender);
            Object made = kind.make(new App(), new MemoryStoreFactory(), settings(kind, sender));
            Session session = getSession(made, id);
            for (Session view : List.of(Session.lookupSession(id), Session.registerSession(id), session)) {
                Check.isTrue(owner(view) == made, kind.name() + ": a session's view holds its transport");
            }
            Check.isTrue(owner(getLog(made)) == made, kind.name() + ": getLog holds its transport");
            Check.isTrue(owner(session.getStore()) == session && owner(session.getLog()) == session,
                         kind.name() + ": a session's store and log hold its view");
            close(made);
        }
    }

    private static Object[] madeElsewhere() {
        Kind kind = KINDS.get(0);
        Object made = kind.make(new App(), new MemoryStoreFactory(), settings(kind, "VHOLD"));
        return new Object[] {getSession(made, id("VHOLD")), new WeakReference<>(made)};
    }

    public void testAViewHoldsItsTransport() throws Exception {
        Object[] made = madeElsewhere();
        Session view = (Session) made[0];
        @SuppressWarnings("unchecked") WeakReference<Object> transport = (WeakReference<Object>) made[1];
        made = null;
        for (int i = 0; i < 5 && transport.get() != null; ++i) {
            System.gc();
            Thread.sleep(20);
        }
        Check.isTrue(transport.get() != null, "the view holds its transport");
        Check.equal("VHOLD", view.getSessionID().getSenderCompID().getValue(), "the view");
        close(transport.get());
        ended(view, "after close()");
    }

    public void testAViewOnCreateTookGetsItsTransport() throws Exception {
        Kind kind = KINDS.get(1);
        App app = new App(true);
        Object made = kind.make(app, new MemoryStoreFactory(), settings(kind, "VOWN"));
        Check.equal(1, app.taken.size(), "views taken");
        Check.isTrue(owner(app.taken.get(0)) == made, "its transport, once made");
        close(made);
        ended(app.taken.get(0), "after close()");
    }

    public void testAFailedConstructorEndsTheViewsOnCreateTook() throws Exception {
        for (Kind kind : KINDS) {
            // VB exists already, so a transport with VA and VB makes VA, whose onCreate takes a view of it, and then
            // throws at VB, freeing VA.
            String first = "VB" + kind.name();
            String second = "VA" + kind.name();
            Object holder = kind.make(new App(), new MemoryStoreFactory(), settings(kind, first));
            Session live = Session.lookupSession(id(first));
            App app = new App(true);
            Check.raises(ConfigError.class, () -> kind.make(app, new MemoryStoreFactory(), settings(kind, second, first)));
            Check.equal(1, app.taken.size(), kind.name() + ": views taken");
            ended(app.taken.get(0), kind.name());
            Check.isTrue(Session.lookupSession(id(second)) == null, kind.name() + ": freed");
            // A view of a session that still exists is left alone.
            Check.equal(first, live.getSessionID().getSenderCompID().getValue(), kind.name() + ": a live session's view");
            close(holder);
            ended(live, kind.name() + ": after close()");
        }
    }

    public void testAViewDroppedIsNoLongerKept() throws Exception {
        Kind kind = KINDS.get(0);
        Object made = kind.make(new App(), new MemoryStoreFactory(), settings(kind, "VDROP"));
        int before = settledTransportViewCount();
        Session view = getSession(made, id("VDROP"));
        Check.equal(before + 1, transportViewCount(), "kept");
        view = null;
        Check.isTrue(Check.eventually(10, () -> {
            System.gc();
            try {
                return transportViewCount() == before;
            } catch (Exception e) {
                throw new AssertionError(e);
            }
        }), "dropped once the GC collects it");
        close(made);
    }

    public void testWhatATransportHasIsMadeUntilItIsDeleted() throws Exception {
        for (Kind kind : KINDS) {
            String sender = "VM" + kind.name();
            Object made = kind.make(new App(), new MemoryStoreFactory(), settings(kind, sender));
            long[] addresses = addresses(made, getSession(made, id(sender)));
            for (long address : madeOf(addresses)) {
                Check.isTrue(isMade(address), kind.name() + ": made");
            }
            close(made);
            for (long address : addresses) {
                Check.isTrue(!isMade(address), kind.name() + ": made after close()");
                Check.isTrue(!isMarked(address), kind.name() + ": marked after close()");
            }
        }
        // A delete the finalizer makes, on a thread of its own: over once its first address is not made or marked.
        long[] addresses = madeAndDropped();
        Check.isTrue(Check.eventually(10, () -> {
            System.gc();
            return !isMade(addresses[0]) && !isMarked(addresses[0]);
        }), "finalized");
        for (long address : addresses) {
            Check.isTrue(!isMade(address), "made after the finalizer's delete");
            Check.isTrue(!isMarked(address), "marked after the finalizer's delete");
        }
    }

    private static long[] madeAndDropped() {
        Kind kind = KINDS.get(0);
        Object made = kind.make(new App(), new MemoryStoreFactory(), settings(kind, "VMF"));
        long[] addresses = addresses(made, getSession(made, id("VMF")));
        for (long address : madeOf(addresses)) {
            Check.isTrue(isMade(address), "made");
        }
        return addresses;
    }

    public void testWhatADeleteWillFreeIsHandedOutOnlyOnItsThread() throws Exception {
        for (Kind kind : KINDS) {
            String name = kind.name();
            SessionID second = id("VDB" + name);
            ProbingLogFactory factory = new ProbingLogFactory();
            Object made = kind.maker().make(new App(), new MemoryStoreFactory(),
                                            settings(kind, "VDA" + name, "VDB" + name), factory);
            long address = address(getSession(made, second));
            factory.probe = () -> {
                Session own = Session.lookupSession(second);
                return new Object[] {isMarked(address), isMade(address), own, own == null ? null : own.getStore(),
                                     own == null ? null : own.getLog(),
                                     elsewhere(() -> Session.lookupSession(second))};
            };
            close(made);
            if (factory.thrown != null) {
                throw new AssertionError(name + ": in the delete", factory.thrown);
            }
            Object[] seen = factory.seen;
            Check.isTrue(seen != null, name + ": the delete destroyed a log");
            Check.isTrue((Boolean) seen[0] && !(Boolean) seen[1], name + ": marked, and not made, in the delete");
            Check.isTrue(seen[2] instanceof Session, name + ": the deleting thread's lookup");
            Check.isTrue(seen[3] instanceof MessageStore, name + ": the deleting thread's getStore()");
            Check.isTrue(seen[4] instanceof Log, name + ": the deleting thread's getLog()");
            for (int i = 2; i < 5; ++i) {
                ended(seen[i], name + ": the deleting thread's view, after close()");
            }
            Check.isTrue(seen[5] == null, name + ": another thread's lookup");
            Check.isTrue(!isMarked(address), name + ": marked after close()");
        }
    }

    public void testAViewIsHandedOutOnlyAsWhatIsMadeThere() throws Exception {
        for (Kind kind : KINDS) {
            String name = kind.name(), sender = "VT" + name;
            Object made = kind.make(new App(), new MemoryStoreFactory(), settings(kind, sender));
            // A session's, its store's, its log's and the transport's log's addresses.
            long[] addresses = addresses(made, getSession(made, id(sender)));
            ArrayList<Object> kept = new ArrayList<>();
            for (int i = 0; i < 4; ++i) {
                Session session = proxy(Session.class, addresses[i]);
                Object handed = handOut(Session.class, session, addresses[i], null);
                Log log = proxy(Log.class, addresses[i]);
                Object logHanded = handOut(Log.class, log, addresses[i], made);
                if (i == 0) {
                    Check.isTrue(handed == session, name + ": a session's view of the session");
                    kept.add(session);
                } else {
                    Check.isTrue(handed == null && address(session) == 0, name + ": a session's view at " + i);
                }
                if (i == 3) {
                    Check.isTrue(logHanded == log, name + ": a transport's log's view of its log");
                    kept.add(log);
                } else {
                    Check.isTrue(logHanded == null && address(log) == 0, name + ": a transport's log's view at " + i);
                }
            }
            close(made);
            for (Object each : kept) {
                Check.equal(0L, address(each), name + ": a view kept, after close()");
            }
        }
    }

    /**
     * From onCreate: this thread's view of the session, its store's and its log's, another thread's view, and what
     * another thread's registerSession returns.
     */
    static Object onBothThreads(SessionID id) {
        try {
            Session own = Session.lookupSession(id);
            return new Object[] {own, own == null ? null : own.getStore(), own == null ? null : own.getLog(),
                                 elsewhere(() -> Session.lookupSession(id)),
                                 elsewhere(() -> Session.registerSession(id))};
        } catch (Throwable e) {
            return e;
        }
    }

    /**
     * What onBothThreads returned in app's only onCreate, checked: this thread's three views, then another's, and
     * another's registration.
     */
    static Object[] seenOnBothThreads(App app, String what) {
        Check.equal(1, app.seen.size(), what + ": onCreate");
        if (app.seen.get(0) instanceof Throwable e) {
            throw new AssertionError(what + ": in onCreate", e);
        }
        Object[] seen = (Object[]) app.seen.get(0);
        Check.isTrue(seen[0] instanceof Session, what + ": the constructor's thread's lookup");
        Check.isTrue(seen[1] instanceof MessageStore, what + ": the constructor's thread's getStore()");
        Check.isTrue(seen[2] instanceof Log, what + ": the constructor's thread's getLog()");
        Check.isTrue(seen[3] == null, what + ": another thread's lookup");
        Check.isTrue(seen[4] == null, what + ": another thread's registerSession");
        return seen;
    }

    public void testWhatAConstructorIsMakingIsHandedOutOnlyOnItsThread() throws Exception {
        for (Kind kind : KINDS) {
            String name = kind.name();
            // VCB exists already, so a transport with VCA and VCB makes VCA and then throws at VCB, freeing VCA.
            String existing = "VCB" + name, making = "VCA" + name;
            Object holder = kind.make(new App(), new MemoryStoreFactory(), settings(kind, existing));
            App failing = new App(TransportViewTests::onBothThreads);
            Check.raises(ConfigError.class,
                         () -> kind.make(failing, new MemoryStoreFactory(), settings(kind, making, existing)));
            Object[] taken = seenOnBothThreads(failing, name);
            for (int i = 0; i < 3; ++i) {
                ended(taken[i], name + ": after the constructor threw");
            }
            Check.equal(0, toldCount(), name + ": told, after the constructor threw");
            // One that returns: from then on, what it made is handed out on any thread, and nothing registered it
            // meanwhile.
            App app = new App(TransportViewTests::onBothThreads);
            Object made = kind.make(app, new MemoryStoreFactory(), settings(kind, making));
            Object[] own = seenOnBothThreads(app, name);
            Check.isTrue(!Session.isSessionRegistered(id(making)), name + ": registered by another thread meanwhile");
            Check.equal(0, toldCount(), name + ": told, after the constructor returned");
            Session view = elsewhere(() -> Session.lookupSession(id(making)));
            Check.isTrue(view != null && owner(view) == made, name + ": another thread's lookup, once made");
            Check.equal(making, view.getSessionID().getSenderCompID().getValue(), name + ": another thread's view");
            Check.equal(1L, ((MessageStore) own[1]).getNextSenderMsgSeqNum(), name + ": the store's view, once made");
            close(made);
            for (Object each : List.of(own[0], own[1], own[2], view)) {
                ended(each, name + ": after close()");
            }
            close(holder);
        }
    }

    /** What onCreated returned in app's only onCreate, or the AssertionError it threw. */
    static Object seenOnce(App app, String what) {
        Check.equal(1, app.seen.size(), what + ": onCreate");
        if (app.seen.get(0) instanceof Throwable e) {
            throw new AssertionError(what + ": in onCreate", e);
        }
        return app.seen.get(0);
    }

    public void testWhatAConstructorIsMakingIsNotHandedOutToAnother() throws Exception {
        Kind initiator = KINDS.get(1);
        for (Kind kind : KINDS) {
            String name = kind.name(), making = "VXA" + name, other = "VXB" + name;
            // While kind's transport makes VXA, another thread makes a SocketInitiator with VXB, whose onCreate looks
            // up both.
            App looking = new App(id -> new Session[] {Session.lookupSession(id(making)),
                                                       Session.lookupSession(id(other))});
            App app = new App(id -> {
                try {
                    return elsewhere(() -> initiator.make(looking, new MemoryStoreFactory(),
                                                          settings(initiator, other)));
                } catch (Throwable e) { // one a callback lets out ends the process
                    return e;
                }
            });
            Object made = kind.make(app, new MemoryStoreFactory(), settings(kind, making));
            Object second = seenOnce(app, name);
            Session[] seen = (Session[]) seenOnce(looking, name + ": the other transport");
            Check.isTrue(seen[0] == null, name + ": the other constructor's session");
            Check.isTrue(seen[1] != null, name + ": its own session");
            Check.equal(other, seen[1].getSessionID().getSenderCompID().getValue(), name + ": its own session's view");
            Check.equal(0, toldCount(), name + ": told, after");
            close(second);
            close(made);
            ended(seen[1], name + ": its own session's view, after close()");
        }
    }

    public void testAConstructorInsideOnCreateLeavesWhatOnCreateWasToldOf() throws Exception {
        Kind initiator = KINDS.get(1);
        for (Kind kind : KINDS) {
            String name = kind.name(), making = "VNA" + name, inner = "VNB" + name;
            App innerApp = new App(true);
            List<Object> made = new ArrayList<>();
            // From kind's onCreate, makes a SocketInitiator with VNB on the same thread, then looks VNA up again.
            App app = new App(id -> {
                try {
                    made.add(initiator.make(innerApp, new MemoryStoreFactory(), settings(initiator, inner)));
                    return new Object[] {toldCount(), Session.lookupSession(id)};
                } catch (Throwable e) { // one a callback lets out ends the process
                    return e;
                }
            });
            made.add(kind.make(app, new MemoryStoreFactory(), settings(kind, making)));
            Object[] seen = (Object[]) seenOnce(app, name);
            Check.equal(1, seen[0], name + ": told, once the inner constructor returned");
            Session again = (Session) seen[1];
            Check.isTrue(again != null, name + ": its session, once the inner constructor returned");
            Check.equal(making, again.getSessionID().getSenderCompID().getValue(), name + ": its session's view");
            Check.equal(1, innerApp.taken.size(), name + ": the inner onCreate");
            Session taken = innerApp.taken.get(0);
            Check.isTrue(taken != null, name + ": the inner onCreate's lookup");
            Check.equal(inner, taken.getSessionID().getSenderCompID().getValue(), name + ": the inner session's view");
            Check.equal(0, toldCount(), name + ": told, after");
            for (Object each : made) {
                close(each);
            }
            ended(again, name + ": after close()");
            ended(taken, name + ": the inner session's view, after close()");
        }
    }

    public void testAConstructorOnAVirtualThreadHandsOutWhatItsOnCreateIsToldOf() throws Exception {
        // A virtual thread stays on its carrier while a transport's constructor, a native call, runs on it: its
        // onCreate's views are handed out there, as on a platform thread, and not on another thread.
        for (Kind kind : KINDS) {
            String name = kind.name() + " on a virtual thread", making = "VVA" + kind.name();
            App app = new App(TransportViewTests::onBothThreads);
            Object[] made = new Object[1];
            Throwable[] thrown = new Throwable[1];
            Thread thread = Thread.ofVirtual().start(() -> {
                try {
                    made[0] = kind.make(app, new MemoryStoreFactory(), settings(kind, making));
                } catch (Throwable e) {
                    thrown[0] = e;
                }
            });
            thread.join();
            if (thrown[0] != null) {
                throw new AssertionError(name, thrown[0]);
            }
            Object[] own = seenOnBothThreads(app, name);
            Check.isTrue(!Session.isSessionRegistered(id(making)), name + ": registered by another thread meanwhile");
            close(made[0]);
            for (int i = 0; i < 3; ++i) {
                ended(own[i], name + ": after close()");
            }
        }
    }

    static void closing(Object transport) {
        try {
            close(transport);
        } catch (Exception e) {
            throw new AssertionError(e);
        }
    }

    /**
     * What a wrapper returns once its native call has found address, of type and owned by owner, and that it is null,
     * and its new view ended.
     */
    static void notHandedOut(Class<?> type, long address, Object owner, String what) {
        Object found = proxy(type, address);
        Check.isTrue(handOut(type, found, address, owner) == null, what + ": handed out");
        Check.equal(0L, address(found), what + ": its view");
    }

    public void testALookupWhoseSessionIsFreedBeforeItsViewIsKeptGetsNull() throws Exception {
        for (Kind kind : KINDS) {
            String sender = "VK" + kind.name();
            Object made = kind.make(new App(), new MemoryStoreFactory(), settings(kind, sender));
            Session session = getSession(made, id(sender));
            // What the native calls find: the session, its log and the transport's log. Then another thread's close().
            long[] found = addresses(made, session);
            elsewhere(() -> {
                closing(made);
                return Boolean.TRUE;
            });
            notHandedOut(Session.class, found[0], null, kind.name() + ": a lookup's session");
            notHandedOut(Session.class, found[0], made, kind.name() + ": getSession's");
            notHandedOut(Log.class, found[2], session, kind.name() + ": a session's log");
            notHandedOut(Log.class, found[3], made, kind.name() + ": the transport's log");
        }
    }

    public void testAConstructorsLookupWhoseSessionIsFreedBeforeItsViewIsKeptGetsNull() throws Exception {
        // A thread inside a transport's constructor is let off only for the sessions its own onCreate was told of.
        for (Kind kind : KINDS) {
            String other = "VKO" + kind.name(), making = "VKM" + kind.name();
            Object made = kind.make(new App(), new MemoryStoreFactory(), settings(kind, other));
            long found = address(getSession(made, id(other)));
            App app = new App(id -> {
                try {
                    elsewhere(() -> {
                        closing(made);
                        return Boolean.TRUE;
                    });
                    notHandedOut(Session.class, found, null, kind.name() + ": another transport's session");
                    return Session.lookupSession(id);
                } catch (Throwable e) { // one a callback lets out ends the process
                    return e;
                }
            });
            Object constructed = kind.make(app, new MemoryStoreFactory(), settings(kind, making));
            Session own = (Session) seenOnce(app, kind.name());
            Check.isTrue(owner(own) == constructed, kind.name() + ": its own session's view");
            close(constructed);
            ended(own, kind.name() + ": after close()");
        }
    }

    public void testSessionSettingsAreACopy() throws Exception {
        Kind kind = KINDS.get(1);
        SocketInitiator made = (SocketInitiator) kind.make(new App(), new MemoryStoreFactory(), settings(kind, "VSET"));
        Dictionary dictionary = made.getSessionSettings(id("VSET"));
        Check.isTrue(made.getSessionSettings(id("VNONE")) == null, "no such session");
        close(made);
        Check.equal("VSET", dictionary.getString("SenderCompID"), "after close()");
    }

    public void testWhatATransportWasMadeWithIsReturnedItself() throws Exception {
        for (Kind kind : KINDS) {
            App app = new App();
            MemoryStoreFactory store = new MemoryStoreFactory();
            Object made = kind.make(app, store, settings(kind, "VW" + kind.name()));
            Application application = made instanceof Initiator initiator ? initiator.getApplication()
                                                                          : ((Acceptor) made).getApplication();
            MessageStoreFactory factory = made instanceof Initiator initiator ? initiator.getMessageStoreFactory()
                                                                              : ((Acceptor) made).getMessageStoreFactory();
            Check.isTrue(application == app, kind.name() + ": getApplication");
            Check.isTrue(factory == store, kind.name() + ": getMessageStoreFactory");
            close(made);
        }
    }

    public void testWhatASessionHoldsOfItsTransportIsNotWrapped() {
        // Each returned an opaque handle to the session's state, freed with the transport.
        for (String name : List.of("getDataDictionaryProvider", "getLogonTime")) {
            Check.raises(NoSuchMethodException.class, () -> Session.class.getMethod(name));
        }
    }
}
