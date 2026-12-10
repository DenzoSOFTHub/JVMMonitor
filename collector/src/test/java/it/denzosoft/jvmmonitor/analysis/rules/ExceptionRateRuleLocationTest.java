package it.denzosoft.jvmmonitor.analysis.rules;

import it.denzosoft.jvmmonitor.model.ExceptionEvent;
import org.junit.Test;
import static org.junit.Assert.*;

public class ExceptionRateRuleLocationTest {

    private static ExceptionEvent event(String cls, String method, ExceptionEvent.StackFrame[] frames) {
        return new ExceptionEvent(1L, 1, 0, 0, "java.lang.RuntimeException",
                cls, method, 0L, false, "", "", frames);
    }

    @Test
    public void testThrowSiteUsedWhenPresent() {
        assertEquals("com.example.A.run", ExceptionRateRule.throwLocation(event("com.example.A", "run", null)));
    }

    @Test
    public void testFallsBackToFirstResolvedFrame() {
        ExceptionEvent.StackFrame[] frames = {
                new ExceptionEvent.StackFrame("method@0x1f", "", 0),
                new ExceptionEvent.StackFrame("com.example.B", "call", 10)};
        assertEquals("com.example.B.call", ExceptionRateRule.throwLocation(event("", "", frames)));
    }

    @Test
    public void testJvmSignatureThrowClassNormalized() {
        /* Native agent sends JVM signatures for the throw site */
        assertEquals("java.lang.Integer.parseInt",
                ExceptionRateRule.throwLocation(event("Ljava/lang/Integer;", "parseInt", null)));
    }

    @Test
    public void testUnknownWhenNothingResolvable() {
        assertEquals("unknown", ExceptionRateRule.throwLocation(event(null, null, null)));
        assertEquals("unknown", ExceptionRateRule.throwLocation(event("", "", new ExceptionEvent.StackFrame[0])));
    }
}
