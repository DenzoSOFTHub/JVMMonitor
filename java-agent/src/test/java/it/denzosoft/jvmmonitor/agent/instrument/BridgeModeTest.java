package it.denzosoft.jvmmonitor.agent.instrument;

import it.denzosoft.jvmmonitor.agent.boot.BootBridge;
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

/**
 * Probe code generated for classes that cannot see InstrumentationRecorder (bootstrap,
 * platform and isolated loaders) goes through BootBridge. In unit tests the bridge is the
 * copy on the test class path (no bootstrap append); the end-to-end bootstrap case is
 * covered by running the packaged agent.
 */
public class BridgeModeTest {

    private static final String RECORDER = "it.denzosoft.jvmmonitor.agent.instrument.InstrumentationRecorder";

    private MessageQueue queue;

    @Before
    public void setUp() {
        queue = new MessageQueue(1000);
        InstrumentationRecorder.init(queue);
        InstrumentationRecorder.setRecording(true);
        BootBridgeInstaller.enableForTests();
    }

    @After
    public void tearDown() {
        InstrumentationRecorder.setRecording(false);
        BootBridgeInstaller.disableForTests();
    }

    /** Loader that hides the recorder (like a bootstrap/platform/OSGi loader) and defines one transformed class. */
    private static final class IsolatedLoader extends ClassLoader {
        final String name;
        byte[] bytes;

        IsolatedLoader(ClassLoader parent, String name) {
            super(parent);
            this.name = name;
        }

        protected synchronized Class loadClass(String n, boolean resolve) throws ClassNotFoundException {
            if (RECORDER.equals(n)) throw new ClassNotFoundException(n);
            if (n.equals(name) && bytes != null) {
                Class c = findLoadedClass(n);
                if (c == null) c = defineClass(n, bytes, 0, bytes.length);
                return c;
            }
            return super.loadClass(n, resolve);
        }
    }

    @Test
    public void isolatedLoaderGetsBridgeCodeAndRecords() throws Exception {
        String cn = "com.example.probefixture.NestedDataSource";
        IsolatedLoader loader = new IsolatedLoader(getClass().getClassLoader(), cn);
        ProbeTransformer t = new ProbeTransformer(set("jdbc"), new HashSet());
        byte[] orig = readClassBytes(getClass().getClassLoader(), cn);
        byte[] transformed = t.transform(loader, cn.replace('.', '/'), null, null, orig);
        assertNotNull("class must be transformed in bridge mode", transformed);
        assertTrue(contains(transformed, "it/denzosoft/jvmmonitor/agent/boot/BootBridge"));
        assertFalse(contains(transformed, RECORDER.replace('.', '/')));
        loader.bytes = transformed;

        Class c = loader.loadClass(cn);
        Object ds = c.newInstance();

        /* getConnection() calls getConnection(u, p): one event, with the outer duration */
        c.getMethod("getConnection", new Class[0]).invoke(ds, new Object[0]);
        List events = drainEvents();
        assertEquals(1, events.size());
        Event e = (Event) events.get(0);
        assertEquals(ProbeRegistry.TYPE_JDBC_CONNECT, e.type);
        assertEquals("DataSource.getConnection", e.context);
        assertEquals("getConnection", e.methodName);
        assertTrue("duration " + e.durationNanos, e.durationNanos >= 25000000L);
        assertFalse(e.isException);

        /* the exception propagates unchanged and is recorded */
        try {
            c.getMethod("getConnection", new Class[]{String.class, String.class}).invoke(ds, new Object[]{null, "p"});
            fail("exception expected");
        } catch (InvocationTargetException ex) {
            assertTrue(ex.getCause() instanceof java.sql.SQLException);
        }
        events = drainEvents();
        assertEquals(1, events.size());
        assertTrue(((Event) events.get(0)).isException);
        assertEquals("java.sql.SQLException", ((Event) events.get(0)).context);

        /* suppressed (agent) threads record nothing */
        BootBridge.suppress();
        try {
            c.getMethod("getConnection", new Class[0]).invoke(ds, new Object[0]);
        } finally {
            BootBridge.unsuppress();
        }
        assertEquals(0, drainEvents().size());
        assertEquals(0, InstrumentationRecorder.currentDepth());
    }

    @Test
    public void bootstrapTargetsCompileAgainstTheBridge() throws Exception {
        Set probes = new HashSet();
        probes.add("disk_io");
        probes.add("socket_io");
        probes.add("http");
        probes.add("scheduling");
        ProbeTransformer t = new ProbeTransformer(probes, new HashSet());
        String[] targets = {
            "java.io.FileInputStream", "java.io.FileOutputStream", "java.io.RandomAccessFile",
            "java.net.Socket", "java.net.HttpURLConnection", "sun.net.www.protocol.http.HttpURLConnection",
            "java.util.Timer", "java.util.concurrent.ScheduledThreadPoolExecutor"
        };
        int checked = 0;
        for (int i = 0; i < targets.length; i++) {
            byte[] bytes = readClassBytes(ClassLoader.getSystemClassLoader(), targets[i]);
            if (bytes == null) continue; /* not readable as a resource on this JVM */
            byte[] out = t.transform(null, targets[i].replace('.', '/'), null, null, bytes);
            assertNotNull("bootstrap target must be instrumented: " + targets[i], out);
            assertTrue(contains(out, "it/denzosoft/jvmmonitor/agent/boot/BootBridge"));
            assertFalse(contains(out, RECORDER.replace('.', '/')));
            checked++;
        }
        assertTrue(checked > 0);
        assertEquals(1, t.findTransformedClasses(new Class[]{java.util.Timer.class, String.class}).size());
    }

    @Test
    public void withoutBridgeBootstrapAndIsolatedClassesAreSkipped() throws Exception {
        BootBridgeInstaller.disableForTests();
        String cn = "com.example.probefixture.NestedDataSource";
        ProbeTransformer t = new ProbeTransformer(set("jdbc"), new HashSet());
        byte[] orig = readClassBytes(getClass().getClassLoader(), cn);
        assertNull(t.transform(new IsolatedLoader(getClass().getClassLoader(), cn),
                cn.replace('.', '/'), null, null, orig));
        byte[] fis = readClassBytes(ClassLoader.getSystemClassLoader(), "java.io.FileInputStream");
        if (fis != null) assertNull(t.transform(null, "java/io/FileInputStream", null, null, fis));
    }

    @Test
    public void injectedBridgeCopiesAreRenamedConsistently() throws Exception {
        byte[][] files = BootBridgeInjector.renamedBridgeClasses();
        assertEquals(2, files.length);
        assertEquals(BootBridgeInjector.HANDLER_CLASS, classNameOf(files[0]));
        assertEquals(BootBridgeInjector.BRIDGE_CLASS, classNameOf(files[1]));
        for (int i = 0; i < files.length; i++) {
            assertFalse("bootstrap copies must not reference agent classes", contains(files[i], "it/denzosoft/"));
        }
        assertTrue(contains(files[1], "java/lang/JvmMonitorBootHandler"));

        byte[] handler = BootBridgeInjector.renamedProbeHandler();
        assertEquals(BootBridgeInjector.PROBE_HANDLER_CLASS, classNameOf(handler));
        assertTrue(contains(handler, "java/lang/JvmMonitorBootHandler"));
        assertFalse(contains(handler, "it/denzosoft/jvmmonitor/agent/boot/"));
        /* the copy must be self-contained: no nested classes of the original */
        assertFalse(contains(handler, "BootProbeHandler$"));
    }

    @Test
    public void classDefinerRunsInItsOwnLoaderAndModule() throws Exception {
        ClassLoader agentLoader = BootBridgeInjector.class.getClassLoader();
        byte[] bytes = readClassBytes(agentLoader, BootBridgeInjector.DEFINER_CLASS);
        /* JDK classes only (besides itself): the isolated copy must not reach agent classes */
        java.util.Set refs = new javassist.bytecode.ClassFile(new DataInputStream(new ByteArrayInputStream(bytes)))
                .getConstPool().getClassNames();
        java.util.Iterator it = refs.iterator();
        while (it.hasNext()) {
            String n = (String) it.next();
            assertTrue("unexpected reference " + n, n.startsWith("java/") || n.startsWith("[")
                    || n.equals(BootBridgeInjector.DEFINER_CLASS.replace('.', '/')));
        }
        Class definer = new BootBridgeInjector.DefinerLoader(agentLoader).define(BootBridgeInjector.DEFINER_CLASS, bytes);
        assertNotSame(agentLoader, definer.getClassLoader());
        assertNotSame(Class.forName(BootBridgeInjector.DEFINER_CLASS, false, agentLoader), definer);
        Method getModule;
        try {
            getModule = Class.class.getMethod("getModule", new Class[0]);
        } catch (NoSuchMethodException e) {
            return; /* Java 8: no modules */
        }
        Object definerModule = getModule.invoke(definer, new Object[0]);
        Object appModule = getModule.invoke(BridgeModeTest.class, new Object[0]);
        assertNotSame("java.lang must be opened to the definer's module only, not the app's", appModule, definerModule);
    }

    @Test
    public void probeCodeCallsTheInstalledBridgeName() throws Exception {
        assertEquals("it.denzosoft.jvmmonitor.agent.boot.BootBridge", BootBridgeInstaller.bridgeClassName());
    }

    /* ── helpers ─────────────────────────────────────── */

    private static String classNameOf(byte[] b) throws Exception {
        return new javassist.bytecode.ClassFile(new DataInputStream(new ByteArrayInputStream(b))).getName();
    }

    private static boolean contains(byte[] haystack, String s) throws Exception {
        byte[] n = s.getBytes("UTF-8");
        outer:
        for (int i = 0; i + n.length <= haystack.length; i++) {
            for (int j = 0; j < n.length; j++) if (haystack[i + j] != n[j]) continue outer;
            return true;
        }
        return false;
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
        String methodName;
        long durationNanos;
        String context;
        boolean isException;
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
            in.readUTF();
            e.methodName = in.readUTF();
            e.durationNanos = in.readLong();
            e.context = in.readUTF();
            in.readLong();
            in.readLong();
            in.readInt();
            e.isException = in.readUnsignedByte() != 0;
            result.add(e);
        }
        return result;
    }
}
