package it.denzosoft.jvmmonitor.agent.instrument;

import it.denzosoft.jvmmonitor.agent.transport.MessageQueue;
import it.denzosoft.jvmmonitor.agent.transport.ProtocolWriter;

import java.lang.management.ManagementFactory;
import java.lang.management.ThreadMXBean;
import java.lang.reflect.Method;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Static recorder called from Javassist-injected bytecode.
 * Captures: duration, allocated bytes, blocked time, waited time, CPU time per method call.
 *
 * The injected code cannot keep the start time in a local variable (Javassist does not
 * expose locals to addCatch code), so the start time lives in a per-thread frame stack:
 * pushCounters() at method entry, recordMethodExit()/recordMethodException() at exit.
 * Every push is matched by exactly one pop, whatever the recording state, so frames
 * never get out of sync. Frames pushed while not recording are marked as uncaptured
 * and produce no event.
 *
 * All entry points called from injected code catch Throwable: nothing may escape into
 * the instrumented application method. A per-thread re-entrancy flag makes instrumented
 * code invoked by the recorder itself (e.g. toString() of a parameter) a no-op.
 */
public final class InstrumentationRecorder {

    private static volatile MessageQueue queue;
    private static volatile boolean recording;
    private static final AtomicLong traceIdGen = new AtomicLong(10000);

    /* ThreadMXBean for blocked/waited time */
    private static final ThreadMXBean THREAD_BEAN = ManagementFactory.getThreadMXBean();

    /* com.sun.management.ThreadMXBean.getThreadAllocatedBytes(long) (optional).
     * Looked up on the public interface: reflection on the internal implementation
     * class fails on Java 9+ (module encapsulation). */
    private static volatile Method getAllocMethod;
    private static volatile boolean allocChecked;

    /* Frame layout: [captured(0/1), startNanos, allocBytes, blockedMs, waitedMs, cpuNs] */
    private static final int FRAME = 6;
    private static final int INITIAL_FRAMES = 32;
    /* Deeper frames are still counted (to keep push/pop balanced) but not captured */
    static final int MAX_DEPTH = 256;

    /* Fixed part of an instrumentation event payload, excluding the variable strings:
     * 8+1+8+2+2+2+8+2+8+8+4+1+2+2+(4*8) = 91 bytes, rounded up for safety. */
    private static final int EVENT_FIXED_BYTES = 96;
    private static final int MAX_NAME_BYTES = 512;

    /** Per-thread recorder state (one ThreadLocal lookup per call). */
    static final class ThreadState {
        long[] stack = new long[INITIAL_FRAMES * FRAME];
        int depth;
        boolean inRecorder;

        /** Returns the frame array able to hold frame index d, or null beyond MAX_DEPTH. */
        long[] frames(int d) {
            if (d >= MAX_DEPTH) return null;
            int needed = (d + 1) * FRAME;
            if (needed > stack.length) {
                int newLen = Math.min(MAX_DEPTH * FRAME, Math.max(needed, stack.length * 2));
                long[] grown = new long[newLen];
                System.arraycopy(stack, 0, grown, 0, stack.length);
                stack = grown;
            }
            return stack;
        }
    }

    private static final ThreadLocal STATE = new ThreadLocal() {
        protected Object initialValue() { return new ThreadState(); }
    };

    private InstrumentationRecorder() {}

    public static void init(MessageQueue q) {
        queue = q;
        /* Try to enable thread contention monitoring for blocked/waited times */
        try {
            if (THREAD_BEAN.isThreadContentionMonitoringSupported()
                    && !THREAD_BEAN.isThreadContentionMonitoringEnabled()) {
                THREAD_BEAN.setThreadContentionMonitoringEnabled(true);
            }
        } catch (Throwable e) { /* not supported on this JVM */ }
    }

    public static void setRecording(boolean r) { recording = r; }
    public static boolean isRecording() { return recording; }

    private static ThreadState state() {
        try {
            return (ThreadState) STATE.get();
        } catch (Throwable t) {
            return null;
        }
    }

    /** Current frame depth of the calling thread (for tests and diagnostics). */
    static int currentDepth() {
        ThreadState ts = state();
        return ts != null ? ts.depth : -1;
    }

    /**
     * Called at method entry by injected code. Always pushes a frame (even when not
     * recording) so that the matching exit call pops the right one.
     */
    public static void pushCounters() {
        ThreadState ts = state();
        if (ts == null || ts.inRecorder) return;
        ts.inRecorder = true;
        try {
            int d = ts.depth;
            ts.depth = d + 1;
            long[] stack = ts.frames(d);
            if (stack == null) return;
            int base = d * FRAME;
            stack[base] = 0; /* uncaptured until all counters are read */
            if (!recording) return;

            stack[base + 2] = getAllocatedBytes();
            java.lang.management.ThreadInfo ti = THREAD_BEAN.getThreadInfo(Thread.currentThread().getId());
            stack[base + 3] = ti != null ? ti.getBlockedTime() : 0;
            stack[base + 4] = ti != null ? ti.getWaitedTime() : 0;
            stack[base + 5] = THREAD_BEAN.getCurrentThreadCpuTime(); /* nanoseconds */
            stack[base + 1] = System.nanoTime();
            stack[base] = 1;
        } catch (Throwable e) {
            /* ignore: never propagate into the application */
        } finally {
            ts.inRecorder = false;
        }
    }

    /**
     * Pop the current frame and compute deltas.
     * Returns null if the frame was not captured, otherwise
     * [durationNanos, allocDeltaBytes, blockedDeltaMs, waitedDeltaMs, cpuDeltaNs].
     */
    private static long[] popCounters(ThreadState ts, long nowNanos) {
        int d = ts.depth - 1;
        if (d < 0) return null;
        ts.depth = d;
        if (d >= MAX_DEPTH) return null;
        long[] stack = ts.stack;
        int base = d * FRAME;
        if (stack[base] == 0) return null;
        stack[base] = 0;

        long[] result = new long[5];
        result[0] = nowNanos - stack[base + 1];
        try {
            long allocNow = getAllocatedBytes();
            java.lang.management.ThreadInfo ti = THREAD_BEAN.getThreadInfo(Thread.currentThread().getId());
            long blockedNow = ti != null ? ti.getBlockedTime() : 0;
            long waitedNow = ti != null ? ti.getWaitedTime() : 0;
            long cpuNow = THREAD_BEAN.getCurrentThreadCpuTime();

            result[1] = allocNow - stack[base + 2];
            result[2] = blockedNow - stack[base + 3];
            result[3] = waitedNow - stack[base + 4];
            result[4] = cpuNow - stack[base + 5];
        } catch (Throwable e) { /* keep duration, counters stay 0 */ }
        for (int i = 0; i < result.length; i++) if (result[i] < 0) result[i] = 0;
        return result;
    }

    private static long getAllocatedBytes() {
        if (!allocChecked) {
            Method m = null;
            try {
                Class itf = Class.forName("com.sun.management.ThreadMXBean");
                if (itf.isInstance(THREAD_BEAN)) {
                    m = itf.getMethod("getThreadAllocatedBytes", new Class[]{long.class});
                }
            } catch (Throwable e) { m = null; }
            getAllocMethod = m;
            allocChecked = true;
        }
        Method m = getAllocMethod;
        if (m == null) return 0;
        try {
            Object r = m.invoke(THREAD_BEAN, new Object[]{Long.valueOf(Thread.currentThread().getId())});
            return r instanceof Number ? ((Number) r).longValue() : 0;
        } catch (Throwable e) { return 0; }
    }

    /** Called by injected code on normal method exit. */
    public static void recordMethodExit(int eventType, String className, String methodName,
                                         String context, Object[] params, Object returnValue) {
        record(eventType, className, methodName, context, params, returnValue, false);
    }

    /** Called by injected code when the method exits with an exception. */
    public static void recordMethodException(int eventType, String className, String methodName,
                                              String exceptionClass, Object[] params) {
        record(eventType, className, methodName, exceptionClass, params, null, true);
    }

    private static void record(int eventType, String className, String methodName,
                               String context, Object[] params, Object returnValue,
                               boolean isException) {
        long nowNanos = System.nanoTime();
        ThreadState ts = state();
        if (ts == null || ts.inRecorder) return;
        ts.inRecorder = true;
        try {
            long[] counters = popCounters(ts, nowNanos);
            MessageQueue q = queue;
            if (counters == null || !recording || q == null) return;

            long now = System.currentTimeMillis();
            Thread current = Thread.currentThread();
            long threadId = current.getId();
            long traceId = traceIdGen.incrementAndGet();

            String threadName = ProtocolWriter.truncateUtf8(current.getName(), MAX_NAME_BYTES);
            className = ProtocolWriter.truncateUtf8(className, MAX_NAME_BYTES);
            methodName = ProtocolWriter.truncateUtf8(methodName, MAX_NAME_BYTES);

            String paramsJson = ParamSerializer.serializeParams(params);
            String retJson = isException ? null : ParamSerializer.serializeReturnValue(returnValue);
            if (paramsJson == null) paramsJson = "";
            if (retJson == null) retJson = "";
            context = truncateContext(context);

            /* Byte budget: the whole payload must fit ProtocolWriter.MAX_PAYLOAD */
            int avail = ProtocolWriter.MAX_PAYLOAD - EVENT_FIXED_BYTES
                    - ProtocolWriter.utf8Length(threadName)
                    - ProtocolWriter.utf8Length(className)
                    - ProtocolWriter.utf8Length(methodName);
            int paramsLen = ProtocolWriter.utf8Length(paramsJson);
            int retLen = ProtocolWriter.utf8Length(retJson);
            context = ProtocolWriter.truncateUtf8(context, avail - Math.min(paramsLen + retLen, avail / 2));
            avail -= ProtocolWriter.utf8Length(context);
            paramsJson = ProtocolWriter.truncateUtf8(paramsJson, avail - Math.min(retLen, avail / 2));
            avail -= ProtocolWriter.utf8Length(paramsJson);
            retJson = ProtocolWriter.truncateUtf8(retJson, avail);

            ProtocolWriter.PayloadBuilder pb = ProtocolWriter.payload();
            pb.writeU64(now);
            pb.writeU8(eventType);
            pb.writeU64(threadId);
            pb.writeString(threadName);
            pb.writeString(className);
            pb.writeString(methodName);
            pb.writeU64(counters[0]); /* durationNanos */
            pb.writeString(context);
            pb.writeU64(traceId);
            pb.writeU64(0);   /* parentTraceId */
            pb.writeI32(0);   /* depth */
            pb.writeU8(isException ? 1 : 0);
            pb.writeString(paramsJson);
            pb.writeString(retJson);
            /* v1.1.1: resource counters */
            pb.writeI64(counters[1]); /* allocatedBytes */
            pb.writeI64(counters[2]); /* blockedTimeMs */
            pb.writeI64(counters[3]); /* waitedTimeMs */
            pb.writeI64(counters[4]); /* cpuTimeNs */

            q.enqueue(pb.buildMessage(0xC1));
        } catch (Throwable e) {
            /* ignore: never propagate into the application */
        } finally {
            ts.inRecorder = false;
        }
    }

    private static String truncateContext(String ctx) {
        if (ctx == null) return "";
        int max = ParamSerializer.getMaxValueLength();
        if (max < 0 || ctx.length() <= max) return ctx;
        return ctx.substring(0, max) + "...(" + ctx.length() + " chars)";
    }
}
