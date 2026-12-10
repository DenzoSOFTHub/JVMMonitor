package it.denzosoft.jvmmonitor.agent.boot;

import org.junit.After;
import org.junit.Test;

import java.util.ArrayList;
import java.util.List;

import static org.junit.Assert.*;

public class BootBridgeTest {

    /** Records the calls it receives; optionally re-enters the bridge or throws. */
    private static final class RecordingHandler implements BootHandler {
        final List calls = new ArrayList();
        boolean reenter;
        boolean fail;

        public boolean captures(int eventType) {
            calls.add("captures" + eventType);
            return true;
        }

        public void enter(int eventType) {
            calls.add("enter" + eventType);
            if (reenter) {
                /* e.g. the recorder loading a class, which reads a jar file */
                BootBridge.enter(99);
                BootBridge.exit(99, "C", "m", "", null, null);
            }
            if (fail) throw new IllegalStateException("handler failure");
        }

        public void exit(int eventType, String className, String methodName, String context,
                         Object[] args, Object returnValue) {
            calls.add("exit" + eventType);
            if (fail) throw new Error("handler failure");
        }

        public void exception(int eventType, String className, String methodName, String exceptionClass,
                              Object[] args) {
            calls.add("exception" + eventType + ":" + exceptionClass);
        }
    }

    @After
    public void tearDown() {
        BootBridge.setHandler(null);
        while (BootBridge.isSuppressed()) BootBridge.unsuppress();
    }

    @Test
    public void noHandlerIsNoOp() {
        BootBridge.setHandler(null);
        assertFalse(BootBridge.captures(8));
        BootBridge.enter(8);
        BootBridge.exit(8, "C", "m", "", null, null);
        BootBridge.exception(8, "C", "m", new RuntimeException(), null);
    }

    @Test
    public void forwardsCallsToHandler() {
        RecordingHandler h = new RecordingHandler();
        BootBridge.setHandler(h);
        BootBridge.enter(8);
        assertTrue(BootBridge.captures(8));
        BootBridge.exit(8, "C", "m", "", null, null);
        BootBridge.enter(9);
        BootBridge.exception(9, "C", "m", new java.io.IOException("x"), null);
        assertEquals("[enter8, captures8, exit8, enter9, exception9:java.io.IOException]", h.calls.toString());
    }

    @Test
    public void reentrantCallsFromTheHandlerAreIgnored() {
        RecordingHandler h = new RecordingHandler();
        h.reenter = true;
        BootBridge.setHandler(h);
        BootBridge.enter(8);
        BootBridge.exit(8, "C", "m", "", null, null);
        assertEquals("[enter8, exit8]", h.calls.toString());
        assertFalse(BootBridge.isSuppressed());
    }

    @Test
    public void handlerFailuresNeverPropagate() {
        RecordingHandler h = new RecordingHandler();
        h.fail = true;
        BootBridge.setHandler(h);
        BootBridge.enter(8);
        BootBridge.exit(8, "C", "m", "", null, null);
        assertEquals(2, h.calls.size());
        /* the guard is released after a failure */
        assertFalse(BootBridge.isSuppressed());
    }

    @Test
    public void suppressedThreadNeverReachesHandler() {
        RecordingHandler h = new RecordingHandler();
        BootBridge.setHandler(h);
        BootBridge.suppress();
        BootBridge.suppress();
        BootBridge.enter(8);
        assertFalse(BootBridge.captures(8));
        BootBridge.exit(8, "C", "m", "", null, null);
        BootBridge.unsuppress();
        BootBridge.enter(8);
        BootBridge.unsuppress();
        BootBridge.unsuppress(); /* extra unsuppress must not underflow */
        assertFalse(BootBridge.isSuppressed());
        BootBridge.enter(8);
        assertEquals("[enter8]", h.calls.toString());
    }

    @Test
    public void bridgeIsSelfContained() throws Exception {
        /* Only BootBridge and BootHandler are put on the bootstrap class path */
        assertEquals(0, BootBridge.class.getDeclaredClasses().length);
        assertNull(BootBridge.class.getClassLoader().getResource(
                "it/denzosoft/jvmmonitor/agent/boot/BootBridge$1.class"));
    }
}
