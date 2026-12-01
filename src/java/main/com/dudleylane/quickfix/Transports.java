package com.dudleylane.quickfix;

import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

/**
 * The transports that are running. A running transport's engine threads call into its Application, its
 * store factory and its LogFactory, so the GC must not finalize it or them, and the JVM must not exit
 * under it: each is held here from start() or block() until stop(), and a shutdown hook stops those still
 * running. The hook waits for each to stop, so a callback must not call System.exit (see Application).
 * A stop() from a callback that the transport's own start() or block() delivers on its thread leaves the
 * transport held, and the call lets it go (see enterStart).
 */
final class Transports {
    private static final Set<Object> running = ConcurrentHashMap.newKeySet();
    // Guarded by Transports.class. Once the hook has stopped the transports the JVM is exiting, and a transport
    // freed then would be freed under the C++ runtime's own teardown: close() leaves it to the process.
    private static boolean exiting;

    static {
        Runtime.getRuntime().addShutdownHook(new Thread(Transports::stopAll, "quickfix shutdown"));
    }

    private Transports() {}

    static void started(Object transport) {
        running.add(transport);
    }

    static void stopped(Object transport) {
        running.remove(transport);
    }

    // The transport whose start() or block() this thread is inside, if any. A stop() from a callback that the call
    // delivers on this thread does not let the transport go (#222). From start(), that callback is one the restart's
    // drain delivers while finishing a poll()-path stop: the engine ignores its stop(), which belongs to the stop
    // being finished, and start() goes on to run the transport, which must stay held. From block(), the skip also
    // covers a stop() that takes effect, from any callback block() delivers; that is safe only because block()'s
    // finally lets the transport go on every exit.
    private static final ThreadLocal<Object> starting = new ThreadLocal<>();

    /** Marks this thread as inside transport's start() or block(); pass the result to leaveStart(). */
    static Object enterStart(Object transport) {
        Object previous = starting.get();
        starting.set(transport);
        return previous;
    }

    /** Ends what enterStart() began, in a finally: a transport left here would be held by this thread. */
    static void leaveStart(Object previous) {
        if (previous == null) {
            starting.remove();
        } else {
            starting.set(previous);
        }
    }

    /** Whether this thread is inside transport's start() or block(), so a stop() here must not let it go. */
    static boolean isStarting(Object transport) {
        return starting.get() == transport;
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
        running.clear();
        synchronized (Transports.class) {
            exiting = true;
        }
    }
}
