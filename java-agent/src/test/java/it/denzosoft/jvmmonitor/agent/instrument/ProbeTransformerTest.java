package it.denzosoft.jvmmonitor.agent.instrument;

import it.denzosoft.jvmmonitor.agent.transport.MessageQueue;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.InputStream;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

import static org.junit.Assert.*;

public class ProbeTransformerTest {

    private MessageQueue queue;

    @Before
    public void setUp() {
        queue = new MessageQueue(1000);
        InstrumentationRecorder.init(queue);
        InstrumentationRecorder.setRecording(true);
        ParamSerializer.setEnabled(true);
    }

    @After
    public void tearDown() {
        InstrumentationRecorder.setRecording(false);
        ParamSerializer.setEnabled(false);
    }

    @Test
    public void transformsApplicationClassAndRecordsEvents() throws Exception {
        Class c = loadTransformed("com.example.probefixture.SampleService", set("spring"), set("com.example.probefixture"));
        Object o = c.newInstance();
        Method compute = c.getMethod("compute", new Class[]{int.class});

        assertEquals(Integer.valueOf(42), compute.invoke(o, new Object[]{Integer.valueOf(21)}));
        try {
            compute.invoke(o, new Object[]{Integer.valueOf(-1)});
            fail("exception expected");
        } catch (InvocationTargetException e) {
            /* the original exception must propagate unchanged */
            assertTrue(e.getCause() instanceof IllegalArgumentException);
            assertEquals("negative", e.getCause().getMessage());
        }
        c.getMethod("run", new Class[0]).invoke(o, new Object[0]);
        assertEquals("abab", c.getMethod("twice", new Class[]{String.class}).invoke(null, new Object[]{"ab"}));

        List events = drainEvents();
        assertEquals(4, events.size());
        Event ok = (Event) events.get(0);
        assertEquals("com.example.probefixture.SampleService", ok.className);
        assertEquals("compute", ok.methodName);
        assertFalse(ok.isException);
        assertEquals("[21]", ok.params);
        assertEquals("42", ok.ret);
        assertTrue(ok.durationNanos >= 0);
        Event exc = (Event) events.get(1);
        assertTrue(exc.isException);
        assertEquals("java.lang.IllegalArgumentException", exc.context);
        /* every push was matched by a pop */
        assertEquals(0, InstrumentationRecorder.currentDepth());
    }

    @Test
    public void matchesProbeTargetThroughTypeHierarchy() throws Exception {
        Class c = loadTransformed("com.example.probefixture.SampleDataSource", set("jdbc"), new HashSet());
        Object ds = c.newInstance();
        c.getMethod("getConnection", new Class[0]).invoke(ds, new Object[0]);
        try {
            c.getMethod("getConnection", new Class[]{String.class, String.class}).invoke(ds, new Object[]{"u", "p"});
            fail("exception expected");
        } catch (InvocationTargetException e) {
            assertTrue(e.getCause() instanceof java.sql.SQLException);
        }
        c.getMethod("getLoginTimeout", new Class[0]).invoke(ds, new Object[0]); /* not a probe method */

        List events = drainEvents();
        assertEquals(2, events.size());
        assertEquals(ProbeRegistry.TYPE_JDBC_CONNECT, ((Event) events.get(0)).type);
        assertEquals("DataSource.getConnection", ((Event) events.get(0)).context);
        assertTrue(((Event) events.get(1)).isException);
        assertEquals(0, InstrumentationRecorder.currentDepth());
    }

    @Test
    public void skipsBootstrapClasses() throws Exception {
        ProbeTransformer t = new ProbeTransformer(set("disk_io"), new HashSet());
        byte[] bytes = readClassBytes(String.class.getClassLoader() == null
                ? ClassLoader.getSystemClassLoader() : String.class.getClassLoader(), "java.io.FileInputStream");
        if (bytes == null) return; /* class file not readable as a resource on this JVM */
        assertNull(t.transform(null, "java/io/FileInputStream", null, null, bytes));
    }

    @Test
    public void ignoresUnrelatedClasses() throws Exception {
        ProbeTransformer t = new ProbeTransformer(set("jdbc"), new HashSet());
        byte[] bytes = readClassBytes(getClass().getClassLoader(), "com.example.probefixture.SampleService");
        assertNull(t.transform(getClass().getClassLoader(), "com/example/probefixture/SampleService", null, null, bytes));
        assertEquals(0, t.getTransformedCount());
    }

    @Test
    public void framesStayBalancedWhenRecordingToggles() throws Exception {
        InstrumentationRecorder.setRecording(false);
        InstrumentationRecorder.pushCounters();               /* entered while not recording */
        InstrumentationRecorder.setRecording(true);
        InstrumentationRecorder.pushCounters();               /* nested, recorded */
        InstrumentationRecorder.recordMethodExit(2, "A", "inner", "", null, null);
        InstrumentationRecorder.recordMethodExit(2, "A", "outer", "", null, null);
        assertEquals(0, InstrumentationRecorder.currentDepth());
        List events = drainEvents();
        assertEquals(1, events.size());
        assertEquals("inner", ((Event) events.get(0)).methodName);
    }

    @Test
    public void framesStayBalancedBeyondMaxDepth() throws Exception {
        int n = InstrumentationRecorder.MAX_DEPTH + 10;
        for (int i = 0; i < n; i++) InstrumentationRecorder.pushCounters();
        for (int i = 0; i < n; i++) InstrumentationRecorder.recordMethodExit(2, "A", "m" + i, "", null, null);
        assertEquals(0, InstrumentationRecorder.currentDepth());
        assertEquals(InstrumentationRecorder.MAX_DEPTH, drainEvents().size());
    }

    @Test
    public void oversizedValuesStayWithinPayloadLimit() throws Exception {
        ParamSerializer.setMaxValueLength(-1);
        try {
            StringBuilder big = new StringBuilder();
            for (int i = 0; i < 20000; i++) big.append('x');
            InstrumentationRecorder.pushCounters();
            InstrumentationRecorder.recordMethodExit(3, "A", "m", big.toString(),
                    new Object[]{big.toString(), big.toString()}, big.toString());
            byte[] msg = queue.dequeue();
            assertNotNull("event must be sent, truncated", msg);
            assertTrue(msg.length - 10 <= it.denzosoft.jvmmonitor.agent.transport.ProtocolWriter.MAX_PAYLOAD);
        } finally {
            ParamSerializer.setMaxValueLength(500);
        }
    }

    /* ── helpers ─────────────────────────────────────── */

    private Class loadTransformed(final String className, Set probes, Set packages) throws Exception {
        final ClassLoader parent = getClass().getClassLoader();
        ProbeTransformer t = new ProbeTransformer(probes, packages);
        byte[] orig = readClassBytes(parent, className);
        final byte[] transformed = t.transform(parent, className.replace('.', '/'), null, null, orig);
        assertNotNull("class must be transformed: " + className, transformed);
        assertEquals(1, t.getTransformedCount());
        ClassLoader child = new ClassLoader(parent) {
            protected Class loadClass(String name, boolean resolve) throws ClassNotFoundException {
                if (name.equals(className)) {
                    synchronized (this) {
                        Class c = findLoadedClass(name);
                        if (c == null) c = defineClass(name, transformed, 0, transformed.length);
                        return c;
                    }
                }
                return super.loadClass(name, resolve);
            }
        };
        return child.loadClass(className);
    }

    private static byte[] readClassBytes(ClassLoader loader, String className) throws Exception {
        InputStream in = loader.getResourceAsStream(className.replace('.', '/') + ".class");
        if (in == null) return null;
        try {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[4096];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            return out.toByteArray();
        } finally {
            in.close();
        }
    }

    private static Set set(String s) {
        Set r = new HashSet();
        r.add(s);
        return r;
    }

    private static final class Event {
        int type;
        String className;
        String methodName;
        long durationNanos;
        String context;
        boolean isException;
        String params;
        String ret;
    }

    private List drainEvents() throws Exception {
        List result = new ArrayList();
        byte[] m;
        while ((m = queue.dequeue()) != null) {
            if ((m[5] & 0xFF) != 0xC1) continue;
            DataInputStream in = new DataInputStream(new ByteArrayInputStream(m, 10, m.length - 10));
            Event e = new Event();
            in.readLong();
            e.type = in.readUnsignedByte();
            in.readLong();
            in.readUTF();
            e.className = in.readUTF();
            e.methodName = in.readUTF();
            e.durationNanos = in.readLong();
            e.context = in.readUTF();
            in.readLong();
            in.readLong();
            in.readInt();
            e.isException = in.readUnsignedByte() != 0;
            e.params = in.readUTF();
            e.ret = in.readUTF();
            result.add(e);
        }
        return result;
    }
}
