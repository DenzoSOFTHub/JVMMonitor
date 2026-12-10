package it.denzosoft.jvmmonitor.agent.instrument;

import org.junit.After;
import org.junit.Before;
import org.junit.Test;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

import static org.junit.Assert.*;

public class ParamSerializerTest {

    @Before
    public void setUp() {
        ParamSerializer.setEnabled(true);
        ParamSerializer.setMaxValueLength(500);
    }

    @After
    public void tearDown() {
        ParamSerializer.setEnabled(false);
        ParamSerializer.setMaxValueLength(500);
    }

    @Test
    public void serializesSimpleValues() {
        assertEquals("[1,\"a\",null,true]",
                ParamSerializer.serializeParams(new Object[]{Integer.valueOf(1), "a", null, Boolean.TRUE}));
        assertNull(ParamSerializer.serializeParams(new Object[0]));
    }

    @Test
    public void selfReferencingArrayDoesNotRecurse() {
        Object[] self = new Object[2];
        self[0] = self;
        self[1] = "x";
        assertEquals("[[\"(cycle)\",\"x\"]]", ParamSerializer.serializeParams(new Object[]{self}));
    }

    @Test
    public void selfReferencingCollectionsDoNotRecurse() {
        List list = new ArrayList();
        list.add(list);
        Map map = new HashMap();
        map.put("me", map);
        String json = ParamSerializer.serializeParams(new Object[]{list, map});
        assertEquals("[[\"(cycle)\"],{\"me\":\"(cycle)\"}]", json);
    }

    @Test
    public void deepNestingIsCut() {
        Object nested = "leaf";
        for (int i = 0; i < 1000; i++) nested = new Object[]{nested};
        String json = ParamSerializer.serializeReturnValue(nested);
        assertNotNull(json);
        assertTrue(json, json.length() < 100);
        assertTrue(json, json.indexOf("...") >= 0);
    }

    @Test
    public void throwingToStringDoesNotEscape() {
        Object evil = new Object() {
            public String toString() {
                throw new StackOverflowError();
            }
        };
        String json = ParamSerializer.serializeParams(new Object[]{evil});
        assertNotNull(json);
        assertTrue(json, json.startsWith("[\""));
    }

    @Test
    public void unlimitedLengthIsStillBounded() {
        ParamSerializer.setMaxValueLength(-1);
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < 100000; i++) sb.append('y');
        String json = ParamSerializer.serializeReturnValue(sb.toString());
        assertTrue(json.length() < ParamSerializer.MAX_UNLIMITED_CHARS + 100);
    }

    @Test
    public void disabledReturnsNull() {
        ParamSerializer.setEnabled(false);
        assertNull(ParamSerializer.serializeParams(new Object[]{"a"}));
        assertNull(ParamSerializer.serializeReturnValue("a"));
    }
}
