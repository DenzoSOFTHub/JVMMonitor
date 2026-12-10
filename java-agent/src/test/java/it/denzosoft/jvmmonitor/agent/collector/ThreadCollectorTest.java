package it.denzosoft.jvmmonitor.agent.collector;

import it.denzosoft.jvmmonitor.agent.AgentConfig;
import it.denzosoft.jvmmonitor.agent.transport.MessageQueue;
import org.junit.Test;

import java.io.ByteArrayInputStream;
import java.io.DataInputStream;
import java.util.HashMap;
import java.util.Iterator;
import java.util.Map;
import java.util.concurrent.CountDownLatch;

import static org.junit.Assert.*;

public class ThreadCollectorTest {

    @Test
    public void reportsDaemonFlagForSystemAndUserThreads() throws Exception {
        final CountDownLatch stop = new CountDownLatch(1);
        Thread daemon = startThread("tc-test-daemon", true, stop);
        Thread user = startThread("tc-test-user", false, stop);
        try {
            MessageQueue queue = new MessageQueue(10000);
            new ThreadCollector(queue, new AgentConfig("")).collect();

            /* Decode the MSG_THREAD_SNAPSHOT payloads exactly as the collector does:
             * u64 ts, u8 type, u64 id, string name, i32 state, u8 daemon */
            Map daemonByName = new HashMap();
            byte[] m;
            while ((m = queue.dequeue()) != null) {
                assertEquals(0x30, m[5] & 0xFF);
                DataInputStream in = new DataInputStream(new ByteArrayInputStream(m, 10, m.length - 10));
                in.readLong();
                assertEquals(1, in.readUnsignedByte());
                in.readLong();
                String name = in.readUTF();
                in.readInt();
                daemonByName.put(name, Boolean.valueOf(in.readUnsignedByte() != 0));
                assertEquals(0, in.available());
            }
            assertEquals(Boolean.TRUE, daemonByName.get("Reference Handler"));
            assertEquals(Boolean.TRUE, daemonByName.get("tc-test-daemon"));
            assertEquals(Boolean.FALSE, daemonByName.get("tc-test-user"));
            assertEquals(Boolean.valueOf(Thread.currentThread().isDaemon()),
                    daemonByName.get(Thread.currentThread().getName()));
        } finally {
            stop.countDown();
            daemon.join(2000);
            user.join(2000);
        }
    }

    @Test
    public void fallbackMapCoversThreadsOutsideTheCallerGroup() throws Exception {
        /* Java 6-8 path: "Reference Handler" lives in the root "system" group */
        Map map = ThreadCollector.buildDaemonMap();
        Thread ref = null;
        Iterator it = Thread.getAllStackTraces().keySet().iterator();
        while (it.hasNext()) {
            Thread t = (Thread) it.next();
            if ("Reference Handler".equals(t.getName())) ref = t;
        }
        assertNotNull(ref);
        assertEquals(Boolean.TRUE, map.get(Long.valueOf(ref.getId())));
        assertEquals(Boolean.valueOf(Thread.currentThread().isDaemon()),
                map.get(Long.valueOf(Thread.currentThread().getId())));
    }

    private static Thread startThread(String name, boolean daemon, final CountDownLatch stop) {
        Thread t = new Thread(new Runnable() {
            public void run() {
                try {
                    stop.await();
                } catch (InterruptedException e) { /* exit */ }
            }
        }, name);
        t.setDaemon(daemon);
        t.start();
        return t;
    }
}
