package it.denzosoft.jvmmonitor.agent.collector;

import it.denzosoft.jvmmonitor.agent.AgentConfig;
import it.denzosoft.jvmmonitor.agent.transport.MessageQueue;
import it.denzosoft.jvmmonitor.agent.transport.ProtocolWriter;

import java.lang.management.ManagementFactory;
import java.lang.management.ThreadMXBean;
import java.util.*;

/**
 * CPU sampling via ThreadMXBean.dumpAllThreads() fallback.
 * Not as accurate as AsyncGetCallTrace (safepoint-biased) but works on all JVMs.
 * Sends MSG_CPU_SAMPLE + MSG_METHOD_INFO for name resolution.
 */
public class CpuSampleCollector extends AbstractCollector {

    private static final int MSG_CPU_SAMPLE = 0x10;
    private static final int MSG_METHOD_INFO = 0xA0;

    private final ThreadMXBean threadBean = ManagementFactory.getThreadMXBean();
    private static final int MAX_SENT_METHODS = 10000;
    private final java.util.Set sentMethodIds = new java.util.HashSet();
    private int sentEpoch = -1;
    /* Thread id -> CPU time (ns) at the previous sample, to skip RUNNABLE threads parked in native code */
    private Map<Long, Long> lastCpuNs = new HashMap<Long, Long>();

    public CpuSampleCollector(MessageQueue queue, AgentConfig config) {
        super(queue);
        this.intervalMs = config.getSampleInterval();
    }

    public String getName() { return "cpu_sampler"; }
    public int getMaxLevel() { return 2; }
    public boolean isCore() { return false; }

    protected void collect() throws Exception {
        long now = System.currentTimeMillis();

        /* Get all thread stack traces */
        java.lang.management.ThreadInfo[] infos = threadBean.dumpAllThreads(false, false);

        /* A new collector has no names for ids sent to the previous one */
        int epoch = it.denzosoft.jvmmonitor.agent.transport.TransportServer.getConnectionEpoch();
        if (epoch != sentEpoch) {
            sentMethodIds.clear();
            sentEpoch = epoch;
        }

        boolean cpuTimeOk = false;
        try {
            cpuTimeOk = threadBean.isThreadCpuTimeSupported() && threadBean.isThreadCpuTimeEnabled();
        } catch (Throwable e) {
            cpuTimeOk = false;
        }
        Map<Long, Long> cpuNow = new HashMap<Long, Long>();

        for (int t = 0; t < infos.length; t++) {
            if (infos[t] == null) continue;
            /* CPU profile: only threads that can be on CPU, and never the agent's own threads */
            if (infos[t].getThreadState() != Thread.State.RUNNABLE) continue;
            String tname = infos[t].getThreadName();
            if (tname != null && tname.startsWith("jvmmonitor-")) continue;
            if (cpuTimeOk) {
                /* RUNNABLE also covers threads blocked in native calls (socket reads,
                   Reference Handler...): count the thread only if it used CPU since last time */
                long tid = infos[t].getThreadId();
                long cpu = threadBean.getThreadCpuTime(tid);
                if (cpu >= 0) {
                    Long key = Long.valueOf(tid);
                    cpuNow.put(key, Long.valueOf(cpu));
                    Long prev = lastCpuNs.get(key);
                    if (prev != null && cpu - prev.longValue() <= 0) continue;
                }
            }
            StackTraceElement[] stack = infos[t].getStackTrace();
            if (stack == null || stack.length == 0) continue;

            int frameCount = Math.min(stack.length, 32);

            ProtocolWriter.PayloadBuilder pb = ProtocolWriter.payload();
            pb.writeU64(now);
            pb.writeU64(infos[t].getThreadId());
            pb.writeU16(frameCount);

            for (int f = 0; f < frameCount; f++) {
                long methodId = syntheticMethodId(stack[f]);
                pb.writeU64(methodId);
                pb.writeI32(stack[f].getLineNumber());

                /* Send METHOD_INFO for new method IDs; cap set to prevent unbounded growth */
                if (sentMethodIds.size() >= MAX_SENT_METHODS) sentMethodIds.clear();
                if (sentMethodIds.add(Long.valueOf(methodId))) {
                    sendMethodInfo(methodId, stack[f].getClassName(), stack[f].getMethodName());
                }
            }

            queue.enqueue(pb.buildMessage(MSG_CPU_SAMPLE));
        }
        if (cpuTimeOk) lastCpuNs = cpuNow;
    }

    private void sendMethodInfo(long methodId, String className, String methodName) {
        try {
            byte[] msg = ProtocolWriter.payload()
                    .writeU64(methodId)
                    .writeString(className != null ? className : "?")
                    .writeString(methodName != null ? methodName : "?")
                    .buildMessage(MSG_METHOD_INFO);
            queue.enqueue(msg);
        } catch (Exception e) {
            /* ignore */
        }
    }

    /** Generate a synthetic method ID from class name + method name. */
    private static long syntheticMethodId(StackTraceElement ste) {
        String key = ste.getClassName() + "." + ste.getMethodName();
        /* Use a hash that produces stable IDs */
        long h = 0;
        for (int i = 0; i < key.length(); i++) {
            h = 31 * h + key.charAt(i);
        }
        return h & 0x7FFFFFFFFFFFFFFFL; /* positive */
    }
}
