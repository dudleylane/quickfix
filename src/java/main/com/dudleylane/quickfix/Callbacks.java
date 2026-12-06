package com.dudleylane.quickfix;

/**
 * The engine callbacks running on each thread, nested ones included, so that close() can refuse a call made from
 * inside one (#230). The director glue counts every upcall -- Application's, Log's and LogFactory's: src/java/swig.sh
 * wraps all fifteen in quickfixJNI.java -- in before the callback and out in a finally, so a callback that throws,
 * as the FIX exceptions the engine expects do, cannot leave its thread counted. Per thread, not per transport: a
 * toApp that Session.sendToTarget runs is on its caller's own thread, which no transport's thread or call count sees.
 * A class of its own, initialized with nothing but the count, so a first callback has no side effect to run:
 * Transports registers a shutdown hook as it initializes, which fails once the JVM is exiting.
 */
final class Callbacks {
    private static final ThreadLocal<int[]> depth = ThreadLocal.withInitial(() -> new int[1]);

    private Callbacks() {}

    /** The glue, on the way into every callback. */
    static void begin() {
        depth.get()[0]++;
    }

    /** The glue, on the way out of every callback, in a finally. */
    static void end() {
        depth.get()[0]--;
    }

    /**
     * First in close(), before it stops or waits for anything: refuses a close() made from inside an engine callback,
     * of any transport, on this thread. Closing the transport calling it would free it under the callback's own
     * thread -- its reactor or connection thread, or the caller's of a Session.sendToTarget whose toApp it is -- or,
     * from a callback that block() or poll() delivers, wait for that call for ever; Ruby's and Python's close()
     * refuse the same. Nothing is changed: stop() it there, and close() it from another thread, or from this one
     * once the callback has returned.
     */
    static void refuseClose(Object transport) {
        if (depth.get()[0] > 0) {
            throw new IllegalStateException(transport.getClass().getSimpleName() + ".close() cannot be called from "
                                            + "inside an engine callback: it would free the transport under the "
                                            + "callback's own thread. stop() it there, and close() it from another "
                                            + "thread.");
        }
    }
}
