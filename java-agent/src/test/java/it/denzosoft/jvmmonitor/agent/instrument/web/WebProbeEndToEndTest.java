package it.denzosoft.jvmmonitor.agent.instrument.web;

import it.denzosoft.jvmmonitor.agent.transport.MessageQueue;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;

import java.io.BufferedReader;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.InputStream;
import java.io.StringReader;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

import static org.junit.Assert.*;

/**
 * End-to-end test of the web probe without a container: the stub HttpServlet (test
 * fixture with the real service() dispatch structure) is instrumented by the transformer
 * the WebProbeInstaller registers, a sample servlet subclass is invoked with stub
 * request/response objects, and the beacon must come out of the queue as a user action
 * event (MSG_INSTR_EVENT, type 20) after going through BeaconBridge (system class loader)
 * and UserActionTracker.
 */
public class WebProbeEndToEndTest {

    private static final String BEACON = "{\"t\":\"click\",\"ts\":1700000000123,\"sid\":\"s-42\","
            + "\"url\":\"/app/page\",\"d\":{\"tag\":\"BUTTON\",\"id\":\"save\",\"text\":\"Save\"}}";

    private MessageQueue queue;

    @Before
    public void setUp() {
        queue = new MessageQueue(100);
        UserActionTracker.init(queue);
        UserActionTracker.setEnabled(true);
        BeaconBridge.register();
    }

    @After
    public void tearDown() {
        UserActionTracker.setEnabled(false);
        BeaconBridge.unregister();
    }

    /* ── javax stubs ── */

    static final class JavaxRequest implements javax.servlet.http.HttpServletRequest {
        final String uri;
        final String body;
        JavaxRequest(String uri, String body) { this.uri = uri; this.body = body; }
        public String getRequestURI() { return uri; }
        public String getMethod() { return body != null ? "POST" : "GET"; }
        public BufferedReader getReader() { return new BufferedReader(new StringReader(body != null ? body : "")); }
    }

    static final class JavaxResponse implements javax.servlet.http.HttpServletResponse {
        int status = -1;
        final Map headers = new HashMap();
        public void setStatus(int sc) { status = sc; }
        public void setHeader(String name, String value) { headers.put(name, value); }
    }

    /* ── jakarta stubs ── */

    static final class JakartaRequest implements jakarta.servlet.http.HttpServletRequest {
        final String uri;
        final String body;
        JakartaRequest(String uri, String body) { this.uri = uri; this.body = body; }
        public String getRequestURI() { return uri; }
        public String getMethod() { return body != null ? "POST" : "GET"; }
        public BufferedReader getReader() { return new BufferedReader(new StringReader(body != null ? body : "")); }
    }

    static final class JakartaResponse implements jakarta.servlet.http.HttpServletResponse {
        int status = -1;
        public void setStatus(int sc) { status = sc; }
        public void setHeader(String name, String value) { }
    }

    @Test
    public void javaxBeaconIsCapturedAndOtherRequestsPassThrough() throws Exception {
        Class servlet = loadInstrumented("javax.servlet.http.HttpServlet", "com.example.webfixture.SampleServlet");
        Object s = servlet.newInstance();
        Method service = servlet.getMethod("service",
                new Class[]{javax.servlet.ServletRequest.class, javax.servlet.ServletResponse.class});

        /* Beacon POST with a context path: consumed by the probe, never reaches doGet */
        JavaxResponse r1 = new JavaxResponse();
        service.invoke(s, new Object[]{new JavaxRequest("/app/jvmmonitor-beacon", BEACON), r1});
        assertEquals(204, r1.status);
        assertEquals("*", r1.headers.get("Access-Control-Allow-Origin"));

        List events = drain();
        assertEquals(1, events.size());
        String[] e = (String[]) events.get(0);
        assertEquals(String.valueOf(UserActionTracker.TYPE_USER_ACTION), e[0]);
        assertEquals("1700000000123", e[1]);
        assertEquals("browser:s-42", e[2]);
        assertEquals("click", e[3]);
        assertEquals("CLICK BUTTON#save \"Save\"", e[4]);

        /* A normal page request is untouched */
        JavaxResponse r2 = new JavaxResponse();
        service.invoke(s, new Object[]{new JavaxRequest("/app/page", null), r2});
        assertEquals(200, r2.status);
        assertEquals(1, servlet.getField("gets").getInt(null));
        assertEquals(0, drain().size());

        /* The protected service(HttpServletRequest, HttpServletResponse) is instrumented too */
        Method httpService = servlet.getSuperclass().getDeclaredMethod("service",
                new Class[]{javax.servlet.http.HttpServletRequest.class, javax.servlet.http.HttpServletResponse.class});
        httpService.setAccessible(true);
        JavaxResponse r3 = new JavaxResponse();
        httpService.invoke(s, new Object[]{new JavaxRequest("/jvmmonitor-beacon", BEACON), r3});
        assertEquals(204, r3.status);
        assertEquals(1, drain().size());
        assertEquals(1, servlet.getField("gets").getInt(null));
    }

    @Test
    public void jakartaBeaconIsCaptured() throws Exception {
        Class servlet = loadInstrumented("jakarta.servlet.http.HttpServlet", "com.example.webfixture.JakartaSampleServlet");
        Object s = servlet.newInstance();
        Method service = servlet.getMethod("service",
                new Class[]{jakarta.servlet.ServletRequest.class, jakarta.servlet.ServletResponse.class});

        JakartaResponse r1 = new JakartaResponse();
        service.invoke(s, new Object[]{new JakartaRequest("/jvmmonitor-beacon",
                "{\"t\":\"jserror\",\"sid\":\"j1\",\"d\":{\"msg\":\"boom\",\"file\":\"a.js\",\"line\":7}}"), r1});
        assertEquals(204, r1.status);
        List events = drain();
        assertEquals(1, events.size());
        String[] e = (String[]) events.get(0);
        assertEquals("jserror", e[3]);
        assertEquals("JS ERROR: boom at a.js:7", e[4]);
        assertEquals("1", e[5]); /* error actions are flagged as exceptions */

        JakartaResponse r2 = new JakartaResponse();
        service.invoke(s, new Object[]{new JakartaRequest("/index.html", null), r2});
        assertEquals(200, r2.status);
        assertEquals(0, drain().size());
    }

    @Test
    public void disabledProbeStillConsumesBeaconWithoutEvents() throws Exception {
        Class servlet = loadInstrumented("javax.servlet.http.HttpServlet", "com.example.webfixture.SampleServlet");
        BeaconBridge.unregister();
        JavaxResponse r = new JavaxResponse();
        servlet.getMethod("service", new Class[]{javax.servlet.ServletRequest.class, javax.servlet.ServletResponse.class})
                .invoke(servlet.newInstance(), new Object[]{new JavaxRequest("/jvmmonitor-beacon", BEACON), r});
        assertEquals(204, r.status);
        assertEquals(0, drain().size());
    }

    @Test
    public void unrelatedClassesAreNotTransformed() throws Exception {
        WebProbeInstaller.HttpServletTransformer t = new WebProbeInstaller.HttpServletTransformer();
        byte[] b = readClassBytes("com.example.webfixture.SampleServlet");
        assertNull(t.transform(getClass().getClassLoader(), "com/example/webfixture/SampleServlet", null, null, b));
    }

    /* ── helpers ── */

    /**
     * Transform the servlet base class with the WebProbeInstaller transformer and load it,
     * together with the application servlet, in a child-first loader.
     */
    private Class loadInstrumented(String baseClass, String appServlet) throws Exception {
        WebProbeInstaller.HttpServletTransformer t = new WebProbeInstaller.HttpServletTransformer();
        ClassLoader parent = getClass().getClassLoader();
        byte[] transformed = t.transform(parent, baseClass.replace('.', '/'), null, null, readClassBytes(baseClass));
        assertNotNull("servlet base class must be instrumented: " + baseClass, transformed);
        final Map defs = new HashMap();
        defs.put(baseClass, transformed);
        defs.put(appServlet, readClassBytes(appServlet));
        ClassLoader child = new ClassLoader(parent) {
            protected synchronized Class loadClass(String name, boolean resolve) throws ClassNotFoundException {
                byte[] b = (byte[]) defs.get(name);
                if (b != null) {
                    Class c = findLoadedClass(name);
                    if (c == null) c = defineClass(name, b, 0, b.length);
                    return c;
                }
                return super.loadClass(name, resolve);
            }
        };
        return child.loadClass(appServlet);
    }

    private byte[] readClassBytes(String className) throws Exception {
        InputStream in = getClass().getClassLoader().getResourceAsStream(className.replace('.', '/') + ".class");
        assertNotNull(className, in);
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

    /** Decode MSG_INSTR_EVENT messages: [type, ts, threadName, className, context, isException]. */
    private List drain() throws Exception {
        List result = new ArrayList();
        byte[] m;
        while ((m = queue.dequeue()) != null) {
            assertEquals(0xC1, m[5] & 0xFF);
            DataInputStream in = new DataInputStream(new ByteArrayInputStream(m, 10, m.length - 10));
            long ts = in.readLong();
            int type = in.readUnsignedByte();
            in.readLong();
            String thread = in.readUTF();
            String cls = in.readUTF();
            in.readUTF();
            in.readLong();
            String ctx = in.readUTF();
            in.readLong();
            in.readLong();
            in.readInt();
            int exc = in.readUnsignedByte();
            in.readUTF();
            in.readUTF();
            result.add(new String[]{String.valueOf(type), String.valueOf(ts), thread, cls, ctx, String.valueOf(exc)});
        }
        return result;
    }
}
