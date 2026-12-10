package it.denzosoft.jvmmonitor.net;

import it.denzosoft.jvmmonitor.model.*;
import it.denzosoft.jvmmonitor.protocol.EventMessage;
import it.denzosoft.jvmmonitor.protocol.MessageType;
import it.denzosoft.jvmmonitor.protocol.ProtocolConstants;
import it.denzosoft.jvmmonitor.storage.InMemoryEventStore;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import static org.junit.Assert.*;

import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.net.ServerSocket;
import java.net.Socket;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

/**
 * Wire parsing tests for AgentConnection, using a fake agent on a local socket.
 */
public class AgentConnectionParsingTest {

    private ServerSocket server;
    private Socket agentSide;
    private DataOutputStream out;
    private InMemoryEventStore store;
    private AgentConnection connection;

    @Before
    public void setUp() throws Exception {
        store = new InMemoryEventStore();
        server = new ServerSocket(0);
        connection = new AgentConnection("127.0.0.1", server.getLocalPort(), store);
        connection.connect();
        agentSide = server.accept();
        out = new DataOutputStream(agentSide.getOutputStream());
    }

    @After
    public void tearDown() {
        if (connection != null) connection.disconnect();
        try { if (agentSide != null) agentSide.close(); } catch (IOException e) { /* ignore */ }
        try { if (server != null) server.close(); } catch (IOException e) { /* ignore */ }
    }

    private void send(int type, byte[] payload) throws IOException {
        out.writeInt(ProtocolConstants.MAGIC);
        out.writeByte(ProtocolConstants.VERSION);
        out.writeByte(type);
        out.writeInt(payload.length);
        out.write(payload);
        out.flush();
    }

    private static void writeStr(DataOutputStream p, String s) throws IOException {
        byte[] b = s.getBytes("UTF-8");
        p.writeShort(b.length);
        p.write(b);
    }

    /** Sends a memory snapshot marker and waits until it is stored: all earlier messages are processed. */
    private void sync() throws Exception {
        int before = store.getMemorySnapshotCount();
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        DataOutputStream p = new DataOutputStream(b);
        p.writeLong(System.currentTimeMillis());
        p.writeLong(1); p.writeLong(2); p.writeLong(3); p.writeLong(4);
        send(ProtocolConstants.MSG_MEMORY_SNAPSHOT, b.toByteArray());
        long deadline = System.currentTimeMillis() + 3000;
        while (store.getMemorySnapshotCount() == before && System.currentTimeMillis() < deadline) {
            Thread.sleep(10);
        }
        assertTrue("reader thread did not process messages", store.getMemorySnapshotCount() > before);
    }

    private static void writeNetworkHeader(DataOutputStream p, int socketCount) throws IOException {
        p.writeLong(1000L);
        for (int i = 0; i < 8; i++) p.writeLong(i);
        p.writeShort(socketCount);
    }

    private static void writeBasicSocket(DataOutputStream p, int localPort, int remotePort) throws IOException {
        p.writeInt(0x0100007F);
        p.writeShort(localPort);
        p.writeInt(0x0200007F);
        p.writeShort(remotePort);
        p.writeByte(1);
        p.writeInt(10);
        p.writeInt(20);
    }

    @Test
    public void testNetworkBasicLayoutWithManySockets() throws Exception {
        /* C agent layout: 21 bytes per socket, no extended fields */
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        DataOutputStream p = new DataOutputStream(b);
        writeNetworkHeader(p, 4);
        for (int i = 0; i < 4; i++) writeBasicSocket(p, 8080 + i, 50000 + i);
        p.flush();
        send(ProtocolConstants.MSG_NETWORK, b.toByteArray());
        sync();

        NetworkSnapshot snap = store.getLatestNetworkSnapshot();
        assertNotNull(snap);
        assertEquals(4, snap.getSocketCount());
        for (int i = 0; i < 4; i++) {
            NetworkSnapshot.SocketInfo s = snap.getSockets()[i];
            assertEquals(8080 + i, s.localPort);
            assertEquals(50000 + i, s.remotePort);
            assertEquals(10, s.txQueue);
            assertEquals(20, s.rxQueue);
            assertEquals(0, s.bytesIn);
        }
    }

    @Test
    public void testNetworkExtendedLayout() throws Exception {
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        DataOutputStream p = new DataOutputStream(b);
        writeNetworkHeader(p, 2);
        for (int i = 0; i < 2; i++) {
            writeBasicSocket(p, 9000 + i, 5432);
            p.writeLong(111 + i);
            p.writeLong(222 + i);
            p.writeInt(7 + i);
            writeStr(p, "svc-" + i);
        }
        p.flush();
        send(ProtocolConstants.MSG_NETWORK, b.toByteArray());
        sync();

        NetworkSnapshot snap = store.getLatestNetworkSnapshot();
        assertEquals(2, snap.getSocketCount());
        assertEquals(9001, snap.getSockets()[1].localPort);
        assertEquals(112, snap.getSockets()[1].bytesIn);
        assertEquals(223, snap.getSockets()[1].bytesOut);
        assertEquals(8, snap.getSockets()[1].requestCount);
        assertEquals("svc-1", snap.getSockets()[1].serviceName);
    }

    private byte[] threadPayload(long ts, int eventType, long id, String name, int state) throws IOException {
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        DataOutputStream p = new DataOutputStream(b);
        p.writeLong(ts);
        p.writeByte(eventType);
        p.writeLong(id);
        writeStr(p, name);
        p.writeInt(state);
        p.writeByte(0);
        p.flush();
        return b.toByteArray();
    }

    @Test
    public void testThreadEndEventRemovesThread() throws Exception {
        long now = System.currentTimeMillis();
        send(ProtocolConstants.MSG_THREAD_SNAPSHOT, threadPayload(now, 3, 1, "main", 1));
        send(ProtocolConstants.MSG_THREAD_SNAPSHOT, threadPayload(now, 3, 2, "worker", 1));
        sync();
        assertEquals(2, store.getLatestThreadInfo().size());

        /* THREAD_EVENT with END type (2) */
        send(ProtocolConstants.MSG_THREAD_EVENT, threadPayload(now + 1, 2, 2, "worker", 1));
        sync();
        List<ThreadInfo> threads = store.getLatestThreadInfo();
        assertEquals(1, threads.size());
        assertEquals(1L, threads.get(0).getThreadId());
    }

    @Test
    public void testDeclaredCountLargerThanPayloadHasNoNulls() throws Exception {
        /* GC detail declares 3 collectors but carries only 1 */
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        DataOutputStream p = new DataOutputStream(b);
        p.writeLong(1000L);
        p.writeShort(3);
        writeStr(p, "G1 Young");
        p.writeLong(5); p.writeLong(50);
        p.writeShort(4); /* 4 pools declared, 1 present */
        writeStr(p, "G1 Eden");
        p.flush();
        send(ProtocolConstants.MSG_GC_DETAIL, b.toByteArray());

        /* Histogram declares 5 entries but carries 2 */
        b = new ByteArrayOutputStream();
        p = new DataOutputStream(b);
        p.writeLong(1000L); p.writeLong(10L);
        p.writeShort(5);
        for (int i = 0; i < 2; i++) {
            writeStr(p, "com.example.Item" + i);
            p.writeInt(10); p.writeLong(100);
        }
        p.flush();
        send(ProtocolConstants.MSG_CLASS_HISTO, b.toByteArray());

        /* CPU sample declares 10 frames, carries 1 */
        b = new ByteArrayOutputStream();
        p = new DataOutputStream(b);
        p.writeLong(1000L); p.writeLong(1L);
        p.writeShort(10);
        p.writeLong(42L); p.writeInt(7);
        p.flush();
        send(ProtocolConstants.MSG_CPU_SAMPLE, b.toByteArray());
        sync();

        GcDetail gd = store.getLatestGcDetail();
        assertEquals(1, gd.getCollectors().length);
        assertNotNull(gd.getCollectors()[0]);
        assertEquals(1, gd.getCollectors()[0].getMemoryPools().length);
        assertEquals("G1 Eden", gd.getCollectors()[0].getMemoryPools()[0]);

        ClassHistogram h = store.getLatestClassHistogram();
        assertEquals(2, h.getEntries().length);
        assertNotNull(h.getEntries()[1]);

        List<CpuSample> samples = store.getCpuSamples(0, Long.MAX_VALUE);
        assertEquals(1, samples.size());
        assertEquals(1, samples.get(0).getFrames().length);
    }

    @Test
    public void testListenerExceptionDoesNotKillReader() throws Exception {
        connection.setDiagnosticListener(new AgentConnection.DiagnosticListener() {
            public void onDiagnosticMessage(MessageType type, EventMessage msg) {
                throw new IllegalStateException("listener failure (expected by test)");
            }
        });
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        DataOutputStream p = new DataOutputStream(b);
        p.writeLong(1000L);
        p.writeByte(0);
        p.writeShort(0);
        p.flush();
        send(ProtocolConstants.MSG_THREAD_DUMP, b.toByteArray());
        sync();
        assertTrue(connection.isConnected());
    }

    @Test
    public void testClassListForwardedToListener() throws Exception {
        final List<String> names = Collections.synchronizedList(new ArrayList<String>());
        connection.setDiagnosticListener(new AgentConnection.DiagnosticListener() {
            public void onDiagnosticMessage(MessageType type, EventMessage msg) {
                if (type == MessageType.CLASS_INFO) {
                    int count = msg.readU16(8);
                    int off = 10;
                    for (int i = 0; i < count; i++) {
                        names.add(msg.readString(off));
                        off += msg.stringFieldLength(off);
                    }
                }
            }
        });
        /* Class list response (agent.c handle_list_classes) */
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        DataOutputStream p = new DataOutputStream(b);
        p.writeLong(1000L);
        p.writeShort(2);
        writeStr(p, "com.example.Foo");
        writeStr(p, "com.example.Foo$Inner");
        p.flush();
        send(ProtocolConstants.MSG_CLASS_INFO, b.toByteArray());

        /* Per-class-load notification (class_analyzer.c): different layout, not forwarded */
        b = new ByteArrayOutputStream();
        p = new DataOutputStream(b);
        p.writeLong(1000L);
        writeStr(p, "com/example/Bar");
        p.writeInt(1234); p.writeInt(10); p.writeLong(99999L);
        p.flush();
        send(ProtocolConstants.MSG_CLASS_INFO, b.toByteArray());
        sync();

        assertEquals(2, names.size());
        assertEquals("com.example.Foo", names.get(0));
        assertEquals("com.example.Foo$Inner", names.get(1));
    }

    @Test
    public void testDebugClassBytesWithTimestamp() throws Exception {
        final String[] received = new String[1];
        final byte[][] bytes = new byte[1][];
        connection.setClassBytesListener(new AgentConnection.ClassBytesListener() {
            public void onClassBytes(String className, byte[] b) {
                received[0] = className;
                bytes[0] = b;
            }
        });
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        DataOutputStream p = new DataOutputStream(b);
        p.writeLong(1000L);
        writeStr(p, "com.example.Foo");
        p.writeInt(4);
        p.write(new byte[]{(byte) 0xCA, (byte) 0xFE, (byte) 0xBA, (byte) 0xBE});
        p.flush();
        send(ProtocolConstants.MSG_DEBUG_CLASS_BYTES, b.toByteArray());
        sync();
        assertEquals("com.example.Foo", received[0]);
        assertEquals(4, bytes[0].length);
        assertEquals((byte) 0xCA, bytes[0][0]);
    }

    private byte[] cpuUsagePayload(long ts, long threadCpuMs) throws IOException {
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        DataOutputStream p = new DataOutputStream(b);
        p.writeLong(ts);
        p.writeLong(50000); p.writeInt(4); p.writeLong(25000);
        p.writeLong(0); p.writeLong(0);
        p.writeShort(1);
        p.writeLong(7L);
        writeStr(p, "busy-thread");
        p.writeLong(threadCpuMs);
        p.writeLong(0); /* per-thread % not computed by agents */
        writeStr(p, "RUNNABLE");
        p.flush();
        return b.toByteArray();
    }

    @Test
    public void testPerThreadCpuPercentDerivedFromCpuTime() throws Exception {
        send(ProtocolConstants.MSG_CPU_USAGE, cpuUsagePayload(10000L, 1000L));
        send(ProtocolConstants.MSG_CPU_USAGE, cpuUsagePayload(12000L, 2900L));
        sync();
        CpuUsageSnapshot snap = store.getLatestCpuUsage();
        assertEquals(1, snap.getTopThreads().length);
        /* 1900 ms CPU in 2000 ms = 95% */
        assertEquals(95.0, snap.getTopThreads()[0].cpuPercent, 0.01);
    }

    @Test
    public void testDeadlockMessageStoresLockEvent() throws Exception {
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        DataOutputStream p = new DataOutputStream(b);
        p.writeLong(System.currentTimeMillis());
        p.writeByte(1);
        p.writeShort(1);
        writeStr(p, "Deadlock detected involving 2 threads:\n\nThread: A");
        p.flush();
        send(ProtocolConstants.MSG_DEADLOCK, b.toByteArray());
        sync();
        List<LockEvent> events = store.getLockEvents(0, Long.MAX_VALUE);
        assertEquals(1, events.size());
        assertEquals(LockEvent.DEADLOCK, events.get(0).getEventType());
    }
}
