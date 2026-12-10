package it.denzosoft.jvmmonitor.storage;

import it.denzosoft.jvmmonitor.model.ExceptionEvent;
import it.denzosoft.jvmmonitor.model.InstrumentationEvent;
import org.junit.Test;
import static org.junit.Assert.*;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.util.List;

public class SessionSerializerTest {

    @Test
    public void testRoundTripKeepsExtendedFields() throws Exception {
        InMemoryEventStore src = new InMemoryEventStore(100);
        long ts = System.currentTimeMillis() - 1000;
        src.storeException(new ExceptionEvent(ts, 1, 0, 0, "java.io.IOException",
                "disk full", "java.lang.IllegalStateException", "root cause",
                "com.example.Writer", "flush", 12L, false, "", "",
                new ExceptionEvent.StackFrame[]{
                        new ExceptionEvent.StackFrame("com.example.Writer", "flush", 42)}));
        src.storeInstrumentationEvent(new InstrumentationEvent(ts, 1, 5L, "worker",
                "com.example.Service", "lookupItem", 1500000L, "ctx", 77L, 0L, 0, false,
                "{\"id\":1}", "\"ok\"", 2048L, 3L, 4L, 5000L));

        File f = File.createTempFile("jvmmon-session", ".jvmsession.gz");
        try {
            SessionSerializer.save(src, f);
            InMemoryEventStore dst = new InMemoryEventStore(100);
            SessionSerializer.load(dst, f);

            List<ExceptionEvent> exc = dst.getExceptions(0, Long.MAX_VALUE);
            assertEquals(1, exc.size());
            ExceptionEvent e = exc.get(0);
            assertEquals("java.io.IOException", e.getExceptionClass());
            assertEquals("disk full", e.getMessage());
            assertEquals("java.lang.IllegalStateException", e.getCauseClass());
            assertEquals("root cause", e.getCauseMessage());
            assertEquals("flush", e.getThrowMethod());
            assertEquals(1, e.getStackFrames().length);

            List<InstrumentationEvent> ins = dst.getInstrumentationEvents(0, Long.MAX_VALUE);
            assertEquals(1, ins.size());
            InstrumentationEvent ie = ins.get(0);
            assertEquals("lookupItem", ie.getMethodName());
            assertEquals("{\"id\":1}", ie.getParamsJson());
            assertEquals("\"ok\"", ie.getReturnValueJson());
            assertEquals(2048L, ie.getAllocatedBytes());
            assertEquals(3L, ie.getBlockedTimeMs());
            assertEquals(4L, ie.getWaitedTimeMs());
            assertEquals(5000L, ie.getCpuTimeNs());
        } finally {
            f.delete();
        }
    }

    @Test
    public void testLoadNonGzipFileFailsCleanly() throws Exception {
        File f = File.createTempFile("jvmmon-bad", ".jvmsession.gz");
        try {
            FileOutputStream fos = new FileOutputStream(f);
            try {
                fos.write("not a gzip file".getBytes("UTF-8"));
            } finally {
                fos.close();
            }
            try {
                SessionSerializer.load(new InMemoryEventStore(10), f);
                fail("expected IOException");
            } catch (IOException expected) {
                /* ok */
            }
        } finally {
            assertTrue("file handle leaked or file locked", f.delete());
        }
    }
}
