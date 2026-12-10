package it.denzosoft.jvmmonitor.agent.boot;

/**
 * Bridge called by probe code injected into bootstrap and platform classes
 * (java.io.FileInputStream, java.net.Socket, java.util.Timer, ...).
 *
 * Those classes cannot see the agent classes on the system class loader, so the agent
 * puts this class and {@link BootHandler} into the bootstrap class loader: on Java 9+ as
 * renamed copies defined in java.base (java.lang.JvmMonitorBootBridge /
 * java.lang.JvmMonitorBootHandler, see BootBridgeInjector), otherwise by appending a jar
 * holding only these two classes to the bootstrap search path. The agent then installs a
 * handler (implemented on the system class loader) that does the actual recording.
 *
 * Rules:
 * - Nothing ever propagates into the caller: every call catches Throwable.
 * - A per-thread guard makes the bridge a no-op while the handler runs (the recorder may
 *   load classes, which reads jar files through RandomAccessFile) and on threads that
 *   called {@link #suppress()} (agent threads: logger, transport, collectors, transformer).
 *   Entry and exit always see the same guard state, so the handler sees balanced calls.
 * - Without a handler the cost is one volatile read.
 * - This class must stay self-contained (no nested/anonymous classes, no references to
 *   other agent classes): only BootBridge and BootHandler are put in the bootstrap loader,
 *   and the Java 9+ copies are produced by renaming these two class names only.
 */
public final class BootBridge {

    private static volatile BootHandler handler;

    /* Per-thread suppression depth, stored as int[1]. A plain ThreadLocal (no subclass)
     * keeps the bridge down to two classes. */
    private static final ThreadLocal GUARD = new ThreadLocal();

    private BootBridge() {}

    public static void setHandler(BootHandler h) {
        handler = h;
    }

    public static BootHandler getHandler() {
        return handler;
    }

    private static int[] guard() {
        try {
            int[] g = (int[]) GUARD.get();
            if (g == null) {
                g = new int[1];
                GUARD.set(g);
            }
            return g;
        } catch (Throwable t) {
            return null;
        }
    }

    /** Suppress recording on the current thread until the matching {@link #unsuppress()}. */
    public static void suppress() {
        int[] g = guard();
        if (g != null) g[0]++;
    }

    /** Undo one {@link #suppress()} call on the current thread. */
    public static void unsuppress() {
        int[] g = guard();
        if (g != null && g[0] > 0) g[0]--;
    }

    /** True if recording is suppressed on the current thread. */
    public static boolean isSuppressed() {
        int[] g = guard();
        return g == null || g[0] != 0;
    }

    /** Called by injected code at exit: should the (possibly costly) context be computed? */
    public static boolean captures(int eventType) {
        BootHandler h = handler;
        if (h == null) return false;
        int[] g = guard();
        if (g == null || g[0] != 0) return false;
        g[0] = 1;
        try {
            return h.captures(eventType);
        } catch (Throwable t) {
            return false;
        } finally {
            g[0] = 0;
        }
    }

    /** Called by injected code at method entry. */
    public static void enter(int eventType) {
        BootHandler h = handler;
        if (h == null) return;
        int[] g = guard();
        if (g == null || g[0] != 0) return;
        g[0] = 1;
        try {
            h.enter(eventType);
        } catch (Throwable t) {
            /* never propagate into the caller */
        } finally {
            g[0] = 0;
        }
    }

    /** Called by injected code at normal method exit. */
    public static void exit(int eventType, String className, String methodName, String context,
                            Object[] args, Object returnValue) {
        BootHandler h = handler;
        if (h == null) return;
        int[] g = guard();
        if (g == null || g[0] != 0) return;
        g[0] = 1;
        try {
            h.exit(eventType, className, methodName, context, args, returnValue);
        } catch (Throwable t) {
            /* never propagate into the caller */
        } finally {
            g[0] = 0;
        }
    }

    /** Called by injected code when the method exits with an exception. */
    public static void exception(int eventType, String className, String methodName,
                                 Throwable thrown, Object[] args) {
        BootHandler h = handler;
        if (h == null) return;
        int[] g = guard();
        if (g == null || g[0] != 0) return;
        g[0] = 1;
        try {
            h.exception(eventType, className, methodName,
                    thrown != null ? thrown.getClass().getName() : "", args);
        } catch (Throwable t) {
            /* never propagate into the caller */
        } finally {
            g[0] = 0;
        }
    }
}
