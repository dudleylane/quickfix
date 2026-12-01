package com.dudleylane.quickfix;

/**
 * FIX::ThreadedSSLSocketInitiator. It keeps what it was made with -- the engine holds C++ references to them, and the GC would
 * otherwise free an argument written inline while the engine still used it (#110) -- and is held while
 * running (Transports). close() stops it and frees it, which unregisters its sessions; until then, or
 * until the GC finalizes it after stop(), another transport cannot take the same sessions.
 */
public class ThreadedSSLSocketInitiator extends ThreadedSSLSocketInitiatorBase implements AutoCloseable {
    private final Application application;
    private final MessageStoreFactory storeFactory;
    private final SessionSettings settings;
    private final LogFactory logFactory;

    public ThreadedSSLSocketInitiator(Application application, MessageStoreFactory storeFactory, SessionSettings settings) {
        super(application, storeFactory, settings);
        this.application = application;
        application.swigRetainForTransport();
        swigAppRetained = true;
        this.storeFactory = storeFactory;
        this.settings = settings;
        this.logFactory = null;
    }

    public ThreadedSSLSocketInitiator(Application application, MessageStoreFactory storeFactory, SessionSettings settings,
                  LogFactory logFactory) {
        super(application, storeFactory, settings, logFactory);
        this.application = application;
        application.swigRetainForTransport();
        swigAppRetained = true;
        this.storeFactory = storeFactory;
        this.settings = settings;
        this.logFactory = logFactory;
    }

    // Guarded by this: the calls into the engine in flight (start, block, poll, stop), and whether close() has
    // begun. No lock is held across the engine call -- the engine's stop() takes concurrent callers since
    // #174, and a callback that stops its own transport while another thread does returns at once -- but
    // close() frees the transport only once none of those calls is inside it (poll since #225), and after
    // close() they do nothing. The other generated methods are not counted: like a call on a C++ transport,
    // they must not race close().
    private int inFlight;
    private boolean closed;
    private boolean swigAppRetained;

    private boolean enter() {
        synchronized (this) {
            if (closed) {
                return false;
            }
            ++inFlight;
            return true;
        }
    }

    private void leave() {
        synchronized (this) {
            if (--inFlight == 0) {
                notifyAll();
            }
        }
    }

    @Override
    public void start() {
        if (!enter()) {
            throw new IllegalStateException("ThreadedSSLSocketInitiator was closed");
        }
        try {
            Transports.started(this);
            Object previous = Transports.enterStart(this);
            try {
                super.start();
            } catch (RuntimeException e) {
                Transports.stopped(this);
                throw e;
            } finally {
                Transports.leaveStart(previous);
            }
        } finally {
            leave();
        }
    }

    @Override
    public void block() {
        if (!enter()) {
            throw new IllegalStateException("ThreadedSSLSocketInitiator was closed");
        }
        try {
            Transports.started(this);
            Object previous = Transports.enterStart(this);
            try {
                super.block();
            } finally {
                Transports.leaveStart(previous);
                Transports.stopped(this);
            }
        } finally {
            leave();
        }
    }

    /**
     * Counted like start() and block(), so a close() on another thread waits for this call -- and for a callback
     * it is delivering -- to return before freeing the transport (#225); once close() has begun it returns false
     * without entering the engine, which ends a {@code while (t.poll())} loop that races the close().
     */
    @Override
    public boolean poll() {
        if (!enter()) {
            return false;
        }
        try {
            return super.poll();
        } finally {
            leave();
        }
    }

    @Override
    public void stop() {
        if (enter()) {
            try {
                super.stop();
                if (!Transports.isStarting(this)) { // see Transports.enterStart
                    Transports.stopped(this);
                }
            } finally {
                leave();
            }
        }
    }

    @Override
    public void stop(boolean force) {
        if (enter()) {
            try {
                super.stop(force);
                if (!Transports.isStarting(this)) {
                    Transports.stopped(this);
                }
            } finally {
                leave();
            }
        }
    }

    /**
     * Stops the transport and frees it, once no start(), block(), poll() or stop() is inside it, waiting for those
     * with no timeout; after that they do nothing -- poll() returns false -- or, for start() and block(), throw.
     * Not from a callback of this transport, which would free it under the callback's own thread or, from a
     * callback that block() or poll() delivers, wait for that call for ever: stop() it there, and close() it
     * elsewhere.
     */
    @Override
    public void close() {
        stop();
        boolean interrupted = false;
        synchronized (this) {
            if (closed) {
                return;
            }
            closed = true;
            while (inFlight > 0) {
                try {
                    wait();
                } catch (InterruptedException e) {
                    interrupted = true;
                }
            }
        }
        Transports.free(this);
        if (interrupted) {
            Thread.currentThread().interrupt();
        }
    }

    /** The application it was made with -- not a second proxy of it, which kept nothing alive (#197). */
    @Override
    public Application getApplication() {
        return application;
    }

    /** The store factory it was made with -- not a second proxy of it, which kept nothing alive (#197). */
    @Override
    public MessageStoreFactory getMessageStoreFactory() {
        return storeFactory;
    }

    /** Frees the transport, as close() does once it is stopped. */
    @Override
    public synchronized void delete() {
        closed = true;
        Transports.stopped(this);
        super.delete();
        if (swigAppRetained) {
            swigAppRetained = false;
            application.swigReleaseForTransport();
        }
    }
}
