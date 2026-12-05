package com.dudleylane.quickfix;

import java.util.HashMap;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

/**
 * The transports engine threads may still use. A running transport's engine threads call into its Application, its
 * store factory and its LogFactory, so the GC must not finalize it or them, and the JVM must not exit under it: each
 * is held here, and a shutdown hook stops those still held. The hook waits for each to stop, so a callback must not
 * call System.exit (see Application).
 *
 * A transport is held while a start() or block() is in progress on it -- or a threaded initiator's poll(), the first
 * of which connects each session on a thread of its own (#256) -- while it runs, and after a stop() made on one of
 * its own threads, in a callback: that stop() cannot join the thread it runs on, which goes on using the transport
 * (#255), so the transport stays held until a stop() made elsewhere -- which joins every thread before it returns
 * (#174) -- or the hook (#262). Each step decides under one lock, from the calls in progress and the transport's
 * state: a refused call cannot let go of a run another call made, nor a stop() of one that a call on another
 * thread has just begun (#234). That lock is never held across a call into the engine that can block or call back,
 * so a callback may start or stop any transport. A reactor transport's poll() runs only in the call, and a threaded
 * acceptor's starts no thread: neither is counted, and neither holds the transport between polls.
 */
final class Transports {
    // Guards the hold: running's changes, and the state below. Not Transports.class, which free() holds while a
    // transport is destroyed, joining threads whose callbacks may be stopping other transports.
    private static final Object lock = new Object();
    // The transports held: a concurrent set, which the hook, and the tests through reflection, read as it is.
    private static final Set<Object> running = ConcurrentHashMap.newKeySet();
    // The calls in progress on each transport that may leave it running: start(), block(), a threaded initiator's
    // poll().
    private static final Map<Object, Integer> calls = new HashMap<>();
    // Numbers each of those calls and each stop() made on a transport's own thread, in the order they began, so that
    // a stop() made elsewhere can tell the threads it has joined from those of a run begun since.
    private static long sequence;
    // Per transport held: the number of its latest such call, and that of its latest stop() made on one of its own
    // threads, until a stop() made elsewhere has joined that thread.
    private static final Map<Object, Long> begun = new HashMap<>();
    private static final Map<Object, Long> left = new HashMap<>();
    // Guarded by Transports.class. Once the hook has stopped the transports the JVM is exiting, and a transport
    // freed then would be freed under the C++ runtime's own teardown: close() leaves it to the process.
    private static boolean exiting;

    // The transport whose start(), block() or counted poll() this thread is inside, if any. A stop() from a callback
    // that the call delivers on this thread leaves the transport to that call's way out (#222): the engine leaves no
    // thread running for it -- block() records none, poll()'s caller is not one of the transport's own threads, so a
    // stop() there joins them, and a stop() from the initialization or from a restart's drain cancels the start or
    // belongs to the stop being finished -- but the call may still go on to run the transport.
    private static final ThreadLocal<Object> starting = new ThreadLocal<>();

    // What stopping() returns for a stop() whose way out decides nothing.
    private static final long DECIDED = -1;

    static {
        Runtime.getRuntime().addShutdownHook(new Thread(Transports::stopAll, "quickfix shutdown"));
    }

    private Transports() {}

    /**
     * On the way into start(), block() or a threaded initiator's poll(): holds the transport for the call. Pass the
     * result to leave().
     */
    static Object enter(Object transport) {
        synchronized (lock) {
            calls.merge(transport, 1, Integer::sum);
            begun.put(transport, ++sequence);
            running.add(transport);
        }
        Object previous = starting.get();
        starting.set(transport);
        return previous;
    }

    /**
     * On the way out of such a call, refused or not, in a finally: lets the transport go if no other call is in
     * progress, it is stopped, and no thread a stop() could not join is left on it.
     */
    static void leave(Object transport, Object previous) {
        if (previous == null) {
            starting.remove();
        } else {
            starting.set(previous);
        }
        synchronized (lock) {
            Integer count = calls.get(transport);
            if (count == null) {
                return; // freed meanwhile, which the caller of delete() answers for
            }
            if (count > 1) {
                calls.put(transport, count - 1);
                return;
            }
            calls.remove(transport);
            releaseIfIdle(transport);
        }
    }

    /**
     * Before stop() or stop(force). Pass the result to stopped(). On one of the transport's own threads -- its
     * reactor thread, or a threaded transport's connection thread -- in a callback, holds the transport for that
     * thread, which runs on, using it, until it ends or a stop() made elsewhere joins it (#262). Held before the
     * engine stops, not after: a start() or block() returning in between would find it stopped, and let it go.
     */
    static long stopping(Object transport) {
        if (starting.get() == transport) {
            return DECIDED; // from a callback this thread's start() or block() delivers: that call decides
        }
        boolean own = isOwnThread(transport);
        synchronized (lock) {
            if (own) {
                left.put(transport, ++sequence);
                running.add(transport);
                return DECIDED;
            }
            return sequence;
        }
    }

    /** After stop() or stop(force) has returned, with what stopping() returned. */
    static void stopped(Object transport, long before) {
        if (before == DECIDED) {
            return;
        }
        synchronized (lock) {
            // Made elsewhere: the engine has joined every thread of the run it stopped, a left one included, before
            // returning (#255). That is every thread held for before this stop() began, and every one since, unless a
            // start(), block() or counted poll() has begun since too, whose run this stop() may not have stopped.
            Long mark = left.get(transport);
            if (mark != null && (mark <= before || begun.getOrDefault(transport, 0L) <= before)) {
                left.remove(transport);
            }
            if (!calls.containsKey(transport)) {
                releaseIfIdle(transport);
            }
        }
    }

    /** When the transport is freed. */
    static void forget(Object transport) {
        synchronized (lock) {
            running.remove(transport);
            calls.remove(transport);
            begun.remove(transport);
            left.remove(transport);
        }
    }

    // Under lock, with no counted call in progress on the transport. isStopped() only reads a flag.
    private static void releaseIfIdle(Object transport) {
        if (!left.containsKey(transport) && isStopped(transport)) {
            running.remove(transport);
            begun.remove(transport);
        }
    }

    private static boolean isStopped(Object transport) {
        if (transport instanceof Initiator initiator) {
            return initiator.isStopped();
        }
        return ((Acceptor) transport).isStopped();
    }

    private static boolean isOwnThread(Object transport) {
        if (transport instanceof Initiator initiator) {
            return initiator.swigIsOwnThread();
        }
        return ((Acceptor) transport).swigIsOwnThread();
    }

    /** Frees a stopped transport, unless the JVM is exiting. */
    static synchronized void free(AutoCloseable transport) {
        if (exiting) {
            return;
        }
        if (transport instanceof Initiator initiator) {
            initiator.delete();
        } else if (transport instanceof Acceptor acceptor) {
            acceptor.delete();
        }
    }

    private static void stopAll() {
        for (Object transport : running.toArray()) {
            if (transport instanceof Initiator initiator) {
                initiator.stop();
            } else if (transport instanceof Acceptor acceptor) {
                acceptor.stop();
            }
        }
        synchronized (lock) {
            running.clear();
        }
        synchronized (Transports.class) {
            exiting = true;
        }
    }
}
