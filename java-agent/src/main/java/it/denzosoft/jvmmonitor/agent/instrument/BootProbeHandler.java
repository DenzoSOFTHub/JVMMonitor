package it.denzosoft.jvmmonitor.agent.instrument;

import it.denzosoft.jvmmonitor.agent.boot.BootHandler;

/**
 * {@link BootHandler} that forwards probe calls from bootstrap/platform classes to the
 * {@link InstrumentationRecorder}.
 *
 * On Java 9+ the bridge lives in java.lang under another name: BootBridgeInjector then
 * defines a renamed copy of this class (BootProbeHandlerJ9) implementing
 * java.lang.JvmMonitorBootHandler; this class itself is used with the bootstrap class
 * path fallback. It is instantiated only through BootBridgeAccess (reflection).
 *
 * Nested calls of the same event type on one thread are folded into the outermost one
 * (e.g. Socket.connect(addr) calling Socket.connect(addr, 0), FileInputStream.read(byte[])
 * calling read(byte[], int, int), HttpURLConnection.getResponseCode() calling
 * getInputStream()), so one I/O operation produces one event with the full duration.
 */
final class BootProbeHandler implements BootHandler {

    private static final int MAX_TYPES = 64;

    /* Per-thread nesting depth per event type. A plain ThreadLocal (no subclass): this
     * class must have no nested/anonymous classes, because on Java 9+ it is copied as
     * BootProbeHandlerJ9 with its interface renamed (see BootBridgeInjector). */
    private final ThreadLocal depths = new ThreadLocal();

    private int[] depths() {
        int[] d = (int[]) depths.get();
        if (d == null) {
            d = new int[MAX_TYPES];
            depths.set(d);
        }
        return d;
    }

    /* Agent threads and agent-internal I/O (logger, transformers) are never recorded. The
     * suppression state is the same at entry and exit of an instrumented method (agent
     * suppress regions are strictly nested), so skipping both keeps calls balanced. */

    public boolean captures(int eventType) {
        if (eventType < 0 || eventType >= MAX_TYPES || !InstrumentationRecorder.isRecording()) return false;
        if (BootBridgeInstaller.isSuppressed()) return false;
        return depths()[eventType] == 1;
    }

    public void enter(int eventType) {
        if (eventType < 0 || eventType >= MAX_TYPES || BootBridgeInstaller.isSuppressed()) return;
        int[] d = depths();
        if (d[eventType]++ == 0) InstrumentationRecorder.pushCounters();
    }

    public void exit(int eventType, String className, String methodName, String context,
                     Object[] args, Object returnValue) {
        if (eventType < 0 || eventType >= MAX_TYPES || BootBridgeInstaller.isSuppressed()) return;
        int[] d = depths();
        if (d[eventType] <= 0) { d[eventType] = 0; return; } /* entered before the handler existed */
        if (--d[eventType] == 0) {
            InstrumentationRecorder.recordMethodExit(eventType, className, methodName, context, args, returnValue);
        }
    }

    public void exception(int eventType, String className, String methodName, String exceptionClass,
                          Object[] args) {
        if (eventType < 0 || eventType >= MAX_TYPES || BootBridgeInstaller.isSuppressed()) return;
        int[] d = depths();
        if (d[eventType] <= 0) { d[eventType] = 0; return; }
        if (--d[eventType] == 0) {
            InstrumentationRecorder.recordMethodException(eventType, className, methodName, exceptionClass, args);
        }
    }

    /** Load every class the handler path needs before JDK code can reach it. */
    void warmUp() {
        depths();
        if (InstrumentationRecorder.isRecording()) return;
        /* not recording: frames are pushed uncaptured and popped without an event */
        InstrumentationRecorder.pushCounters();
        InstrumentationRecorder.recordMethodExit(0, "", "", "", null, null);
        InstrumentationRecorder.pushCounters();
        InstrumentationRecorder.recordMethodException(0, "", "", "", null);
    }
}
