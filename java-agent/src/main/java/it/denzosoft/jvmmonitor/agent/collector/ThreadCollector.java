package it.denzosoft.jvmmonitor.agent.collector;

import it.denzosoft.jvmmonitor.agent.AgentConfig;
import it.denzosoft.jvmmonitor.agent.transport.MessageQueue;
import it.denzosoft.jvmmonitor.agent.transport.ProtocolWriter;

import java.lang.management.ManagementFactory;
import java.lang.management.ThreadInfo;
import java.lang.management.ThreadMXBean;
import java.lang.reflect.Method;
import java.util.HashMap;
import java.util.Map;

/** Collects thread states via ThreadMXBean. */
public class ThreadCollector extends AbstractCollector {

    private static final int MSG_THREAD_SNAPSHOT = 0x30;
    private final ThreadMXBean threadBean = ManagementFactory.getThreadMXBean();

    /* Thread state mapping to match C agent */
    private static final int STATE_NEW = 0;
    private static final int STATE_RUNNABLE = 1;
    private static final int STATE_BLOCKED = 2;
    private static final int STATE_WAITING = 3;
    private static final int STATE_TIMED_WAITING = 4;
    private static final int STATE_TERMINATED = 5;

    public ThreadCollector(MessageQueue queue, AgentConfig config) {
        super(queue);
        this.intervalMs = config.getMonitorInterval();
    }

    public String getName() { return "threads"; }
    public int getMaxLevel() { return 2; }
    public boolean isCore() { return true; }

    /* ThreadInfo.isDaemon() exists since Java 9: looked up reflectively (source level 1.6) */
    private static final Method IS_DAEMON = lookupIsDaemon();

    protected void collect() throws Exception {
        long now = System.currentTimeMillis();
        long[] threadIds = threadBean.getAllThreadIds();
        ThreadInfo[] infos = threadBean.getThreadInfo(threadIds);

        /* Java 6-8 fallback: one id -> daemon map per poll, built from all thread groups */
        Map daemonMap = IS_DAEMON == null ? buildDaemonMap() : null;

        for (int i = 0; i < infos.length; i++) {
            if (infos[i] == null) continue;

            int state = mapState(infos[i].getThreadState());
            boolean daemon = isDaemon(infos[i], daemonMap);

            byte[] msg = ProtocolWriter.payload()
                    .writeU64(now)
                    .writeU8(1) /* event type: snapshot */
                    .writeU64(infos[i].getThreadId())
                    .writeString(infos[i].getThreadName())
                    .writeI32(state)
                    .writeU8(daemon ? 1 : 0)
                    .buildMessage(MSG_THREAD_SNAPSHOT);
            queue.enqueue(msg);
        }
    }

    private static Method lookupIsDaemon() {
        try {
            return ThreadInfo.class.getMethod("isDaemon", new Class[0]);
        } catch (Throwable t) {
            return null;
        }
    }

    static boolean isDaemon(ThreadInfo info, Map daemonMap) {
        if (IS_DAEMON != null) {
            try {
                return Boolean.TRUE.equals(IS_DAEMON.invoke(info, new Object[0]));
            } catch (Throwable t) { /* fall through to the map */ }
        }
        if (daemonMap == null) return false;
        Boolean d = (Boolean) daemonMap.get(Long.valueOf(info.getThreadId()));
        return d != null && d.booleanValue();
    }

    /**
     * Map thread id -> daemon flag for every live thread. Thread.enumerate() only covers
     * the caller's thread group (and its subgroups): system threads such as
     * "Reference Handler" or "Finalizer" live in the root "system" group, so enumerate
     * from the root group.
     */
    static Map buildDaemonMap() {
        Map map = new HashMap();
        try {
            ThreadGroup root = Thread.currentThread().getThreadGroup();
            while (root != null && root.getParent() != null) root = root.getParent();
            if (root == null) return map;
            int size = root.activeCount() * 2 + 16;
            for (int attempt = 0; attempt < 4; attempt++) {
                Thread[] threads = new Thread[size];
                int count = root.enumerate(threads, true);
                if (count < threads.length) {
                    for (int t = 0; t < count; t++) {
                        if (threads[t] != null) {
                            map.put(Long.valueOf(threads[t].getId()),
                                    threads[t].isDaemon() ? Boolean.TRUE : Boolean.FALSE);
                        }
                    }
                    return map;
                }
                size *= 2; /* buffer full: some threads may be missing, retry larger */
            }
        } catch (Throwable e) { /* security manager or similar: unknown flags stay false */ }
        return map;
    }

    private static int mapState(Thread.State state) {
        if (state == null) return STATE_NEW;
        switch (state.ordinal()) {
            case 0: return STATE_NEW;          /* NEW */
            case 1: return STATE_RUNNABLE;     /* RUNNABLE */
            case 2: return STATE_BLOCKED;      /* BLOCKED */
            case 3: return STATE_WAITING;      /* WAITING */
            case 4: return STATE_TIMED_WAITING;/* TIMED_WAITING */
            case 5: return STATE_TERMINATED;   /* TERMINATED */
            default: return STATE_NEW;
        }
    }
}
